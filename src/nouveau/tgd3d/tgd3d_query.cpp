/* SPDX-License-Identifier: MIT
 *
 * Queries. Results become available when the queue fence passes the
 * submission that recorded the query; polling them never blocks.
 */
#include "gm20b/native.h"

#include <algorithm>
#include <atomic>
#include <string.h>

namespace tgd3d {

static inline Query *Q(D3D10DDI_HQUERY h) { return static_cast<Query *>(h.pDrvPrivate); }

/* Which Vulkan queries give the result; QUERY_TYPES for none. */
static QueryType query_type(const Query *q)
{
   switch (q->type) {
   case D3D10DDI_QUERY_OCCLUSION:
   case D3D10DDI_QUERY_OCCLUSIONPREDICATE: return QUERY_OCCLUSION;
   case D3D10DDI_QUERY_PIPELINESTATS:
   case D3D11DDI_QUERY_PIPELINESTATS: return QUERY_STATISTICS;
   case D3D10DDI_QUERY_TIMESTAMP: return QUERY_TIMESTAMP;
   default: return QUERY_TYPES;
   }
}

/* Does it count something between Begin and End? */
static bool counts(QueryType type) { return type == QUERY_OCCLUSION || type == QUERY_STATISTICS; }

/* In bit order, like Vulkan returns them. The first eight are what Direct3D 10
 * knows, the last one is that of compute shaders. */
static VkQueryPipelineStatisticFlags statistics(const Device *dev)
{
   VkQueryPipelineStatisticFlags flags =
      VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT |
      VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT |
      VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
      VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT |
      VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_PRIMITIVES_BIT |
      VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT |
      VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
      VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT |
      VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
   if (dev->caps->tessellationShader)
      flags |= VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_CONTROL_SHADER_PATCHES_BIT |
               VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_EVALUATION_SHADER_INVOCATIONS_BIT;
   return flags;
}

/* How many numbers a Vulkan query of the type returns. */
static uint32_t counters(const Device *dev, QueryType type)
{
   return type == QUERY_STATISTICS ? __builtin_popcount(statistics(dev)) : 1;
}

/* Recording/GetData cannot report allocation errors to the runtime. Once a
 * query has lost part of its result, the device must stop; neither retrying
 * Begin nor returning an incomplete sum can repair that command stream. */
static void query_error(Query *q, HRESULT cause)
{
   q->error = cause;
   trace_error(cause, __FILE__, __LINE__);
   TG_ERROR(q->dev, D3DDDIERR_DEVICEREMOVED);
}

static bool query_usable(Query *q)
{
   if (SUCCEEDED(q->dev->lost) && SUCCEEDED(q->error))
      return true;
   TG_ERROR(q->dev, D3DDDIERR_DEVICEREMOVED);
   return false;
}

/* ------------------------------------------------------------------ */
/* Pools                                                               */

/* Are those of this type recorded without Vulkan? Statistics also have what
 * compute shaders do, and NVK launches those. */
static bool native_queries(const Device *dev, QueryType type)
{
   return type != QUERY_STATISTICS && dev->commands.usable();
}

/* So many queries from the start have no result any more. */
static void pool_reset(Device *dev, QueryPool *pool, uint32_t count)
{
   if (pool->pool)
      dev->vk.ResetQueryPool(dev->vkdev, pool->pool, 0, count);
   else
      memset(pool->reports.cpu(), 0, count * sizeof(NativeReport));
}

static HRESULT vulkan_pool_create(Device *dev, QueryType type, QueryPool *pool)
{
   VkQueryPoolCreateInfo info = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
   info.queryCount = query_pool_size[type];
   if (type == QUERY_OCCLUSION) {
      info.queryType = VK_QUERY_TYPE_OCCLUSION;
   } else if (type == QUERY_STATISTICS) {
      info.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
      info.pipelineStatistics = statistics(dev);
   } else {
      info.queryType = VK_QUERY_TYPE_TIMESTAMP;
   }
   DeferredReserveScope deferredReserve(dev, 1); /* for pools_trim() */
   if (!deferredReserve.ok())
      return E_OUTOFMEMORY;
   const VkResult result = dev->vk.CreateQueryPool(dev->vkdev, &info, nullptr, &pool->pool);
   if (result != VK_SUCCESS)
      return resource_result(result);
   deferredReserve.commit();
   return S_OK;
}

static HRESULT pool_create(Device *dev, QueryType type, QueryPool **out)
{
   QueryCounter &counter = dev->queries[type];
   std::unique_ptr<QueryPool> pool(new (std::nothrow) QueryPool);
   if (!pool)
      return E_OUTOFMEMORY;
   try {
      counter.pools.reserve(counter.pools.size() + 1);
   } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
   }
   const uint32_t count = query_pool_size[type];
   const HRESULT hr = native_queries(dev, type) ?
      slice_alloc_lasting(dev, count * sizeof(NativeReport), sizeof(NativeReport), &pool->reports) :
      vulkan_pool_create(dev, type, pool.get());
   if (FAILED(hr))
      return hr;
   pool_reset(dev, pool.get(), count);
   counter.pools.push_back(pool.get());
   *out = pool.release();
   return S_OK;
}

