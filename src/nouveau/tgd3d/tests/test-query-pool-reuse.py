#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the production tgd3d query code against a host GPU model.

The model records what the driver does with Vulkan queries and executes it when
the modeled GPU gets there. It fails the run for anything Vulkan forbids: two
open queries of a type, one which is open where a render pass ends, a slot used
again without a reset, and a host reset, a destroy or a read of a slot which
the GPU has not finished with. Random programs of overlapping Direct3D queries
of all types must get the counts of exactly the draws and dispatches between
their Begin and End. Then every allocation fails once. All of this is done
again with samples and time from reports which tgd3d has the GPU write itself,
for which the same rules hold. The numbers of pools and resets are CPU-side
controls, not GPU time or FPS.
"""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
header = (root / "tgd3d.h").read_text()
native_h = (root / "gm20b/native.h").read_text()
query_cpp = (root / "tgd3d_query.cpp").read_text()
cmd_cpp = (root / "tgd3d_cmd.cpp").read_text()
offer_cpp = (root / "tgd3d_offer.cpp").read_text()
resource_cpp = (root / "tgd3d_resource.cpp").read_text()


def slice_between(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i + len(start))]


h_report = slice_between(native_h, "struct NativeReport {", "static_assert(sizeof(NativeReport)")
h_query = slice_between(header, "enum class QueryState : uint8_t", "/* Shaders")
h_reserve = slice_between(header, "struct DeferredReserveScope {", "void defer(")
queries = slice_between(query_cpp, "static inline Query *Q(", "static void APIENTRY CheckCounterInfo(")
sequence_done = slice_between(cmd_cpp, "bool sequence_done(Device *dev, uint64_t seq)", "HRESULT sync_create(")
resource_result = slice_between(resource_cpp, "HRESULT resource_result(VkResult result)", "static inline View *V(")

trim = slice_between(offer_cpp, "HRESULT trim_memory(Device *dev)", "HRESULT trim_residency_for_allocation(")

program = r'''
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <new>
#include <random>
#include <set>
#include <string.h>
#include <utility>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)
#define APIENTRY
#define VKAPI_CALL
using UINT = uint32_t; using UINT64 = uint64_t; using BOOL = int; using VOID = void; using SIZE_T = size_t;
using HRESULT = int32_t; using BYTE = unsigned char; using LPSTR = char *;
constexpr HRESULT S_OK = 0, E_FAIL = int32_t(0x80004005), E_OUTOFMEMORY = int32_t(0x8007000E),
   E_NOTIMPL = int32_t(0x80004001), D3DDDIERR_DEVICEREMOVED = int32_t(0x88760870),
   DXGI_DDI_ERR_WASSTILLDRAWING = int32_t(0x887B0001), DXGI_ERROR_DEVICE_REMOVED = int32_t(0x887A0005),
   DXGI_ERROR_DEVICE_RESET = int32_t(0x887A0007), DXGI_ERROR_UNSUPPORTED = int32_t(0x887A0004);
constexpr bool SUCCEEDED(HRESULT hr) { return hr >= 0; }
constexpr bool FAILED(HRESULT hr) { return hr < 0; }
#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif

enum D3D10DDI_QUERY { D3D10DDI_QUERY_EVENT, D3D10DDI_QUERY_OCCLUSION, D3D10DDI_QUERY_TIMESTAMP,
   D3D10DDI_QUERY_TIMESTAMPDISJOINT, D3D10DDI_QUERY_PIPELINESTATS, D3D10DDI_QUERY_OCCLUSIONPREDICATE,
   D3D10DDI_QUERY_STREAMOUTPUTSTATS, D3D10DDI_QUERY_STREAMOVERFLOWPREDICATE, D3D11DDI_QUERY_PIPELINESTATS };
enum { D3D10_DDI_GET_DATA_DO_NOT_FLUSH = 1 };
struct D3D10DDI_HDEVICE { void *pDrvPrivate; };
struct D3D10DDI_HQUERY { void *pDrvPrivate; };
struct D3D10DDI_HRTQUERY { void *handle; };
struct D3D10DDI_HRTCORELAYER { void *handle; };
struct D3D10DDIARG_CREATEQUERY { D3D10DDI_QUERY Query; UINT MiscFlags; };
struct D3D10_DDI_QUERY_DATA_TIMESTAMP_DISJOINT { UINT64 Frequency; BOOL Disjoint; };
struct D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS {
   UINT64 IAVertices, IAPrimitives, VSInvocations, GSInvocations, GSPrimitives, CInvocations, CPrimitives, PSInvocations;
};
struct D3D11_DDI_QUERY_DATA_PIPELINE_STATISTICS {
   UINT64 IAVertices, IAPrimitives, VSInvocations, GSInvocations, GSPrimitives, CInvocations, CPrimitives, PSInvocations,
      HSInvocations, DSInvocations, CSInvocations;
};

enum VkResult { VK_SUCCESS = 0, VK_NOT_READY = 1, VK_ERROR_OUT_OF_HOST_MEMORY = -1,
                VK_ERROR_OUT_OF_DEVICE_MEMORY = -2, VK_ERROR_DEVICE_LOST = -4, VK_ERROR_MEMORY_MAP_FAILED = -5,
                VK_ERROR_FORMAT_NOT_SUPPORTED = -11 };
using VkDevice = uintptr_t; using VkCommandBuffer = uintptr_t; using VkQueryPool = uintptr_t;
using VkDescriptorPool = uintptr_t;
using VkBuffer = uintptr_t; using VkDeviceSize = uint64_t;
#define VK_NULL_HANDLE 0
using VkFlags = uint32_t; using VkQueryPipelineStatisticFlags = VkFlags; using VkQueryControlFlags = VkFlags;
using VkQueryResultFlags = VkFlags;
enum VkStructureType { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO = 11 };
enum VkQueryType { VK_QUERY_TYPE_OCCLUSION, VK_QUERY_TYPE_PIPELINE_STATISTICS, VK_QUERY_TYPE_TIMESTAMP };
enum VkPipelineStageFlagBits { VK_PIPELINE_STAGE_ALL_COMMANDS_BIT = 0x10000 };
constexpr VkFlags VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT = 1u << 0,
   VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT = 1u << 1,
   VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT = 1u << 2,
   VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_INVOCATIONS_BIT = 1u << 3,
   VK_QUERY_PIPELINE_STATISTIC_GEOMETRY_SHADER_PRIMITIVES_BIT = 1u << 4,
   VK_QUERY_PIPELINE_STATISTIC_CLIPPING_INVOCATIONS_BIT = 1u << 5,
   VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT = 1u << 6,
   VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT = 1u << 7,
   VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_CONTROL_SHADER_PATCHES_BIT = 1u << 8,
   VK_QUERY_PIPELINE_STATISTIC_TESSELLATION_EVALUATION_SHADER_INVOCATIONS_BIT = 1u << 9,
   VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT = 1u << 10,
   VK_QUERY_CONTROL_PRECISE_BIT = 1, VK_QUERY_RESULT_64_BIT = 1;
struct VkQueryPoolCreateInfo {
   VkStructureType sType; const void *pNext = nullptr; VkFlags flags = 0;
   VkQueryType queryType = VK_QUERY_TYPE_OCCLUSION; uint32_t queryCount = 0;
   VkQueryPipelineStatisticFlags pipelineStatistics = 0;
};
struct VkAllocationCallbacks;
struct VkBufferCopy { VkDeviceSize srcOffset, dstOffset, size; };

struct Device;
struct Slice {
   VkDeviceSize offset = 0;
   uint64_t pool = 0; /* in the model, for reports */
   VkBuffer buffer() const { return 0; }
   uint8_t *cpu() const;
   uint64_t address() const { return pool << 20; }
};
struct Resource { Slice slice; };

struct VulkanCaps {
   bool occlusionQueryPrecise = true, tessellationShader = false, pipelineStatistics = true;
   uint32_t timestampValidBits = 64; float timestampPeriod = 1.0f;
};
struct VkDeviceApi {
   void (*DestroyDescriptorPool)(VkDevice, VkDescriptorPool, const VkAllocationCallbacks *);
   void (*DestroyQueryPool)(VkDevice, VkQueryPool, const VkAllocationCallbacks *);
   void (*FreeCommandBuffers)(VkDevice, uintptr_t, uint32_t, const VkCommandBuffer *);
   VkResult (*CreateQueryPool)(VkDevice, const VkQueryPoolCreateInfo *, const VkAllocationCallbacks *, VkQueryPool *);
   void (*ResetQueryPool)(VkDevice, VkQueryPool, uint32_t, uint32_t);
   void (*CmdBeginQuery)(VkCommandBuffer, VkQueryPool, uint32_t, VkQueryControlFlags);
   void (*CmdEndQuery)(VkCommandBuffer, VkQueryPool, uint32_t);
   void (*CmdWriteTimestamp)(VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool, uint32_t);
   void (*CmdCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *);
   VkResult (*GetQueryPoolResults)(VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void *, VkDeviceSize, VkQueryResultFlags);
};
''' + h_report + h_query + r'''
static uint64_t g_completed;             /* modeled GPU completion */
static bool g_completion_fails;          /* the fence query reports removal */
enum : uint32_t { DIRTY_QUERIES = 1u << 10 };
struct Device {
   HRESULT lost = S_OK;
   VkDevice vkdev = 1;
   VkDeviceApi vk{};
   const VulkanCaps *caps = nullptr;
   QueryCounter queries[QUERY_TYPES];
   uint32_t dirty = 0;
   std::vector<VkDescriptorPool> freePools;
   std::vector<VkCommandBuffer> freeCommands;
   uintptr_t cmdPool = 1;
   VkCommandBuffer cmd = 0;
   struct { bool own = false; bool usable() const { return own; } } commands; /* are there reports? */
   bool cmdHasWork = false, rendering = false;
   uint64_t submitted = 0, completedCache = 0;
   size_t deferredReserved = 0;
   struct { void (*pfnSetErrorCb)(D3D10DDI_HRTCORELAYER, HRESULT) = nullptr; } um;
   D3D10DDI_HRTCORELAYER hRTCoreLayer{};
   /* Same as tgd3d.h. */
   bool recording() const { return cmd; }
   uint64_t recordingSeq() const { return submitted + 1; }
   uint64_t lastSeq() const { return cmdHasWork ? recordingSeq() : submitted; }
   uint64_t completed();
};
enum class DeferredType : uint8_t { QueryPool };

/* Fails one allocation of the driver, the countdown'th from now. */
static unsigned g_fail_allocation;
static bool allocation_fails() { return g_fail_allocation && !--g_fail_allocation; }
void *operator new(size_t size)
{
   if (allocation_fails()) throw std::bad_alloc();
   if (void *p = std::malloc(size ? size : 1)) return p;
   throw std::bad_alloc();
}
void *operator new(size_t size, const std::nothrow_t &) noexcept { return allocation_fails() ? nullptr : std::malloc(size ? size : 1); }
void operator delete(void *p) noexcept { std::free(p); }
void operator delete(void *p, size_t) noexcept { std::free(p); }
struct NoFailure { /* for what the model allocates itself */
   const unsigned kept = std::exchange(g_fail_allocation, 0);
   ~NoFailure() { g_fail_allocation = kept; }
};

/* ---- Host GPU model ---------------------------------------------------- */
static Device *g_dev;
static unsigned g_creates, g_destroys, g_resets, g_reads, g_waits, g_fail_create_at, g_errors;
static HRESULT g_error;                  /* the last one, other than "still drawing" */
/* A new pool has to be reset before use as well. */
struct SlotModel { bool recorded = true, written = false; uint64_t samples = 0, groups = 0; };
struct PoolModel {
   VkQueryType type; VkFlags statistics; std::vector<SlotModel> slots; uint64_t lastUse = 0; bool live = true;
   std::vector<NativeReport> reports{}; /* instead of what Vulkan has */
};
static std::map<VkQueryPool, PoolModel> g_pools;
static VkQueryPool g_next_pool = 0x100;
struct DeferredPool { VkQueryPool pool; uint64_t seq; };
static std::vector<DeferredPool> g_deferred;
struct Command {
   enum Kind { Begin, End, Timestamp, Draw, Dispatch } what;
   VkQueryPool pool; uint32_t slot; uint64_t count = 0, seq = 0;
};
static std::vector<Command> g_commands;  /* which the GPU has yet to execute */
struct Open { VkQueryPool pool = 0; uint32_t slot = 0; uint64_t samples = 0, groups = 0; };
static Open g_open[2], g_running[2];     /* by type: while recording, on the GPU */
static uint64_t g_time;
static bool g_own;                       /* without Vulkan where that is possible */
constexpr VkQueryPool COUNTING = ~VkQueryPool(0); /* where the result goes is only known in the end */

static void record(Command c) {
   NoFailure model;
   /* cmd_begin and the draws mark the open command buffer first, so lastSeq() covers it. */
   CHECK(g_dev->cmd && g_dev->cmdHasWork && SUCCEEDED(g_dev->lost));
   c.seq = g_dev->recordingSeq();
   if (c.pool && c.pool != COUNTING) g_pools.at(c.pool).lastUse = c.seq;
   g_commands.push_back(c);
}
static SlotModel &slot_model(VkQueryPool pool, uint32_t slot) {
   auto it = g_pools.find(pool);
   CHECK(it != g_pools.end() && it->second.live && slot < it->second.slots.size());
   return it->second.slots[slot];
}
static void write_report(PoolModel &pool, uint32_t slot, uint64_t value) {
   NativeReport &report = pool.reports.at(slot);
   CHECK(!report.value && !report.time); /* nobody has touched it since the command */
   report = {value, ++g_time};
}
uint8_t *Slice::cpu() const {
   static uint32_t zero[3];
   return reinterpret_cast<uint8_t *>(pool ? static_cast<void *>(g_pools.at(pool).reports.data()) : zero);
}
/* The GPU executes everything up to a submission. */
static void complete(uint64_t seq) {
   NoFailure model;
   CHECK(seq <= g_dev->submitted);
   size_t n = 0;
   for (; n < g_commands.size() && g_commands[n].seq <= seq; ++n) {
      const Command &c = g_commands[n];
      switch (c.what) {
      case Command::Begin: g_running[c.pool == COUNTING ? VK_QUERY_TYPE_OCCLUSION : g_pools.at(c.pool).type] = {c.pool, c.slot}; break;
      case Command::End: {
         PoolModel &pool = g_pools.at(c.pool);
         Open &open = g_running[pool.type];
         SlotModel &slot = slot_model(c.pool, c.slot);
         CHECK((pool.reports.empty() ? open.pool == c.pool && open.slot == c.slot : open.pool == COUNTING) && !slot.written);
         slot = {true, true, open.samples, open.groups};
         if (!pool.reports.empty()) write_report(pool, c.slot, open.samples);
         open = {};
         break;
      }
      case Command::Timestamp: {
         PoolModel &pool = g_pools.at(c.pool);
         if (!pool.reports.empty()) write_report(pool, c.slot, 1);
         else ++g_time;
         slot_model(c.pool, c.slot) = {true, true, g_time};
         break;
      }
      case Command::Draw: for (Open &open : g_running) open.samples += c.count; break;
      case Command::Dispatch: g_running[VK_QUERY_TYPE_PIPELINE_STATISTICS].groups += c.count; break;
      }
   }
   g_commands.erase(g_commands.begin(), g_commands.begin() + n);
   g_completed = std::max(g_completed, seq);
}

static void trace_error(HRESULT, const char *, unsigned) {}
/* Device::setError without the removal-only scope: only removal codes mark the device lost. */
static void set_error(Device *dev, HRESULT hr) {
   if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == D3DDDIERR_DEVICEREMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
      dev->lost = hr;
      hr = D3DDDIERR_DEVICEREMOVED;
   }
   if (dev->um.pfnSetErrorCb) dev->um.pfnSetErrorCb(dev->hRTCoreLayer, hr);
}
#define TG_ERROR(dev, hr) set_error((dev), (hr))
/* Device::completed(): a failed fence query removes the device and reports 0. */
HRESULT trim_memory(Device *);
static bool g_trim_on_completion;
uint64_t Device::completed() {
   if (FAILED(lost)) return 0;
   if (g_completion_fails) { TG_ERROR(this, DXGI_ERROR_DEVICE_REMOVED); return 0; }
   if (g_trim_on_completion) {
      g_trim_on_completion = false;
      CHECK(trim_memory(this) == S_OK);
   }
   completedCache = std::min(g_completed, submitted);
   return completedCache;
}
static inline Device *D(D3D10DDI_HDEVICE h) { return static_cast<Device *>(h.pDrvPrivate); }
''' + resource_result + r'''
bool reserve_deferred(Device *dev, size_t count) { if (allocation_fails()) return false; dev->deferredReserved += count; return true; }
void unreserve_deferred(Device *dev, size_t count) { CHECK(dev->deferredReserved >= count); dev->deferredReserved -= count; }
''' + h_reserve + r'''
void defer(Device *dev, DeferredType, uint64_t handle, uint64_t seq) {
   if (!handle) return;
   NoFailure model;
   /* Every live pool holds one reservation; this record consumes it. */
   CHECK(dev->deferredReserved > 0);
   --dev->deferredReserved;
   g_deferred.push_back({VkQueryPool(handle), seq});
}
static void destroy_pool(VkQueryPool handle) {
   auto &pool = g_pools.at(handle);
   for (const Command &c : g_commands) CHECK(c.pool != handle);
   CHECK(pool.live && pool.lastUse <= g_completed);
   pool.live = false; ++g_destroys;
   std::vector<NativeReport>().swap(pool.reports); /* nobody may look there any more */
}
/* tgd3d retire() for query pools: nothing while lost unless forced, then
 * destroy each record whose sequence has completed. */
static void retire_pools(Device *dev, bool force = false) {
   if (!force && FAILED(dev->lost)) return;
   if (force) { g_commands.clear(); g_completed = UINT64_MAX; } /* the GPU has stopped for good */
   for (auto it = g_deferred.begin(); it != g_deferred.end();) {
      if (it->seq <= g_completed) { destroy_pool(it->pool); it = g_deferred.erase(it); }
      else ++it;
   }
}
''' + sequence_done + r'''
void queries_stop(Device *);
static void end_rendering(Device *dev) {
   if (!dev->rendering) return;
   queries_stop(dev);
   CHECK(!g_open[0].pool && !g_open[1].pool);
   dev->rendering = false;
}
static void flush_pending_clears(Device *, const void *) {}
static VkCommandBuffer cmd_begin(Device *dev) { end_rendering(dev); dev->cmd = 1; dev->cmdHasWork = true; return dev->cmd; }
/* For queries which begin and end in a render pass: there is a recording. */
static VkCommandBuffer cmd_nvk(Device *dev) { CHECK(dev->cmd); return dev->cmd; }
struct NativeGap { explicit NativeGap(Device *) {} ~NativeGap() {} };
static bool cmd_mark(Device *dev) { if (FAILED(dev->lost)) return false; dev->cmd = 1; return dev->cmdHasWork = true; }
static HRESULT flush(Device *dev, bool) {
   end_rendering(dev);
   if (dev->cmd && dev->cmdHasWork) { ++dev->submitted; dev->cmdHasWork = false; dev->cmd = 0; }
   retire_pools(dev);
   return S_OK;
}
static HRESULT slice_alloc(Device *, VkDeviceSize, VkDeviceSize, Slice *out) { *out = {}; return S_OK; }
static VkBuffer slice_buffer(Device *, const Slice &slice) { return slice.buffer(); }
static HRESULT slice_map(Device *, Slice) { return S_OK; }

/* ---- Reports, which take the place of Vulkan's pools ---- */
static bool pool_creation_fails() {
   if (++g_creates == g_fail_create_at) return true;
   /* No memory at first can also lead to a trim, after which it works. */
   if (g_trim_on_completion) { g_trim_on_completion = false; CHECK(trim_memory(g_dev) == S_OK); }
   return false;
}
static HRESULT slice_alloc_lasting(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *out) {
   NoFailure model;
   CHECK(dev->commands.own && alignment >= sizeof(NativeReport) && size % sizeof(NativeReport) == 0);
   if (pool_creation_fails()) return E_OUTOFMEMORY;
   const size_t count = size / sizeof(NativeReport);
   *out = {0, ++g_next_pool};
   PoolModel &pool = g_pools[out->pool];
   pool.type = count == query_pool_size[QUERY_OCCLUSION] ? VK_QUERY_TYPE_OCCLUSION : VK_QUERY_TYPE_TIMESTAMP;
   pool.slots.assign(count, SlotModel{false});
   pool.reports.assign(count, {0xcdcdcdcd, 0xcdcdcdcd}); /* memory which has had another use */
   return S_OK;
}
static void slice_release(Device *dev, Slice slice, uint64_t lastUse) {
   if (!slice.pool) return;
   NoFailure model;
   CHECK(!lastUse || lastUse >= g_pools.at(slice.pool).lastUse);
   if (lastUse && (FAILED(dev->lost) || lastUse > g_completed)) g_deferred.push_back({VkQueryPool(slice.pool), lastUse});
   else destroy_pool(slice.pool);
}
/* The last use of the slot is over, its result is gone, and nobody else is about to write there. */
static void record_report(Command::Kind what, uint64_t address, VkQueryType type) {
   const VkQueryPool pool = address >> 20;
   const uint32_t slot = (address & 0xfffff) / sizeof(NativeReport);
   SlotModel &model = slot_model(pool, slot);
   const NativeReport &report = g_pools.at(pool).reports.at(slot);
   CHECK(address % sizeof(NativeReport) == 0 && g_pools.at(pool).type == type);
   CHECK((!model.recorded || model.written) && !report.value && !report.time);
   model = {true, false};
   record({what, pool, slot});
}
static void native_count(Device *dev) {
   Open &open = g_open[VK_QUERY_TYPE_OCCLUSION];
   CHECK(dev->rendering && !open.pool && !dev->queries[QUERY_OCCLUSION].active.empty());
   open = {COUNTING, 0};
   record({Command::Begin, COUNTING, 0});
}
static void native_counted(Device *, uint64_t address) {
   Open &open = g_open[VK_QUERY_TYPE_OCCLUSION];
   CHECK(open.pool == COUNTING);
   open = {};
   record_report(Command::End, address, VK_QUERY_TYPE_OCCLUSION);
}
static void native_time(Device *, uint64_t address) { record_report(Command::Timestamp, address, VK_QUERY_TYPE_TIMESTAMP); }
static void buffer_written(Device *) {}
static void command_barrier(Device *) {}
''' + queries + r'''

/* Exercise the actual Trim entry with no unrelated upload or command caches. */
static void upload_trim(Device *) {}
static void retire(Device *dev) { retire_pools(dev); }
''' + trim + r'''

/* ---- Harness ----------------------------------------------------------- */
static void reset_model() {
   g_creates = g_destroys = g_resets = g_reads = g_waits = g_fail_create_at = g_errors = g_fail_allocation = 0;
   g_error = S_OK;
   g_completed = g_time = 0; g_completion_fails = g_trim_on_completion = false;
   g_pools.clear(); g_deferred.clear(); g_commands.clear();
   for (unsigned i = 0; i < 2; ++i) g_open[i] = g_running[i] = {};
}

static void install(Device &dev) {
   g_dev = &dev;
   dev.commands.own = g_own;
   dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *info, const VkAllocationCallbacks *, VkQueryPool *out) VKAPI_CALL {
      NoFailure model;
      CHECK(!g_own || info->queryType == VK_QUERY_TYPE_PIPELINE_STATISTICS);
      if (pool_creation_fails()) { *out = VK_NULL_HANDLE; return VK_ERROR_OUT_OF_DEVICE_MEMORY; }
      *out = ++g_next_pool;
      g_pools[*out] = {info->queryType, info->pipelineStatistics, std::vector<SlotModel>(info->queryCount)};
      return VK_SUCCESS;
   };
   dev.vk.DestroyQueryPool = [](VkDevice, VkQueryPool pool, const VkAllocationCallbacks *) VKAPI_CALL { destroy_pool(pool); };
   dev.vk.ResetQueryPool = [](VkDevice, VkQueryPool pool, uint32_t first, uint32_t count) VKAPI_CALL {
      auto &model = g_pools.at(pool);
      /* vkResetQueryPool: submitted commands using the range must have completed. */
      CHECK(model.live && model.lastUse <= g_completed && first + count <= model.slots.size());
      for (const Command &c : g_commands) CHECK(c.pool != pool);
      std::fill(model.slots.begin() + first, model.slots.begin() + first + count, SlotModel{false});
      ++g_resets;
   };
   dev.vk.CmdBeginQuery = [](VkCommandBuffer, VkQueryPool pool, uint32_t slot, VkQueryControlFlags flags) VKAPI_CALL {
      SlotModel &model = slot_model(pool, slot);
      const VkQueryType type = g_pools.at(pool).type;
      Open &open = g_open[type];
      CHECK(!model.recorded && !open.pool); /* reset before use, and the only one of its type */
      const auto &active = g_dev->queries[type].active; /* same numbers as QueryType */
      CHECK(!active.empty()); /* somebody wants it */
      const bool counts = std::any_of(active.begin(), active.end(), [](const Query *q) { return q->type == D3D10DDI_QUERY_OCCLUSION; });
      CHECK(flags == (counts && g_dev->caps->occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0));
      model.recorded = true;
      open = {pool, slot};
      record({Command::Begin, pool, slot});
   };
   dev.vk.CmdEndQuery = [](VkCommandBuffer, VkQueryPool pool, uint32_t slot) VKAPI_CALL {
      Open &open = g_open[g_pools.at(pool).type];
      CHECK(open.pool == pool && open.slot == slot);
      open = {};
      record({Command::End, pool, slot});
   };
   dev.vk.CmdWriteTimestamp = [](VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool pool, uint32_t slot) VKAPI_CALL {
      SlotModel &model = slot_model(pool, slot);
      CHECK(!model.recorded);
      model.recorded = true;
      record({Command::Timestamp, pool, slot});
   };
   dev.vk.CmdCopyBuffer = [](VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *) VKAPI_CALL {};
   dev.vk.GetQueryPoolResults = [](VkDevice, VkQueryPool pool, uint32_t first, uint32_t count, size_t size, void *data,
                                   VkDeviceSize stride, VkQueryResultFlags) VKAPI_CALL {
      ++g_reads;
      const VkFlags statistics = g_pools.at(pool).statistics;
      const uint32_t values = statistics ? __builtin_popcount(statistics) : 1;
      CHECK(stride == values * sizeof(uint64_t) && size == count * stride);
      auto *out = static_cast<uint64_t *>(data);
      for (uint32_t i = 0; i < count; ++i) {
         /* It is read only when the GPU is done with it. */
         const SlotModel &slot = slot_model(pool, first + i);
         CHECK(slot.written);
         if (!statistics) { *out++ = slot.samples; continue; }
         for (uint32_t bit = 0; bit < 11; ++bit) /* a different number for each counter */
            if (statistics & 1u << bit) *out++ = bit == 10 ? slot.groups : slot.samples * (bit + 1);
      }
      return VK_SUCCESS;
   };
   dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) {
      if (hr != DXGI_DDI_ERR_WASSTILLDRAWING) { ++g_errors; g_error = hr; }
      else ++g_waits;
   };
}

/* What tgd3d_draw.cpp and tgd3d_compute.cpp do about queries. */
static void draw(Device &dev, uint64_t samples) {
   if (FAILED(dev.lost)) return;
   dev.cmd = 1; dev.cmdHasWork = true;
   dev.rendering = true;
   if (dev.dirty & DIRTY_QUERIES) queries_update(&dev);
   if (FAILED(dev.lost)) return;
   dev.dirty &= ~DIRTY_QUERIES;
   record({Command::Draw, 0, 0, samples});
}
static void dispatch(Device &dev, uint64_t groups) {
   if (FAILED(dev.lost)) return;
   cmd_begin(&dev);
   queries_dispatch(&dev, true);
   if (FAILED(dev.lost)) return;
   record({Command::Dispatch, 0, 0, groups});
   queries_dispatch(&dev, false);
}

/* A Direct3D query and what it should count. */
struct Object {
   alignas(Query) BYTE storage[sizeof(Query)];
   D3D10DDI_QUERY type;
   bool exists = false, active = false, ended = false;
   uint64_t samples = 0, groups = 0, seq = 0, order = 0;
   D3D10DDI_HQUERY handle() { return {storage}; }
};
static bool is_statistics(D3D10DDI_QUERY type) { return type == D3D10DDI_QUERY_PIPELINESTATS || type == D3D11DDI_QUERY_PIPELINESTATS; }

struct World {
   VulkanCaps caps;
   Device dev;
   std::vector<Object> objects;
   std::map<uint64_t, uint64_t> times; /* read from timestamps, by the order of their End */
   uint64_t ends = 0;
   unsigned results = 0;

   explicit World(size_t count) : objects(count) { reset_model(); dev.caps = &caps; install(dev); }
   size_t pools() const { size_t n = 0; for (const auto &c : dev.queries) n += c.pools.size(); return n; }
   void consistent() {
      size_t vulkan = 0;
      for (const auto &c : dev.queries) {
         for (const QueryPool *pool : c.pools) {
            CHECK(!pool->pool == !!pool->reports.pool);
            CHECK(g_pools.at(pool->pool ? pool->pool : VkQueryPool(pool->reports.pool)).live);
            vulkan += pool->pool != 0;
         }
      }
      CHECK(dev.deferredReserved == vulkan);
   }
   bool create(Object &o, D3D10DDI_QUERY type) {
      D3D10DDIARG_CREATEQUERY desc{type, 0};
      const unsigned before = g_errors;
      CreateQuery({&dev}, &desc, o.handle(), {});
      if (g_errors != before) return false; /* The handle is invalid and never destroyed. */
      o.type = type;
      o.exists = true;
      o.active = o.ended = false;
      return true;
   }
   void destroy(Object &o) { DestroyQuery({&dev}, o.handle()); o.exists = o.active = false; }
   void begin(Object &o) {
      QueryBegin({&dev}, o.handle());
      o.active = o.type != D3D10DDI_QUERY_TIMESTAMP;
      o.ended = false;
      o.samples = o.groups = 0;
   }
   void end(Object &o) {
      if (!o.active) o.samples = o.groups = 0;
      QueryEnd({&dev}, o.handle());
      o.active = false;
      o.ended = SUCCEEDED(dev.lost);
      o.seq = dev.lastSeq();
      o.order = ++ends;
   }
   void count_draw(uint64_t samples) {
      draw(dev, samples);
      for (Object &o : objects) if (o.active) o.samples += samples;
   }
   void count_dispatch(uint64_t groups) {
      dispatch(dev, groups);
      for (Object &o : objects) if (o.active && is_statistics(o.type)) o.groups += groups;
   }
   /* Whether there is a result, for somebody who does not want it yet. */
   bool state(Object &o, UINT flags) {
      const unsigned waits = g_waits, reads = g_reads;
      QueryGetData({&dev}, o.handle(), nullptr, 0, flags);
      CHECK(g_waits <= waits + 1 && g_reads == reads); /* Vulkan need not be asked for what the fence says */
      return SUCCEEDED(dev.lost) && g_waits == waits;
   }
   /* Whether there is a result, which has to be there exactly when the GPU is done, and to be right. */
   bool read(Object &o, UINT flags) {
      if (!(flags & D3D10_DDI_GET_DATA_DO_NOT_FLUSH) && o.ended && o.seq > dev.submitted) flush(&dev, false);
      union { UINT64 wide; BOOL any; D3D11_DDI_QUERY_DATA_PIPELINE_STATISTICS all; } data;
      std::memset(&data, 0xcd, sizeof(data));
      const decltype(data) untouched = data;
      const UINT size = o.type == D3D11DDI_QUERY_PIPELINESTATS ? sizeof(data.all) : is_statistics(o.type) ?
         sizeof(D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS) : o.type == D3D10DDI_QUERY_OCCLUSIONPREDICATE ? sizeof(BOOL) : sizeof(UINT64);
      QueryGetData({&dev}, o.handle(), &data, size, flags);
      const bool ready = SUCCEEDED(dev.lost) && o.ended && o.seq <= g_completed;
      CHECK((std::memcmp(&data, &untouched, sizeof(data)) != 0) == ready);
      CHECK(!std::memcmp(reinterpret_cast<BYTE *>(&data) + size, reinterpret_cast<const BYTE *>(&untouched) + size, sizeof(data) - size));
      if (!ready) return false;
      ++results;
      if (o.type == D3D10DDI_QUERY_TIMESTAMP) {
         const auto next = times.insert_or_assign(o.order, data.wide).first;
         CHECK(next == times.begin() || std::prev(next)->second < data.wide);
         CHECK(std::next(next) == times.end() || std::next(next)->second > data.wide);
      } else if (o.type == D3D10DDI_QUERY_OCCLUSIONPREDICATE) {
         CHECK(data.any == BOOL(o.samples != 0));
      } else if (o.type == D3D10DDI_QUERY_OCCLUSION) {
         CHECK(data.wide == o.samples);
      } else {
         const UINT64 *v = &data.wide;
         for (unsigned i = 0; i < 8; ++i) CHECK(v[i] == o.samples * (i + 1));
         if (o.type == D3D11DDI_QUERY_PIPELINESTATS) {
            CHECK(v[8] == (caps.tessellationShader ? o.samples * 9 : 0) && v[9] == (caps.tessellationShader ? o.samples * 10 : 0));
            CHECK(v[10] == o.groups);
         }
      }
      return true;
   }
   /* The GPU finishes, every result is there, and nothing is left. */
   void finish() {
      flush(&dev, false);
      complete(dev.submitted);
      for (Object &o : objects) if (o.exists && o.ended) CHECK(read(o, D3D10_DDI_GET_DATA_DO_NOT_FLUSH));
      for (Object &o : objects) if (o.exists) destroy(o);
      consistent();
      for (const auto &c : dev.queries) {
         CHECK(!c.queries && c.active.empty() && c.pools.size() <= 3); /* two to use again and the current one */
         for (const QueryPool *pool : c.pools) CHECK(!pool->users);
      }
      retire_pools(&dev);
      queries_destroy(&dev);
      consistent();
      CHECK(g_deferred.empty() && !pools() && !g_errors);
      for (const auto &entry : g_pools) CHECK(!entry.second.live);
      CHECK(g_pools.size() == g_destroys);
   }
};

constexpr D3D10DDI_QUERY types[] = {D3D10DDI_QUERY_OCCLUSION, D3D10DDI_QUERY_OCCLUSION, D3D10DDI_QUERY_OCCLUSIONPREDICATE,
   D3D10DDI_QUERY_PIPELINESTATS, D3D11DDI_QUERY_PIPELINESTATS, D3D10DDI_QUERY_TIMESTAMP};

/* Overlapping queries in any order, for a GPU which is any distance behind. */
struct Totals { unsigned results = 0, creates = 0, trims = 0, changes = 0; size_t most = 0; };
static void random_program(unsigned seed, unsigned steps, Totals &totals) {
   std::mt19937 rng(seed);
   const auto pick = [&](unsigned n) { return unsigned(rng() % n); };
   World w(1 + pick(seed % 4 ? 12 : 400));
   w.caps.tessellationShader = seed % 2;
   w.caps.occlusionQueryPrecise = seed % 3;
   const unsigned busy = 1 + pick(8); /* how often queries change between draws */
   for (unsigned step = 0; step < steps; ++step) {
      Object &o = w.objects[pick(unsigned(w.objects.size()))];
      if (pick(200) == 0) { g_trim_on_completion = true; ++totals.trims; }
      const unsigned what = pick(8 + busy);
      if (what < 3) w.count_draw(1 + pick(1000));
      else if (what == 3) { if (pick(3) == 0) w.count_dispatch(1 + pick(100)); }
      else if (what == 4) end_rendering(&w.dev);
      else if (what == 5) { if (pick(3) == 0) flush(&w.dev, false); }
      else if (what == 6) { if (w.dev.submitted > g_completed) complete(g_completed + 1 + pick(unsigned(w.dev.submitted - g_completed))); }
      else if (what == 7) { if (pick(50) == 0) { CHECK(trim_memory(&w.dev) == S_OK); ++totals.trims; } }
      else if (!o.exists) CHECK(w.create(o, types[pick(6)]));
      else {
         ++totals.changes;
         const unsigned action = pick(20);
         if (action < 7) {
            const UINT flags = pick(4) ? D3D10_DDI_GET_DATA_DO_NOT_FLUSH : 0;
            const bool asks = pick(2), ready = asks && w.state(o, flags);
            const bool there = w.read(o, flags);
            CHECK((!asks || there == ready) && (!there || w.state(o, flags)));
         }
         else if (action < 13) { if (o.active || o.type == D3D10DDI_QUERY_TIMESTAMP || action == 7) w.end(o); else w.begin(o); }
         else if (action < 18) { if (o.active) w.end(o); else w.begin(o); }
         else if (action == 18) w.begin(o);
         else w.destroy(o);
      }
      CHECK(!g_errors && SUCCEEDED(w.dev.lost));
      w.consistent();
      totals.most = std::max(totals.most, w.pools());
   }
   g_trim_on_completion = false;
   w.finish();
   totals.results += w.results;
   totals.creates += g_creates;
}

/* The same frames with one failure in them, at a different place each time.
 * What cannot get memory says so when a query is created, and the program goes
 * on without it. Later the device must stop: no more commands, no incomplete
 * results, and everything the GPU may use stays until the device is torn down. */
static unsigned failing_program(unsigned fail_create_at, unsigned fail_allocation, bool *reached) {
   World w(300);
   unsigned refused = 0;
   g_fail_create_at = fail_create_at;
   g_fail_allocation = fail_allocation;
   for (Object &o : w.objects) {
      if (w.create(o, types[(&o - w.objects.data()) % 6])) continue;
      CHECK(g_error == E_OUTOFMEMORY && SUCCEEDED(w.dev.lost) && ++refused == 1);
      g_errors = 0;
   }
   for (unsigned frame = 0; frame < 6 && SUCCEEDED(w.dev.lost); ++frame) {
      for (Object &o : w.objects) {
         if (!o.exists) continue;
         if (o.type != D3D10DDI_QUERY_TIMESTAMP) w.begin(o);
         if (SUCCEEDED(w.dev.lost)) w.count_draw(frame + 1);
         w.end(o);
         if (FAILED(w.dev.lost)) break;
      }
      if (SUCCEEDED(w.dev.lost)) flush(&w.dev, false);
      if (w.dev.submitted > 3 && SUCCEEDED(w.dev.lost)) complete(w.dev.submitted - 3);
   }
   *reached = !g_fail_allocation && (!fail_create_at || g_creates >= fail_create_at);
   g_fail_allocation = 0;
   if (SUCCEEDED(w.dev.lost)) { w.finish(); return refused; }
   CHECK(!refused && g_errors >= 1 && g_error == D3DDDIERR_DEVICEREMOVED);
   const size_t commands = g_commands.size(), pools = w.pools(), deferred = g_deferred.size();
   const unsigned creates = g_creates, resets = g_resets, destroys = g_destroys;
   complete(w.dev.submitted);
   for (Object &o : w.objects) {
      if (!o.exists) continue;
      QueryBegin({&w.dev}, o.handle());
      draw(w.dev, 1);
      dispatch(w.dev, 1);
      QueryEnd({&w.dev}, o.handle());
      CHECK(!w.read(o, 0));
   }
   CHECK(FAILED(trim_memory(&w.dev)));
   CHECK(g_commands.size() <= commands && g_creates == creates && g_resets == resets && g_destroys == destroys);
   for (Object &o : w.objects) if (o.exists) w.destroy(o);
   retire_pools(&w.dev);
   CHECK(g_destroys == destroys && w.pools() + g_deferred.size() == pools + deferred); /* a removed device fakes no completion */
   retire_pools(&w.dev, true); /* teardown */
   queries_destroy(&w.dev);
   w.consistent();
   for (const auto &entry : g_pools) CHECK(!entry.second.live);
   return 0;
}

/* Direct3D query objects used once in every frame, as applications do for
 * occlusion culling or GPU timing. The GPU is `latency` submissions behind. */
static void frames(const char *name, D3D10DDI_QUERY type, unsigned count, unsigned latency, unsigned passes, unsigned most) {
   constexpr unsigned frames = 240;
   World w(count);
   for (Object &o : w.objects) CHECK(w.create(o, type));
   for (unsigned frame = 0; frame < frames; ++frame) {
      for (Object &o : w.objects) {
         w.read(o, D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
         if (type != D3D10DDI_QUERY_TIMESTAMP) w.begin(o);
         for (unsigned p = 0; p < passes; ++p) { w.count_draw(1); end_rendering(&w.dev); }
         w.end(o);
      }
      flush(&w.dev, false);
      if (w.dev.submitted > latency) complete(w.dev.submitted - latency);
   }
   if (!latency) CHECK(w.results == (frames - 1) * count);
   const unsigned creates = g_creates, resets = g_resets;
   CHECK(creates <= most);
   w.finish();
   std::printf("CONTROL %s: queries=%u frames=%u latency=%u passes=%u pool creates=%u host resets=%u\n",
               name, count, frames, latency, passes, creates, resets);
}

/* The fence has passed, but a report is not there. Then no answer says that
 * there is a result, and afterwards all of them give the right one. */
static void missing_reports() {
   World w(5);
   constexpr D3D10DDI_QUERY kinds[] = {D3D10DDI_QUERY_OCCLUSION, D3D10DDI_QUERY_OCCLUSIONPREDICATE, D3D10DDI_QUERY_TIMESTAMP,
      D3D11DDI_QUERY_PIPELINESTATS, D3D10DDI_QUERY_EVENT};
   Object &samples = w.objects[0], &some = w.objects[1], &time = w.objects[2], &statistics = w.objects[3], &event = w.objects[4];
   for (unsigned i = 0; i < 5; ++i) CHECK(w.create(w.objects[i], kinds[i]));
   const auto &counts = w.dev.queries[QUERY_OCCLUSION].pools[0], &times = w.dev.queries[QUERY_TIMESTAMP].pools[0];
   constexpr UINT WAITS_FOR_NOBODY = D3D10_DDI_GET_DATA_DO_NOT_FLUSH;
   unsigned missed = 0;
   for (unsigned frame = 0; frame < 3; ++frame) { /* in other places each time */
      const auto states = [&](bool ready) { for (Object &o : w.objects) CHECK(w.state(o, WAITS_FOR_NOBODY) == ready); };
      for (Object *o : {&samples, &some, &statistics}) w.begin(*o);
      w.count_draw(40);
      end_rendering(&w.dev);
      w.count_draw(2);
      for (Object &o : w.objects) w.end(o);
      states(false);
      flush(&w.dev, false);
      states(false);
      complete(w.dev.submitted);
      if (g_own) {
         const auto waits = [&](Object &o, NativeReport &report) {
            const NativeReport written = report;
            const auto before = Q(o.handle())->ranges.size();
            report.time = 0;
            for (unsigned i = 0; i < 3; ++i) {
               UINT64 value = 77;
               CHECK(!w.state(o, WAITS_FOR_NOBODY));
               const unsigned waits = g_waits;
               QueryGetData({&w.dev}, o.handle(), &value, sizeof(value), WAITS_FOR_NOBODY);
               CHECK(value == 77 && g_waits == waits + 1 && Q(o.handle())->ranges.size() == before && before);
            }
            report = written;
            ++missed;
         };
         const auto report = [](Object &o, uint32_t n) -> NativeReport & {
            const QueryRange &range = Q(o.handle())->ranges[0];
            CHECK(Q(o.handle())->ranges.size() == 1 && n < range.count);
            return reinterpret_cast<NativeReport *>(range.pool->reports.cpu())[range.first + n];
         };
         const uint32_t users[2] = {counts->users, times->users};
         for (unsigned n = 0; n < 2; ++n) { waits(samples, report(samples, n)); waits(some, report(some, n)); }
         waits(time, report(time, 0));
         CHECK(users[0] == 2 && counts->users == 2 && users[1] == 1 && times->users == 1);
         w.consistent();
      }
      if (frame != 1) states(true); /* or the numbers at once */
      for (unsigned i = 0; i < 3; ++i) for (Object &o : w.objects) if (&o != &event) CHECK(w.read(o, WAITS_FOR_NOBODY));
      states(true);
      for (const auto &c : w.dev.queries) for (const QueryPool *pool : c.pools) CHECK(!pool->users);
      CHECK(!g_errors && samples.samples == 42);
   }
   BOOL reached = FALSE;
   QueryGetData({&w.dev}, event.handle(), &reached, sizeof(reached), WAITS_FOR_NOBODY);
   CHECK(reached == TRUE);
   w.destroy(event); /* finish() only knows those with numbers */
   w.finish();
   std::printf("CONTROL missing reports: %u times nobody is told that there is a result, and it is right when they come\n", missed);
}

static void all() {
   std::printf("CONTROL %s\n", g_own ? "samples and time without Vulkan" : "everything with Vulkan");
   missing_reports();
   Totals totals;
   for (unsigned seed = 1; seed <= 300; ++seed) random_program(seed, 3000, totals);
   CHECK(totals.results > 20000);
   std::printf("CONTROL random programs: %u results of %u uses of queries right, %u pools created, at most %zu at a time, %u trims\n",
               totals.results, totals.changes, totals.creates, totals.most, totals.trims);

   unsigned failures = 0, refused = 0;
   for (unsigned kind = 0; kind < 2; ++kind) {
      bool reached = true;
      for (unsigned n = 1; reached; ++n) {
         refused += failing_program(kind ? 0 : n, kind ? n : 0, &reached);
         failures += reached;
      }
   }
   CHECK(refused > 3 && failures > refused + 3);
   std::printf("CONTROL failures: %u places, %u of them refuse a query, the rest stop the device without a wrong result\n", failures, refused);

   /* Few pools, however many queries and passes there are. */
   frames("occlusion", D3D10DDI_QUERY_OCCLUSION, 1, 2, 3, 2);
   frames("occlusion-latency0", D3D10DDI_QUERY_OCCLUSION, 1, 0, 2, 2);
   frames("occlusion-predicate", D3D10DDI_QUERY_OCCLUSIONPREDICATE, 1, 2, 1, 2);
   frames("occlusion-deep-queue", D3D10DDI_QUERY_OCCLUSION, 1, 4, 1, 2);
   frames("occlusion-long", D3D10DDI_QUERY_OCCLUSION, 1, 2, 600, 11);
   frames("occlusion-many", D3D10DDI_QUERY_OCCLUSION, 300, 2, 1, 6);
   frames("pipeline-stats", D3D11DDI_QUERY_PIPELINESTATS, 1, 2, 2, 2);
   frames("timestamp", D3D10DDI_QUERY_TIMESTAMP, 1, 2, 1, 2);
   frames("timestamp-many", D3D10DDI_QUERY_TIMESTAMP, 100, 2, 1, 7);

   /* Trim keeps what the GPU uses, what somebody may still read, and a Vulkan
    * query for each Direct3D query. */
   for (unsigned type = 0; type < QUERY_TYPES; ++type) {
      constexpr D3D10DDI_QUERY kinds[] = {D3D10DDI_QUERY_OCCLUSION, D3D11DDI_QUERY_PIPELINESTATS, D3D10DDI_QUERY_TIMESTAMP};
      World w(query_pool_size[type] * 5 / 2);
      for (Object &o : w.objects) CHECK(w.create(o, kinds[type]));
      CHECK(g_creates == 3);
      for (unsigned frame = 0; frame < 4; ++frame) {
         for (Object &o : w.objects) { if (type != QUERY_TIMESTAMP) w.begin(o); w.count_draw(1); w.end(o); }
         flush(&w.dev, false);
      }
      const unsigned creates = g_creates;
      CHECK(creates >= 10 && !g_destroys && trim_memory(&w.dev) == S_OK && !g_destroys); /* all are in use by the GPU */
      complete(w.dev.submitted);
      CHECK(trim_memory(&w.dev) == S_OK && g_destroys > 5);
      for (Object &o : w.objects) CHECK(w.read(o, D3D10_DDI_GET_DATA_DO_NOT_FLUSH));
      CHECK(trim_memory(&w.dev) == S_OK && w.pools() == 3 && g_creates == creates);
      CHECK(w.pools() * query_pool_size[type] >= w.objects.size());
      std::printf("CONTROL trim: %u of %u pools destroyed, results preserved\n", g_destroys, creates);
      /* Queries which come and go find two pools behind the current one. */
      for (unsigned i = 0; i < 2; ++i) for (Object &o : w.objects) { if (type != QUERY_TIMESTAMP) w.begin(o); w.count_draw(1); w.end(o); }
      flush(&w.dev, false);
      complete(w.dev.submitted);
      CHECK(w.pools() >= 5);
      for (Object &o : w.objects) w.destroy(o);
      CHECK(w.pools() == 3);
      const unsigned before = g_creates;
      for (Object &o : w.objects) CHECK(w.create(o, kinds[type]));
      CHECK(g_creates == before);
      w.finish();
   }

   /* Removal which the driver finds while it looks for a pool to use again:
    * nothing is reset or created for the removed device. */
   {
      World w(1);
      Object &o = w.objects[0];
      CHECK(w.create(o, D3D10DDI_QUERY_TIMESTAMP));
      for (unsigned i = 0; i < query_pool_size[QUERY_TIMESTAMP]; ++i) w.end(o);
      flush(&w.dev, false);
      const unsigned resets = g_resets;
      g_completion_fails = true;
      w.begin(o); /* gives up the last result, so the pool has no users */
      w.end(o);
      CHECK(FAILED(w.dev.lost) && g_creates == 1 && g_resets == resets);
      w.destroy(o);
      retire_pools(&w.dev);
      CHECK(!g_destroys);
      retire_pools(&w.dev, true);
      queries_destroy(&w.dev);
      w.consistent();
      CHECK(g_destroys == 1);
      std::puts("CONTROL completion-removal: no pool is created after the fence query removes the device");
   }
}

int main() {
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   for (const bool own : {false, true}) {
      g_own = own;
      all();
   }
   std::puts("PASS query pool reuse: overlapping queries count exactly their draws; no host reset/destroy/read before modeled GPU completion; failures keep ownership and never give a wrong result; reservations balance");
   return 0;
}
'''

with tempfile.TemporaryDirectory(prefix="tgd3d-query-pool-reuse-") as temp:
    cpp = Path(temp) / "test.cpp"
    exe = Path(temp) / "test"
    cpp.write_text(program)
    subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++20", "-fsanitize=address,undefined", "-O1",
                    str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True, timeout=120)
