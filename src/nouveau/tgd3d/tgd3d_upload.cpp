/* SPDX-License-Identifier: MIT
 *
 * Host-visible buffer storage. D3D buffers and CPU-side texel uploads are
 * slices of Vulkan buffers. A discard map or a full update takes a fresh
 * slice instead of waiting for the GPU or copying on it: draws that were
 * already recorded keep reading the old slice, which can be used again once
 * the queue fence passes its last use.
 *
 * There are these kinds of chunks to take slices from:
 *
 *  - Slabs consist of slots of one size, each reused on its own. Buffers whose
 *    contents are replaced while in use get their new storage here. Many
 *    applications do that for every draw, so it must not cost a kernel call.
 *  - Linear chunks are filled once and start over when all their slices are
 *    back: texel uploads and the first storage of small buffers.
 *  - Dedicated chunks are one slice: large ones, and the first storage of any
 *    buffer of a modern device. That is an allocation of the runtime, which
 *    may evict it or, once offered, discard its contents.
 *  - Process chunks are one slice, too, but no storage of Vulkan. What the
 *    driver maps of that is write-combined: writing is fast, while each read
 *    waits for the memory. What a decoder is given and what it puts out is
 *    written, copied and read by the CPU, and the GPU never sees it. */
#include "tgd3d.h"

#include <algorithm>
#include <cassert>
#include <iterator>
#include <utility>