/* Hands out one more query, the last one of `current`, for the open command
 * buffer. */
static HRESULT query_take(Device *dev, QueryType type)
{
   QueryCounter &counter = dev->queries[type];
   if (!counter.current || counter.current->used == query_pool_size[type]) {
      QueryPool *next = nullptr;
      for (QueryPool *pool : counter.pools)
         if (!pool->users && (!next || pool->lastUse < next->lastUse))
            next = pool;
      /* Looking for completion can discover that the device is removed, and can
       * lead to a trim, which may destroy this very pool. */
      if (next && sequence_done(dev, next->lastUse) &&
          std::find(counter.pools.begin(), counter.pools.end(), next) != counter.pools.end()) {
         if (next->used)
            pool_reset(dev, next, next->used);
         next->used = 0;
      } else {
         if (FAILED(dev->lost))
            return D3DDDIERR_DEVICEREMOVED;
         const HRESULT hr = pool_create(dev, type, &next);
         if (FAILED(hr))
            return hr;
      }
      counter.current = next;
   }
   counter.current->lastUse = dev->recordingSeq();
   ++counter.current->used;
   return S_OK;
}

/* Destroys pools nobody needs until at most `keep` of those are left, but
 * leaves a Vulkan query for each Direct3D query. */
static void pools_trim(Device *dev, QueryType type, uint32_t keep)
{
   QueryCounter &counter = dev->queries[type];
   uint32_t unused = 0;
   for (const QueryPool *pool : counter.pools)
      unused += !pool->users && pool != counter.current;
   for (size_t i = 0; unused > keep && i < counter.pools.size();) {
      QueryPool *pool = counter.pools[i];
      if ((counter.pools.size() - 1) * query_pool_size[type] < counter.queries)
         return;
      if (pool->users || pool == counter.current) {
         ++i;
         continue;
      }
      counter.pools.erase(counter.pools.begin() + i);
      --unused;
      if (pool->pool)
         defer(dev, DeferredType::QueryPool, (uint64_t)pool->pool, pool->lastUse);
      else
         slice_release(dev, pool->reports, pool->lastUse);
      delete pool;
   }
}

void queries_trim(Device *dev)
{
   for (QueryType type : {QUERY_OCCLUSION, QUERY_STATISTICS, QUERY_TIMESTAMP})
      pools_trim(dev, type, 0);
}