namespace tgd3d {

enum : VkDeviceSize {
   CHUNK_SIZE = 1024 * 1024,
   DEDICATED_THRESHOLD = CHUNK_SIZE / 4,
   MAX_IDLE_CHUNKS = 16,
   MAX_DEDICATED_IDLE_BYTES = 32 * 1024 * 1024,
   SLAB_GRANULARITY = 256, /* also the alignment every buffer binding accepts */
   MIN_SLAB_SIZE = 64 * 1024,
   MIN_SLAB_SLOTS = 4,
   MAX_SLAB_SLOTS = 1024,
   MAX_SLAB_IDLE_BYTES = 32 * 1024 * 1024,
   SLAB_IDLE_SUBMISSIONS = 256,
};

// Called only for eligible sizes. Bucket zero holds a 256 KiB buffer.
static unsigned dedicated_bucket(VkDeviceSize size)
{
   VkDeviceSize base = DEDICATED_THRESHOLD;
   unsigned bucket = 0;
   while (size > 2 * base) {
      base *= 2;
      bucket += 4;
   }
   const VkDeviceSize step = base / 4;
   return bucket + unsigned((size - base + step - 1) / step);
}

/* Four slot sizes for every doubling: 256, 512, 768 and 1024 bytes, 1280,
 * 1536, 1792, 2048, 2560 and so on up to 256 KiB. */
static unsigned slab_class(VkDeviceSize size)
{
   const uint32_t last = uint32_t((size - 1) / SLAB_GRANULARITY);
   if (last < 4) return last;
   const unsigned doubling = 31 - __builtin_clz(last);
   return 4 * (doubling - 1) + (last >> (doubling - 2)) - 4;
}

static uint32_t slab_slot_size(unsigned index)
{
   if (index < 4) return (index + 1) * SLAB_GRANULARITY;
   return (index % 4 + 5) * SLAB_GRANULARITY << (index / 4 - 1);
}

static_assert(sizeof(Device::slabs) / sizeof(SlabClass) == 36); // Through 256 KiB.

/* The slot which begins at `offset`. Every rename of a small buffer asks for
 * it, and a division is slow, above all in emulated programs. This is exact:
 * the inverse is less than one too large, so the product less than `offset`,
 * and that does not reach the next multiple of 2^32. */
static Retirement *slot_at(const Chunk *slab, VkDeviceSize offset)
{
   return &slab->slots[uint32_t(uint64_t(uint32_t(offset)) * slab->slotInverse >> 32)];
}

static bool slab_full(const Chunk *slab)
{
   return !slab->freeSlots && slab->used + slab->slotSize > slab->size;
}

static void slab_unlink(SlabList &list, Chunk *slab)
{
   (slab->prev ? slab->prev->next : list.first) = slab->next;
   (slab->next ? slab->next->prev : list.last) = slab->prev;
   slab->prev = slab->next = nullptr;
}

static void slab_link(SlabList &list, Chunk *slab)
{
   slab->next = list.first;
   (slab->next ? slab->next->prev : list.last) = slab;
   list.first = slab;
}

/* Buffers that nobody outside this device can name may change their storage. */
static bool renamed_to_pool(Resource *res)
{
   enum : UINT {
      PRIVATE_MISC = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_DDI_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS |
                     D3D11_DDI_RESOURCE_MISC_BUFFER_STRUCTURED,
   };
   if (!res->slice || res->kind != ResKind::Buffer || res->opened || res->primary || (res->misc & ~PRIVATE_MISC))
      return false;
   Device *dev = res->dev;
   if (dev->resourceSliceReusePolicy < 0) {
      wchar_t value[4] = {};
      const DWORD length = GetEnvironmentVariableW(L"TGD3D_RESOURCE_SLICE_REUSE", value, ARRAYSIZE(value));
      dev->resourceSliceReusePolicy = !length || (length == 1 && value[0] == L'1');
   }
   return dev->resourceSliceReusePolicy != 0;
}

/* With room for it in the device's list, so that chunk_add() cannot fail. */
static Chunk *chunk_new(Device *dev)
{
   Chunk *chunk = new (std::nothrow) Chunk();
   if (!chunk)
      return nullptr;
   try {
      if (dev->chunks.size() == dev->chunks.capacity())
         dev->chunks.reserve(std::max<size_t>(64, 2 * dev->chunks.size()));
   } catch (const std::bad_alloc &) {
      delete chunk;
      return nullptr;
   }
   return chunk;
}

static void chunk_add(Device *dev, Chunk *chunk)
{
   chunk->index = uint32_t(dev->chunks.size());
   dev->chunks.push_back(chunk);
   if (chunk->kind != ChunkKind::Image)
      ++dev->frame.chunkCreate;
}

/* The allocation which a chunk has without NVK. */
static RuntimeResource *own_memory(const Chunk *chunk)
{
   return chunk->memory ? nullptr : chunk->runtime ? chunk->runtime : chunk->backing;
}

/* A buffer for all that a slice can be used for, without memory. */
static HRESULT buffer_create(Device *dev, VkDeviceSize size, VkBuffer *buffer)
{
   VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
   info.size = size;
   info.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
   if (dev->caps && dev->caps->transformFeedback)
      info.usage |= VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT | VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT;
   info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
   return resource_result(dev->vk.CreateBuffer(dev->vkdev, &info, nullptr, buffer));
}

VkBuffer chunk_buffer(Device *dev, Chunk *chunk)
{
   VkBuffer buffer = VK_NULL_HANDLE;
   HRESULT hr = own_memory(chunk) ? buffer_create(dev, chunk->size, &buffer) : E_FAIL;
   if (SUCCEEDED(hr)) {
      hr = resource_result(dev->vk.Native.place_buffer(buffer, chunk->address));
      if (FAILED(hr)) {
         dev->vk.DestroyBuffer(dev->vkdev, buffer, nullptr);
         buffer = VK_NULL_HANDLE;
      }
   }
   if (FAILED(hr)) { /* A command is going to be missing. */
      trace(TGD3D_TRACE_RUNTIME_MEMORY, hr, UINT64_C(16) << 32, chunk->size);
      TG_ERROR(dev, D3DDDIERR_DEVICEREMOVED);
      return VK_NULL_HANDLE;
   }
   ++dev->stats.otherMemories;
   return chunk->buffer = buffer;
}

/* Memory for a chunk from NVK, or from the runtime with an address from NVK. */
static HRESULT chunk_memory(Device *dev, VkDeviceSize size, Chunk *chunk, D3D10DDI_HRTRESOURCE resource)
{
   HRESULT hr = buffer_create(dev, size, &chunk->buffer);
   if (FAILED(hr))
      return hr;
   VkMemoryRequirements req;
   dev->vk.GetBufferMemoryRequirements(dev->vkdev, chunk->buffer, &req);
   VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
   alloc.allocationSize = req.size;
   alloc.memoryTypeIndex = dev->adapter->vk.findMemoryType(
      req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   void *cpu = nullptr;
   if (resource.handle) {
      hr = runtime_private_create(dev, resource, req.size, &chunk->runtime);
      if (SUCCEEDED(hr)) hr = runtime_bind_buffer(dev, chunk->runtime, chunk->buffer, &chunk->memory);
   } else {
      hr = alloc.memoryTypeIndex == UINT32_MAX ? DXGI_ERROR_UNSUPPORTED :
         memory_result(dev, dev->vk.AllocateMemory(dev->vkdev, &alloc, nullptr, &chunk->memory));
      if (SUCCEEDED(hr))
         hr = resource_result(dev->vk.BindBufferMemory(dev->vkdev, chunk->buffer, chunk->memory, 0));
   }
   if (SUCCEEDED(hr))
      hr = memory_result(dev, dev->vk.MapMemory(dev->vkdev, chunk->memory, 0, VK_WHOLE_SIZE, 0, &cpu));
   if (FAILED(hr)) {
      dev->vk.DestroyBuffer(dev->vkdev, chunk->buffer, nullptr);
      if (chunk->memory)
         dev->vk.FreeMemory(dev->vkdev, chunk->memory, nullptr);
      if (chunk->runtime) runtime_destroy(chunk->runtime);
      return hr;
   }
   chunk->cpu = static_cast<uint8_t *>(cpu);
   if (dev->vk.Binding.owner)
      chunk->address = dev->vk.Binding.get_buffer_address(chunk->buffer);
   /* Bound retained memory by the actual backing requirement at page granularity. */
   chunk->charge = (req.size + 4095) & ~VkDeviceSize(4095);
   ++dev->stats.otherMemories;
   return S_OK;
}

static HRESULT chunk_create(Device *dev, VkDeviceSize size, ChunkKind kind, Chunk **out,
                             D3D10DDI_HRTRESOURCE resource = {})
{
   *out = nullptr;
   Chunk *chunk = chunk_new(dev);
   if (!chunk)
      return E_OUTOFMEMORY;
   RuntimeResource *own = nullptr;
   HRESULT hr = runtime_memory_create(dev, size, 256, 0, &own);
   if (hr == S_OK) {
      hr = runtime_memory_map(own, &chunk->cpu);
      if (SUCCEEDED(hr)) {
         (resource.handle ? chunk->runtime : chunk->backing) = own;
         chunk->address = runtime_memory_address(own);
         chunk->charge = (size + 4095) & ~VkDeviceSize(4095);
         ++dev->stats.nativeMemories;
      } else if (FAILED(runtime_destroy(own))) {
         hr = D3DDDIERR_DEVICEREMOVED;
      }
   } else if (hr == S_FALSE) {
      hr = chunk_memory(dev, size, chunk, resource);
   }
   if (FAILED(hr)) {
      delete chunk;
      return hr;
   }
   chunk->size = size;
   chunk->kind = kind;
   chunk_add(dev, chunk);
   *out = chunk;
   return S_OK;
}

// The caller has removed the chunk from any list of idle storage.
static void chunk_destroy(Device *dev, Chunk *chunk)
{
   Chunk *last = dev->chunks.back();
   last->index = chunk->index;
   dev->chunks[chunk->index] = last;
   dev->chunks.pop_back();
   if (dev->currentChunk == chunk)
      dev->currentChunk = nullptr;
   if (dev->currentStaticChunk == chunk)
      dev->currentStaticChunk = nullptr;
   if (chunk->kind == ChunkKind::Slab) {
      --dev->slabs[chunk->slabClass].count;
      dev->slabBytes -= chunk->charge;
   }
   if (chunk->kind == ChunkKind::Process) {
      VirtualFree(chunk->cpu, 0, MEM_RELEASE);
      delete chunk;
      return;
   }
   if (chunk->buffer)
      dev->vk.DestroyBuffer(dev->vkdev, chunk->buffer, nullptr);
   if (chunk->memory)
      dev->vk.FreeMemory(dev->vkdev, chunk->memory, nullptr);
   for (RuntimeResource *owner : {chunk->runtime, chunk->backing}) {
      HRESULT hr = runtime_destroy(owner);
      if (FAILED(hr)) TG_ERROR(dev, hr);
   }
   delete chunk;
}

/* The first slab of a size is small, every further one shows more demand. */
static HRESULT slab_create(Device *dev, unsigned index, Chunk **out)
{
   SlabClass &slabs = dev->slabs[index];
   const uint32_t slot = slab_slot_size(index);
   const VkDeviceSize bytes = std::min<VkDeviceSize>(VkDeviceSize(MIN_SLAB_SIZE) << std::min(slabs.count, 4u), CHUNK_SIZE);
   uint32_t slots = uint32_t(std::clamp<VkDeviceSize>(bytes / slot, MIN_SLAB_SLOTS, MAX_SLAB_SLOTS));
   for (;; slots = 1) {
      std::unique_ptr<Retirement[]> storage(new (std::nothrow) Retirement[slots]);
      HRESULT hr = storage ? chunk_create(dev, VkDeviceSize(slots) * slot, ChunkKind::Slab, out) : E_OUTOFMEMORY;
      if (hr == E_OUTOFMEMORY && slots > 1) continue;
      if (FAILED(hr)) return hr;
      (*out)->slots = std::move(storage);
      break;
   }
   (*out)->slotSize = slot;
   (*out)->slotInverse = uint32_t(((uint64_t(1) << 32) + slot - 1) / slot);
   (*out)->slabClass = uint8_t(index);
   ++slabs.count;
   dev->slabBytes += (*out)->charge;
   dev->peakSlabBytes = std::max(dev->peakSlabBytes, dev->slabBytes);
   return S_OK;
}

/* The offset of a free slot in a slab of the partial list. */
static VkDeviceSize slab_take(SlabClass &slabs, Chunk *slab)
{
   VkDeviceSize offset = slab->used;
   if (Retirement *slot = slab->freeSlots) {
      slab->freeSlots = slot->next;
      offset = VkDeviceSize(slot - slab->slots.get()) * slab->slotSize;
   } else {
      slab->used += slab->slotSize;
   }
   ++slab->live;
   if (slab_full(slab)) slab_unlink(slabs.partial, slab);
   return offset;
}

static HRESULT slab_alloc(Device *dev, VkDeviceSize size, Slice *out)
{
   const unsigned index = slab_class(size);
   SlabClass &slabs = dev->slabs[index];
   if (!slabs.partial.first && !slabs.idle.first && dev->retiredSeq < dev->submitted) {
      /* Work may have finished since the last submission looked for it. */
      slices_retire(dev, dev->completed());
      if (FAILED(dev->lost)) return dev->lost;
   }
   Chunk *slab = slabs.partial.first;
   if (slab) {
      ++dev->frame.sliceReuse;
   } else if ((slab = slabs.idle.first)) {
      slab_unlink(slabs.idle, slab);
      slab_link(slabs.partial, slab);
      dev->idleSlabBytes -= slab->charge;
      ++dev->frame.sliceReuse;
   } else {
      HRESULT hr = slab_create(dev, index, &slab);
      if (FAILED(hr)) return hr;
      slab_link(slabs.partial, slab);
      ++dev->renameAllocations;
      ++dev->frame.sliceAlloc;
   }
   const VkDeviceSize offset = slab_take(slabs, slab);
   *out = {slab, offset, size};
   return S_OK;
}

static void slab_free(Device *dev, Chunk *slab, Retirement *slot)
{
   SlabClass &slabs = dev->slabs[slab->slabClass];
   const bool linked = !slab_full(slab);
   if (--slab->live) {
      slot->next = slab->freeSlots;
      slab->freeSlots = slot;
      if (!linked) slab_link(slabs.partial, slab);
      return;
   }
   if (linked) slab_unlink(slabs.partial, slab);
   if (FAILED(dev->lost) || slab->charge > MAX_SLAB_IDLE_BYTES - dev->idleSlabBytes) {
      chunk_destroy(dev, slab);
      return;
   }
   slab->freeSlots = nullptr;
   slab->used = 0;
   slab->idleSince = dev->submitted;
   dev->idleSlabBytes += slab->charge;
   slab_link(slabs.idle, slab);
}

/* Slabs which are taken again soon stay in front. Destroys the last idle one
 * of a size if it has not been needed for some time. */
static bool slab_drop(Device *dev, SlabClass &slabs, uint64_t submissions)
{
   Chunk *slab = slabs.idle.last;
   if (!slab || dev->submitted - slab->idleSince < submissions) return false;
   slab_unlink(slabs.idle, slab);
   dev->idleSlabBytes -= slab->charge;
   chunk_destroy(dev, slab);
   return true;
}

HRESULT slice_map(Device *dev, Slice slice)
{
   if (!slice) return E_INVALIDARG;
   if (FAILED(dev->lost)) return dev->lost;
   if (runtime_is_offered(slice.chunk->runtime)) return DXGI_ERROR_INVALID_CALL;
   if (slice.chunk->cpu) return S_OK;
   if (RuntimeResource *own = own_memory(slice.chunk)) return runtime_memory_map(own, &slice.chunk->cpu);
   void *cpu = nullptr;
   HRESULT hr = memory_result(dev, dev->vk.MapMemory(dev->vkdev, slice.chunk->memory,
                                                     0, VK_WHOLE_SIZE, 0, &cpu));
   if (SUCCEEDED(hr) && !cpu) {
      dev->vk.UnmapMemory(dev->vkdev, slice.chunk->memory);
      return E_FAIL;
   }
   if (SUCCEEDED(hr)) slice.chunk->cpu = static_cast<uint8_t *>(cpu);
   return hr;
}

// Only for storage the runtime owns; anything else is shared with other slices.
void slice_unmap(Device *dev, Slice slice)
{
   if (slice && slice.chunk->runtime && slice.chunk->cpu && !slice.chunk->videoWrites) {
      if (slice.chunk->memory) dev->vk.UnmapMemory(dev->vkdev, slice.chunk->memory);
      slice.chunk->cpu = nullptr;
   }
}

static HRESULT allocate_slice(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *out, Chunk *&current)
{
   *out = {};
   if (FAILED(dev->lost))
      return dev->lost;
   if (!size)
      size = 1;
   if (alignment < 16)
      alignment = 16;
   if (size >= DEDICATED_THRESHOLD) {
      Chunk *chunk = nullptr;
      if (size > UINT64_MAX - 4095) return E_OUTOFMEMORY;
      VkDeviceSize capacity = (size + 4095) & ~VkDeviceSize(4095);
      if (size <= MAX_DEDICATED_IDLE_BYTES) {
         const unsigned bucket = dedicated_bucket(size);
         const VkDeviceSize base = DEDICATED_THRESHOLD << (bucket / 4);
         capacity = base + (bucket % 4) * (base / 4);
         Chunk *&head = dev->idleDedicated[bucket];
         if ((chunk = head)) {
            head = chunk->next;
            chunk->next = nullptr;
            dev->idleDedicatedBytes -= chunk->charge;
         }
      }
      if (chunk) {
         ++dev->frame.sliceReuse;
      } else {
         HRESULT hr = chunk_create(dev, capacity, ChunkKind::Dedicated, &chunk);
         if (FAILED(hr)) return hr;
         ++dev->frame.sliceAlloc;
      }
      chunk->live = 1;
      chunk->used = size;
      out->chunk = chunk;
      out->size = size;
      return S_OK;
   }
   bool recycled = false;
   for (int attempt = 0; attempt < 2; attempt++) {
      Chunk *chunk = current;
      if (chunk) {
         const VkDeviceSize offset = (chunk->used + alignment - 1) & ~(alignment - 1);
         if (offset + size <= chunk->size) {
            chunk->used = offset + size;
            chunk->live++;
            out->chunk = chunk;
            if (recycled) ++dev->frame.sliceReuse;
            else ++dev->frame.sliceAlloc;
            out->offset = offset;
            out->size = size;
            return S_OK;
         }
      }
      /* Prefer a chunk every slice of which has been returned. */
      current = nullptr;
      if (Chunk *idle = dev->idleChunks) {
         dev->idleChunks = idle->next;
         --dev->idleChunkCount;
         idle->next = nullptr;
         idle->used = 0;
         current = idle;
         recycled = true;
      } else {
         HRESULT hr = chunk_create(dev, CHUNK_SIZE, ChunkKind::Linear, &current);
         if (FAILED(hr))
            return hr;
      }
   }
   return E_OUTOFMEMORY;
}

HRESULT slice_alloc(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *out)
{
   return allocate_slice(dev, size, alignment, out, dev->currentChunk);
}

/* For what is held long. Among uploads it would keep their chunk from starting over. */
HRESULT slice_alloc_lasting(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *out)
{
   return allocate_slice(dev, size, alignment, out, dev->currentStaticChunk);
}

HRESULT resource_slice_alloc(Resource *res, Slice *out)
{
   Device *dev = res->dev;
   *out = {};
   if (FAILED(dev->lost)) return dev->lost;
   const bool owned = runtime_private_allocations(dev);
   if (owned && (!res->hRT.handle || !res->size || res->size > TG_GPU_MEMORY_BUDGET_BYTES))
      return E_INVALIDARG;
   if (renamed_to_pool(res)) {
      ++dev->renames;
      const HRESULT hr = res->size && res->size < DEDICATED_THRESHOLD ? slab_alloc(dev, res->size, out) :
         allocate_slice(dev, res->size, 256, out, dev->currentChunk);
      /* The runtime can make room by trimming other resources. */
      if (hr != E_OUTOFMEMORY || !owned) return hr;
   }
   if (!owned) {
      const bool stable = !res->slice && res->kind == ResKind::Buffer &&
         (res->usage == D3D10_DDI_USAGE_DEFAULT || res->usage == D3D10_DDI_USAGE_IMMUTABLE);
      return allocate_slice(dev, res->size, 256, out, stable ? dev->currentStaticChunk : dev->currentChunk);
   }
   Chunk *chunk = nullptr;
   HRESULT hr = chunk_create(dev, (res->size + 4095) & ~VkDeviceSize(4095), ChunkKind::Dedicated, &chunk, res->hRT);
   if (FAILED(hr)) return hr;
   ++dev->frame.sliceAlloc;
   chunk->live = 1;
   chunk->used = res->size;
   *out = {chunk, 0, res->size};
   return S_OK;
}

/* Storage of zeroes for texels which no command of the GPU will ever name. */
HRESULT process_slice_alloc(Device *dev, VkDeviceSize size, Slice *out)
{
   *out = {};
   if (FAILED(dev->lost)) return dev->lost;
   if (!size || size > TG_GPU_MEMORY_BUDGET_BYTES) return E_INVALIDARG;
   Chunk *chunk = chunk_new(dev);
   if (!chunk) return E_OUTOFMEMORY;
   chunk->cpu = static_cast<uint8_t *>(VirtualAlloc(nullptr, SIZE_T(size), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
   if (!chunk->cpu) {
      delete chunk;
      return E_OUTOFMEMORY;
   }
   chunk->kind = ChunkKind::Process;
   chunk->size = chunk->used = size;
   chunk->live = 1;
   chunk_add(dev, chunk);
   ++dev->frame.sliceAlloc;
   *out = {chunk, 0, size};
   return S_OK;
}

HRESULT image_slice_alloc(Device *dev, const nvk_tgd3d_native_memory &need, Slice *out)
{
   *out = {};
   if (FAILED(dev->lost)) return dev->lost;
   Chunk *chunk = chunk_new(dev);
   if (!chunk) return E_OUTOFMEMORY;
   const HRESULT hr = runtime_memory_create(dev, need.size, need.alignment, need.kind, &chunk->backing);
   if (hr != S_OK) {
      delete chunk;
      return hr;
   }
   chunk->kind = ChunkKind::Image;
   chunk->size = chunk->used = need.size;
   chunk->address = runtime_memory_address(chunk->backing);
   chunk->live = 1;
   chunk_add(dev, chunk);
   *out = {chunk, 0, need.size};
   return S_OK;
}

void slice_hold(Slice slice)
{
   assert(slice.chunk->kind != ChunkKind::Slab); // One owner per slot.
   ++slice.chunk->live;
}

/* Releases nothing before the queue fence proves that the use is over. This
 * has to work without an allocation: the storage brings the list entry. More
 * than RETIREMENT_BUCKETS submissions in flight only delay a release, since a
 * bucket then waits for the latest use of its entries. */
static void retire_after(Device *dev, uint64_t seq, Retirement *entry, Chunk *chunk)
{
   RetirementBucket &bucket = dev->retirements[seq % RETIREMENT_BUCKETS];
   bucket.seq = bucket.first ? std::max(bucket.seq, seq) : seq;
   entry->chunk = chunk;
   entry->next = bucket.first;
   bucket.first = entry;
}

/* What most renames of a buffer come to: another slot of the same size, while
 * the old one waits for its last use, which is not over yet. False if the
 * buffer has no slot or none is at hand; nothing has changed then. */
bool slab_exchange(Device *dev, Slice *slice, uint64_t lastUse)
{
   Chunk *old = slice->chunk;
   if (old->kind != ChunkKind::Slab || FAILED(dev->lost)) return false;
   SlabClass &slabs = dev->slabs[old->slabClass];
   Chunk *slab = slabs.partial.first;
   if (!slab) return false;
   Retirement *slot = slot_at(old, slice->offset);
   slice->offset = slab_take(slabs, slab);
   slice->chunk = slab;
   retire_after(dev, lastUse, slot, old);
   ++dev->renames;
   ++dev->frame.sliceReuse;
   return true;
}

/* No slice of the chunk is held any more. */
static void chunk_returned(Device *dev, Chunk *chunk)
{
   if (chunk->retiring) return; // Comes here again.
   if (chunk->lastUse && !sequence_done(dev, chunk->lastUse)) {
      chunk->retiring = true;
      retire_after(dev, chunk->lastUse, &chunk->retirement, chunk);
      return;
   }
   chunk->lastUse = 0;
   if (chunk->kind == ChunkKind::Process || chunk->kind == ChunkKind::Image) {
      chunk_destroy(dev, chunk);
      return;
   }
   if (chunk->kind == ChunkKind::Dedicated) {
      if (!chunk->runtime && SUCCEEDED(dev->lost) && chunk->size >= DEDICATED_THRESHOLD &&
          chunk->size <= MAX_DEDICATED_IDLE_BYTES &&
          chunk->charge <= MAX_DEDICATED_IDLE_BYTES - dev->idleDedicatedBytes) {
         Chunk *&head = dev->idleDedicated[dedicated_bucket(chunk->size)];
         chunk->next = head;
         head = chunk;
         dev->idleDedicatedBytes += chunk->charge;
         return;
      }
      chunk_destroy(dev, chunk);
      return;
   }
   if (chunk == dev->currentChunk || chunk == dev->currentStaticChunk) {
      chunk->used = 0;
      return;
   }
   // Only completely free chunks can move between the two bump pools.
   const unsigned active = unsigned(dev->currentChunk != nullptr) + unsigned(dev->currentStaticChunk != nullptr);
   if (dev->idleChunkCount + active < MAX_IDLE_CHUNKS) {
      chunk->next = dev->idleChunks;
      dev->idleChunks = chunk;
      ++dev->idleChunkCount;
   } else {
      chunk_destroy(dev, chunk);
   }
}

void slice_release(Device *dev, Slice slice, uint64_t lastUse)
{
   if (!slice)
      return;
   Chunk *chunk = slice.chunk;
   if (lastUse > dev->submitted && SUCCEEDED(dev->lost) &&
       FAILED(runtime_make_resident(dev, chunk->runtime)))
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
   if (chunk->kind == ChunkKind::Slab) {
      Retirement *slot = slot_at(chunk, slice.offset);
      if (lastUse && !sequence_done(dev, lastUse)) retire_after(dev, lastUse, slot, chunk);
      else slab_free(dev, chunk, slot);
      return;
   }
   chunk->lastUse = std::max(chunk->lastUse, lastUse);
   if (!--chunk->live) chunk_returned(dev, chunk);
}

void slices_retire(Device *dev, uint64_t done)
{
   const uint64_t visited = dev->retiredSeq;
   if (done > visited) {
      // Entries are only added for uses which were not complete at that time.
      dev->retiredSeq = std::min(done, dev->submitted);
      const uint64_t count = std::min<uint64_t>(done - visited, RETIREMENT_BUCKETS);
      for (uint64_t i = 0; i < count; ++i) {
         RetirementBucket &bucket = dev->retirements[(visited + 1 + i) % RETIREMENT_BUCKETS];
         if (bucket.seq > done) continue;
         for (Retirement *entry = std::exchange(bucket.first, nullptr); entry;) {
            Retirement *next = entry->next;
            Chunk *chunk = entry->chunk;
            if (chunk->kind == ChunkKind::Slab) {
               slab_free(dev, chunk, entry);
            } else {
               chunk->retiring = false;
               if (chunk->lastUse <= done) chunk->lastUse = 0;
               if (!chunk->live) chunk_returned(dev, chunk);
            }
            entry = next;
         }
      }
   }
   slab_drop(dev, dev->slabs[dev->submitted % std::size(dev->slabs)], SLAB_IDLE_SUBMISSIONS);
}

void upload_destroy(Device *dev)
{
   trace(TGD3D_TRACE_RESOURCE_SLICE_CACHE, dev->lost, 1, dev->renameAllocations);
   trace(TGD3D_TRACE_RESOURCE_SLICE_CACHE, dev->lost, 2, dev->renames);
   trace(TGD3D_TRACE_RESOURCE_SLICE_CACHE, dev->lost, 3, dev->peakSlabBytes);
   for (auto &bucket : dev->retirements) bucket = {};
   for (auto &slabs : dev->slabs) slabs.partial = slabs.idle = {};
   dev->idleSlabBytes = 0;
   dev->idleChunks = nullptr;
   dev->idleChunkCount = 0;
   for (Chunk *&head : dev->idleDedicated) head = nullptr;
   dev->idleDedicatedBytes = 0;
   while (!dev->chunks.empty())
      chunk_destroy(dev, dev->chunks.back());
}

void upload_trim(Device *dev)
{
   auto drain = [dev](Chunk *&head) {
      while (Chunk *chunk = head) {
         head = chunk->next;
         chunk_destroy(dev, chunk);
      }
   };
   drain(dev->idleChunks);
   dev->idleChunkCount = 0;
   for (Chunk *&head : dev->idleDedicated) drain(head);
   dev->idleDedicatedBytes = 0;
   for (Chunk *chunk : {dev->currentChunk, dev->currentStaticChunk})
      if (chunk && !chunk->live && !chunk->retiring) chunk_destroy(dev, chunk);
   for (auto &slabs : dev->slabs)
      while (slab_drop(dev, slabs, 0)) {}
}

}