/* The device is idle and its queries are gone. */
void queries_destroy(Device *dev)
{
   for (QueryCounter &counter : dev->queries) {
      for (QueryPool *pool : counter.pools) {
         if (pool->pool) {
            /* This bypasses defer(), which consumes the pool's reservation. */
            dev->vk.DestroyQueryPool(dev->vkdev, pool->pool, nullptr);
            unreserve_deferred(dev, 1);
         } else {
            slice_release(dev, pool->reports, 0);
         }
         delete pool;
      }
      counter = {};
   }
}

/* ------------------------------------------------------------------ */
/* Recording                                                           */

/* Adds the last query of `current` to those which make up the result. */
static bool query_add(QueryCounter &counter, Query *q)
{
   QueryPool *pool = counter.current;
   const uint32_t index = pool->used - 1;
   if (!q->ranges.empty()) {
      QueryRange &last = q->ranges.back();
      if (last.pool == pool && last.first + last.count == index) {
         ++last.count;
         return true;
      }
   }
   try {
      q->ranges.push_back({pool, index, 1});
   } catch (const std::bad_alloc &) {
      query_error(q, E_OUTOFMEMORY);
      return false;
   }
   ++pool->users;
   return true;
}

/* Where the GPU writes the result of a query without Vulkan: the last one of
 * `current`. */
static uint64_t report_address(const QueryCounter &counter)
{
   return counter.current->reports.address() + (counter.current->used - 1) * sizeof(NativeReport);
}

static void counting_starts(Device *dev, QueryType type)
{
   QueryCounter &counter = dev->queries[type];
   const HRESULT hr = query_take(dev, type);
   if (FAILED(hr)) {
      query_error(counter.active.front(), hr);
      return;
   }
   VkQueryControlFlags flags = 0;
   for (Query *q : counter.active) {
      if (!query_add(counter, q))
         return;
      if (q->type == D3D10DDI_QUERY_OCCLUSION && dev->caps->occlusionQueryPrecise)
         flags = VK_QUERY_CONTROL_PRECISE_BIT;
   }
   if (counter.current->pool) {
      NativeGap gap(dev);
      if (const VkCommandBuffer cmd = cmd_nvk(dev))
         dev->vk.CmdBeginQuery(cmd, counter.current->pool, counter.current->used - 1, flags);
   } else {
      native_count(dev);
   }
   counter.counting = true;
   counter.changed = false;
}

static void counting_ends(Device *dev, QueryCounter &counter)
{
   if (counter.current->pool) {
      NativeGap gap(dev);
      if (const VkCommandBuffer cmd = cmd_nvk(dev))
         dev->vk.CmdEndQuery(cmd, counter.current->pool, counter.current->used - 1);
   } else {
      native_counted(dev, report_address(counter));
   }
   counter.counting = false;
}

void queries_update(Device *dev)
{
   for (QueryType type : {QUERY_OCCLUSION, QUERY_STATISTICS}) {
      QueryCounter &counter = dev->queries[type];
      if (counter.counting) {
         if (!counter.changed)
            continue;
         counting_ends(dev, counter);
      }
      if (!counter.active.empty() && SUCCEEDED(dev->lost))
         counting_starts(dev, type);
   }
}

void queries_stop(Device *dev)
{
   for (QueryType type : {QUERY_OCCLUSION, QUERY_STATISTICS}) {
      QueryCounter &counter = dev->queries[type];
      if (counter.counting) {
         counting_ends(dev, counter);
         dev->dirty |= DIRTY_QUERIES; /* The next pass may have to go on. */
      }
   }
}

void queries_dispatch(Device *dev, bool begin)
{
   QueryCounter &counter = dev->queries[QUERY_STATISTICS];
   if (!begin && counter.counting)
      counting_ends(dev, counter);
   else if (begin && !counter.active.empty())
      counting_starts(dev, QUERY_STATISTICS);
}

/* Copy group dimensions in GPU execution order. GM20B's older resident
 * indirect macro can execute the dispatch correctly while miscounting shader
 * invocations. No CPU-side argument read or queue drain is needed at dispatch. */
bool capture_indirect_invocations(Device *dev, VkCommandBuffer cmd, Resource *arguments, UINT offset, UINT groupSize)
{
   bool recorded = false;
   for (Query *q : dev->queries[QUERY_STATISTICS].active) {
      if (q->type != D3D11DDI_QUERY_PIPELINESTATS) continue;
      Slice captured{};
      HRESULT hr = slice_alloc(dev, 3 * sizeof(UINT), 16, &captured);
      if (FAILED(hr)) { query_error(q, hr); return false; }
      try {
         q->indirectInvocations.push_back({captured, groupSize});
      } catch (const std::bad_alloc &) {
         slice_release(dev, captured, 0);
         query_error(q, E_OUTOFMEMORY);
         return false;
      }
      const VkBufferCopy copy{arguments->slice.offset + offset, captured.offset, 3 * sizeof(UINT)};
      const VkBuffer from = slice_buffer(dev, arguments->slice), to = slice_buffer(dev, captured);
      if (!from || !to) return false;
      dev->vk.CmdCopyBuffer(cmd, from, to, 1, &copy);
      recorded = true;
   }
   if (recorded) {
      // A dispatch can also write its argument buffer through a UAV. Complete
      // the transfer read before the shader starts, even for aliased bindings.
      buffer_written(dev);
      command_barrier(dev);
   }
   return true;
}

/* ------------------------------------------------------------------ */
/* Direct3D queries                                                    */

static SIZE_T APIENTRY CalcPrivateQuerySize(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATEQUERY *)
{
   return sizeof(Query);
}

/* What later calls need and could not say if there is no memory for it: room
 * in the lists, and Vulkan queries for its first result. */
static HRESULT query_reserve(Device *dev, Query *q, QueryType type)
{
   QueryCounter &counter = dev->queries[type];
   try {
      q->ranges.reserve(1);
      if (counter.active.capacity() <= counter.queries)
         counter.active.reserve(std::max<size_t>(16, 2 * counter.queries));
   } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
   }
   if (counter.pools.size() * query_pool_size[type] <= counter.queries) {
      QueryPool *pool = nullptr;
      const HRESULT hr = pool_create(dev, type, &pool);
      if (FAILED(hr))
         return hr;
   }
   ++counter.queries;
   return S_OK;
}

static void APIENTRY CreateQuery(D3D10DDI_HDEVICE hDevice, const D3D10DDIARG_CREATEQUERY *args,
                                 D3D10DDI_HQUERY handle, D3D10DDI_HRTQUERY)
{
   Device *dev = D(hDevice);
   if (FAILED(dev->lost)) {
      TG_ERROR(dev, D3DDDIERR_DEVICEREMOVED);
      return;
   }
   Query *q = new (handle.pDrvPrivate) Query();
   q->dev = dev;
   q->type = args->Query;
   q->misc = args->MiscFlags;
   const QueryType type = query_type(q);
   HRESULT hr = S_OK;
   if ((type == QUERY_TIMESTAMP && !dev->caps->timestampValidBits) ||
       (type == QUERY_STATISTICS && !dev->caps->pipelineStatistics) ||
       /* Stream-output statistics and performance counters are not offered. */
       (type == QUERY_TYPES && q->type != D3D10DDI_QUERY_EVENT && q->type != D3D10DDI_QUERY_TIMESTAMPDISJOINT))
      hr = E_NOTIMPL;
   else if (type != QUERY_TYPES)
      hr = query_reserve(dev, q, type);
   if (FAILED(hr)) {
      /* Runtime invalidates a failed handle and never calls DestroyQuery.
       * Unsupported query/capability paths remain failures, not fake data
       * or a fictitious OOM. Only allocation failure is recoverable here. */
      q->~Query();
      trace_error(hr, __FILE__, __LINE__);
      TG_ERROR(dev, hr == E_OUTOFMEMORY ? hr : D3DDDIERR_DEVICEREMOVED);
   }
}

/* The next draw does not count for it any more. */
static void query_deactivate(Device *dev, Query *q, QueryType type)
{
   QueryCounter &counter = dev->queries[type];
   const auto found = std::find(counter.active.begin(), counter.active.end(), q);
   if (found == counter.active.end())
      return;
   counter.active.erase(found);
   counter.changed = true;
   dev->dirty |= DIRTY_QUERIES;
}

static void release_invocations(Device *dev, Query *q)
{
   for (auto &sample : q->indirectInvocations) slice_release(dev, sample.counts, dev->lastSeq());
   q->indirectInvocations.clear();
}

static void release_ranges(Query *q)
{
   for (const QueryRange &range : q->ranges)
      --range.pool->users;
   q->ranges.clear();
}

static void APIENTRY DestroyQuery(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY handle)
{
   Device *dev = D(hDevice);
   Query *q = Q(handle);
   const QueryType type = query_type(q);
   if (type != QUERY_TYPES) {
      if (counts(type))
         query_deactivate(dev, q, type);
      release_invocations(dev, q);
      release_ranges(q);
      /* Applications which create queries again and again find a pool. */
      if (!--dev->queries[type].queries)
         pools_trim(dev, type, 2);
   }
   q->~Query();
}

/* Begins an empty result. What is recorded already stays in the pools. */
static void query_restart(Device *dev, Query *q)
{
   release_invocations(dev, q);
   release_ranges(q);
   q->explicitInvocations = 0;
   memset(q->sums, 0, sizeof(q->sums));
}

static void APIENTRY QueryBegin(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY handle)
{
   Device *dev = D(hDevice);
   Query *q = Q(handle);
   if (!query_usable(q))
      return;
   const QueryType type = query_type(q);
   if (counts(type)) {
      query_deactivate(dev, q, type);
      query_restart(dev, q);
      QueryCounter &counter = dev->queries[type];
      counter.active.push_back(q); /* query_reserve() made room */
      counter.changed = true;
      dev->dirty |= DIRTY_QUERIES;
   }
   q->state = QueryState::Active;
}

static void APIENTRY QueryEnd(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY handle)
{
   Device *dev = D(hDevice);
   Query *q = Q(handle);
   if (!query_usable(q))
      return;
   const QueryType type = query_type(q);
   /* Deferred clears precede this event/timestamp in the D3D command stream. */
   flush_pending_clears(dev, nullptr);
   if (FAILED(dev->lost))
      return;
   if (counts(type)) {
      /* End without Begin is a new empty query, not the previous result. */
      if (q->state == QueryState::Active)
         query_deactivate(dev, q, type);
      else
         query_restart(dev, q);
   } else if (type == QUERY_TIMESTAMP) {
      const bool own = native_queries(dev, type);
      if (own && !dev->rendering) /* A pass has begun behind such a barrier. */
         command_barrier(dev);
      const VkCommandBuffer cmd = own ? VK_NULL_HANDLE : cmd_begin(dev);
      if (own ? !cmd_mark(dev) : !cmd)
         return;
      release_ranges(q);
      q->sums[0] = 0;
      const HRESULT hr = query_take(dev, type);
      if (FAILED(hr)) {
         query_error(q, hr);
         return;
      }
      QueryCounter &counter = dev->queries[type];
      if (!query_add(counter, q))
         return;
      if (own)
         native_time(dev, report_address(counter));
      else
         dev->vk.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, counter.current->pool, counter.current->used - 1);
   }
   /* Ready once everything recorded so far has executed. */
   q->seq = dev->recording() && dev->cmdHasWork ? dev->recordingSeq() : dev->submitted;
   q->state = QueryState::Ended;
}

static VkResult range_read(Device *dev, const QueryRange &range, QueryType type, uint32_t values, uint64_t *results)
{
   const QueryPool *pool = range.pool;
   if (pool->pool)
      return dev->vk.GetQueryPoolResults(dev->vkdev, pool->pool, range.first, range.count,
         size_t(range.count) * values * sizeof(uint64_t), results, values * sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
   /* They have been written before the fence, and are not read before it. */
   std::atomic_thread_fence(std::memory_order_acquire);
   const auto *report = reinterpret_cast<const volatile NativeReport *>(pool->reports.cpu()) + range.first;
   for (uint32_t i = 0; i < range.count; ++i) {
      const uint64_t time = report[i].time;
      if (!time)
         return VK_NOT_READY;
      results[i] = type == QUERY_TIMESTAMP ? time : report[i].value;
   }
   return VK_SUCCESS;
}

/* Reads the queries which make up the result and for which the GPU is done, and
 * has no use for them any more. */
static VkResult query_read(Device *dev, Query *q, QueryType type)
{
   const uint32_t values = counters(dev, type);
   uint64_t sums[QUERY_COUNTERS] = {};
   for (const QueryRange &range : q->ranges) {
      uint64_t results[std::max(query_pool_size[QUERY_OCCLUSION], query_pool_size[QUERY_STATISTICS] * QUERY_COUNTERS)];
      const VkResult result = range_read(dev, range, type, values, results);
      if (result != VK_SUCCESS)
         return result;
      for (uint32_t i = 0; i < range.count * values; i++)
         sums[i % values] += results[i];
   }
   for (uint32_t i = 0; i < values; i++)
      q->sums[i] += sums[i];
   release_ranges(q);
   return VK_SUCCESS;
}

static void APIENTRY QueryGetData(D3D10DDI_HDEVICE hDevice, D3D10DDI_HQUERY handle, VOID *data,
                                  UINT size, UINT flags)
{
   Device *dev = D(hDevice);
   Query *q = Q(handle);
   if (!query_usable(q))
      return;
   if (q->seq > dev->submitted && !(flags & D3D10_DDI_GET_DATA_DO_NOT_FLUSH)) {
      HRESULT hr = flush(dev, false);
      if (FAILED(dev->lost))
         return;
      if (FAILED(hr)) { query_error(q, hr); return; }
   }
   const bool done = q->state == QueryState::Ended && sequence_done(dev, q->seq);
   /* completed() can discover removal. Do not overwrite it with pending. */
   if (FAILED(dev->lost))
      return;
   if (!done) {
      /* Not an error: the runtime turns this into S_FALSE for the caller. */
      if (dev->um.pfnSetErrorCb)
         dev->um.pfnSetErrorCb(dev->hRTCoreLayer, DXGI_DDI_ERR_WASSTILLDRAWING);
      return;
   }
   /* Vulkan's results are there when the fence says so. Reports could still be
    * missing, which shows when they are read. That is also done for a caller
    * who only asks: "ready" has to hold for the next call as well. */
   if (!q->ranges.empty() && (data || !q->ranges.front().pool->pool)) {
      const VkResult result = query_read(dev, q, query_type(q));
      if (result != VK_SUCCESS) {
         TG_ERROR(dev, result == VK_NOT_READY ? DXGI_DDI_ERR_WASSTILLDRAWING : DXGI_ERROR_DEVICE_REMOVED);
         return;
      }
   }
   if (!data)
      return;
   switch (q->type) {
   case D3D10DDI_QUERY_TIMESTAMPDISJOINT: {
      D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT disjoint = {UINT64_C(1000000000), FALSE};
      if (size >= sizeof(disjoint))
         memcpy(data, &disjoint, sizeof(disjoint));
      break;
   }
   case D3D10DDI_QUERY_EVENT:
      if (size >= sizeof(BOOL))
         *static_cast<BOOL *>(data) = TRUE;
      break;
   case D3D10DDI_QUERY_TIMESTAMP: {
      const uint64_t ns = (uint64_t)((double)q->sums[0] * dev->caps->timestampPeriod);
      if (size >= sizeof(ns))
         memcpy(data, &ns, sizeof(ns));
      break;
   }
   case D3D10DDI_QUERY_OCCLUSION:
      if (size >= sizeof(q->sums[0]))
         memcpy(data, &q->sums[0], sizeof(q->sums[0]));
      break;
   case D3D10DDI_QUERY_OCCLUSIONPREDICATE:
      if (size >= sizeof(BOOL))
         *static_cast<BOOL *>(data) = q->sums[0] != 0;
      break;
   case D3D10DDI_QUERY_PIPELINESTATS:
   case D3D11DDI_QUERY_PIPELINESTATS: {
      const bool modern = q->type == D3D11DDI_QUERY_PIPELINESTATS;
      // This has checked q->seq against the actual completed fence.
      for (const auto &sample : q->indirectInvocations) {
         HRESULT hr = slice_map(dev, sample.counts);
         if (FAILED(hr)) { query_error(q, hr); return; }
      }
      for (const auto &sample : q->indirectInvocations) {
         uint32_t groups[3];
         memcpy(groups, sample.counts.cpu(), sizeof(groups));
         q->explicitInvocations += uint64_t(groups[0]) * groups[1] * groups[2] * sample.groupSize;
      }
      release_invocations(dev, q);
      const uint64_t *v = q->sums;
      D3D11_DDI_QUERY_DATA_PIPELINE_STATISTICS out = {};
      out.IAVertices = v[0];
      out.IAPrimitives = v[1];
      out.VSInvocations = v[2];
      out.GSInvocations = v[3];
      out.GSPrimitives = v[4];
      out.CInvocations = v[5];
      out.CPrimitives = v[6];
      out.PSInvocations = v[7];
      if (dev->caps->tessellationShader) {
         out.HSInvocations = v[8];
         out.DSInvocations = v[9];
      }
      out.CSInvocations = v[counters(dev, QUERY_STATISTICS) - 1] + q->explicitInvocations;
      static_assert(offsetof(D3D11_DDI_QUERY_DATA_PIPELINE_STATISTICS, HSInvocations) ==
                    sizeof(D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS));
      const size_t bytes = modern ? sizeof(out) : sizeof(D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS);
      if (size >= bytes) memcpy(data, &out, bytes);
      break;
   }
   default:
      break;
   }
}

static void APIENTRY CheckCounterInfo(D3D10DDI_HDEVICE, D3D10DDI_COUNTER_INFO *info)
{
   memset(info, 0, sizeof(*info));     /* no device-dependent counters */
}

static void APIENTRY CheckCounter(D3D10DDI_HDEVICE hDevice, D3D10DDI_QUERY, D3D10DDI_COUNTER_TYPE *,
                                  UINT *, LPSTR, UINT *, LPSTR, UINT *, LPSTR, UINT *)
{
   TG_ERROR(D(hDevice), DXGI_ERROR_UNSUPPORTED);
}

void query_fill_table(D3D10DDI_DEVICEFUNCS *t, CommonDdi mode)
{
   t->pfnCalcPrivateQuerySize = CalcPrivateQuerySize;
   TGD3D_COMMON_ENTRY(t, pfnCreateQuery, CreateQuery, mode);
   TGD3D_COMMON_ENTRY(t, pfnDestroyQuery, DestroyQuery, mode);
   TGD3D_COMMON_ENTRY(t, pfnQueryBegin, QueryBegin, mode);
   TGD3D_COMMON_ENTRY(t, pfnQueryEnd, QueryEnd, mode);
   TGD3D_COMMON_ENTRY(t, pfnQueryGetData, QueryGetData, mode);
   TGD3D_COMMON_ENTRY(t, pfnCheckCounterInfo, CheckCounterInfo, mode);
   TGD3D_COMMON_ENTRY(t, pfnCheckCounter, CheckCounter, mode);
}

}
