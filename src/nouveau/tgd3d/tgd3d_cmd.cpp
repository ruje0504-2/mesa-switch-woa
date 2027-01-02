/* SPDX-License-Identifier: MIT
 *
 * Command recording, submission and the render-queue fence.
 *
 * NVK and the D3D runtime submit through different kernel contexts. Two
 * imported monitored fences bracket every submission: runtime signal ->
 * Vulkan wait/render/signal -> runtime wait. A separate wait on the prior
 * Vulkan completion value supplies memory ordering across submissions.
 * What NVK has no part in goes to its context as well, but not through its
 * queue: see submit_words(). The fences are the same.
 * Polling/DO_NOT_WAIT submissions never apply CPU backpressure; ordinary
 * Flush limits outstanding submissions and Present limits outstanding frames.
 */
#include "tgd3d.h"
#include "gm20b/copies.h"
#include "gm20b/native.h"
#include "vulkan/util/vk_internal_exts.h"
#include <winternl.h>

namespace tgd3d {

enum { TGD3D_MAX_IN_FLIGHT = 8 };
static HRESULT flush_recorded(Device *dev, bool waitForSpace);

typedef NTSTATUS(APIENTRY *PFN_ShareObjects)(UINT, const D3DKMT_HANDLE *, void *, DWORD, HANDLE *);

Device::Device() : DeviceSlot{this}
{
   wchar_t value[2];
   if (GetEnvironmentVariableW(L"TGD3D_FRAME_LATENCY", value, ARRAYSIZE(value)) == 1 &&
       value[0] >= L'1' && value[0] <= L'4')
      presentLatency = value[0] - L'0';
   barrierDedup = !(GetEnvironmentVariableW(L"TGD3D_BARRIER_DEDUP", value, ARRAYSIZE(value)) == 1 &&
                    value[0] == L'0');
}

void Device::setError(HRESULT hr, const char *file, int line)
{
   trace_error(hr, file, (unsigned)line);
   /* Keep the original failure in the trace. Draw and DestroyResource allow
    * only device removal; runtime treats OOM/invalid-argument and other errors
    * from these DDIs as critical driver errors. Create/Open keep their own
    * recoverable error rules outside this scope. */
   if (removalOnlyErrors && FAILED(hr))
      hr = D3DDDIERR_DEVICEREMOVED;
   if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == D3DDDIERR_DEVICEREMOVED ||
       hr == DXGI_ERROR_DEVICE_RESET) {
      /* SetErrorCb consumes D3D DDI errors, not DXGI API return values.
       * The runtime treats DXGI_ERROR_DEVICE_REMOVED/RESET as critical
       * driver errors here instead of the documented removal notification.
       * `lost` is what the DDIs of Direct3D 9 and DXGI return from now on,
       * and for those the same error is documented. */
      lost = hr = D3DDDIERR_DEVICEREMOVED;
   }
   if (um.pfnSetErrorCb)
      um.pfnSetErrorCb(hRTCoreLayer, hr);
}

uint64_t Device::completed()
{
   uint64_t value = 0;
   if (FAILED(lost) || !fence || !vk.GetSemaphoreCounterValue)
      return 0;
   /* This is our private zero-based submission timeline, not an arbitrary
    * application semaphore. WDDM can unblock monitored fences with all bits
    * set on device removal. A successful counter query does not make that
    * value GPU completion: accepting it would retire every in-flight object. */
   VkResult status = VK_SUCCESS;
   if (nativeQueue.context)
      value = __atomic_load_n(runtimeFenceValue, __ATOMIC_ACQUIRE);
   else
      status = vk.GetSemaphoreCounterValue(vkdev, fence, &value);
   if (status != VK_SUCCESS || value == UINT64_MAX) {
      trace(TGD3D_TRACE_COMPLETION_DEVICE, static_cast<HRESULT>(status),
            reinterpret_cast<uintptr_t>(this), (uint64_t)fence);
      trace(TGD3D_TRACE_COMPLETION_QUERY, static_cast<HRESULT>(status), value, submitted);
      TG_ERROR(this, DXGI_ERROR_DEVICE_REMOVED);
      return 0;
   }
   completedCache = std::min(value, submitted);
   return value;
}

/* Once the GPU has gone Windows gives nobody any memory, and all that Vulkan
 * has for it may be that there is none left. The fence of the queue knows. */
HRESULT memory_result(Device *dev, VkResult result)
{
   const HRESULT hr = resource_result(result);
   if (hr == E_OUTOFMEMORY) {
      dev->completed();
      if (FAILED(dev->lost)) return dev->lost;
   }
   return hr;
}

bool sequence_done(Device *dev, uint64_t seq)
{
   if (seq > dev->submitted || (seq && FAILED(dev->lost))) return false;
   if (seq <= dev->completedCache) return true;
   return dev->completed() >= seq;
}

/* ------------------------------------------------------------------ */

HRESULT sync_create(Device *dev)
{
   VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
   type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
   VkSemaphoreCreateInfo info = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
   VkResult result = dev->vk.CreateSemaphore(dev->vkdev, &info, nullptr, &dev->fence);
   if (result != VK_SUCCESS)
      return resource_result(result);

#ifdef TGD3D_CPU_SYNC_CONTROL
   /* Diagnostic build: reproduce the old desktop UMD's synchronous Flush /
    * Present boundary. Keep the local Vulkan completion timeline, but create
    * neither runtime fence nor Vulkan import of a runtime fence. */
   return S_OK;
#endif
   /* The generic control build has no WDDM queue to synchronize. */
   if (!dev->nvk)
      return S_OK;
   if (!dev->kt.pfnCreateSynchronizationObject2Cb || !dev->kt.pfnDestroySynchronizationObjectCb ||
       !dev->kt.pfnWaitForSynchronizationObjectFromGpuCb ||
       !dev->kt.pfnSignalSynchronizationObjectFromGpuCb)
      return DXGI_ERROR_UNSUPPORTED;
   /* One says what the queue has done. The other one lets it begin when the
    * runtime's context has got that far, if it has one of its own. */
   const unsigned count = dev->oneContext ? 1 : 2;
   if (count > 1)
      result = dev->vk.CreateSemaphore(dev->vkdev, &info, nullptr, &dev->ingress);
   if (result != VK_SUCCESS)
      return resource_result(result);

   HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
   auto share = gdi ? reinterpret_cast<PFN_ShareObjects>(
      reinterpret_cast<void *>(GetProcAddress(gdi, "D3DKMTShareObjects"))) : nullptr;
   if (!share)
      return DXGI_ERROR_UNSUPPORTED;
   for (unsigned i = 0; i < count; i++) {
      D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 create = {};
      create.Info.Type = D3DDDI_MONITORED_FENCE;
      create.Info.Flags.Shared = 1;
      create.Info.Flags.NtSecuritySharing = 1;
      create.Info.MonitoredFence.EngineAffinity = 1;
      HRESULT hr;
      if (dev->runtimeQueueAccepted) {
         hr = resource_result(dev->runtimeTransport.create_fence(dev->runtimeTransport.context, 0,
            &dev->runtimeFenceOwners[i]));
         create.hSyncObject = dev->runtimeFenceOwners[i].handle;
         create.Info.MonitoredFence.FenceValueCPUVirtualAddress =
            const_cast<UINT64 *>(dev->runtimeFenceOwners[i].value);
      } else {
         hr = dev->kt.pfnCreateSynchronizationObject2Cb(dev->hRTDevice.handle, &create);
      }
      D3DKMT_HANDLE &object = i ? dev->runtimeIngress : dev->runtimeFence;
      object = create.hSyncObject;
      trace(TGD3D_TRACE_RUNTIME_CONTEXT, hr, 3, object != 0);
      if (FAILED(hr))
         return hr;
      if (!object || !create.Info.MonitoredFence.FenceValueCPUVirtualAddress)
         return E_FAIL;
      OBJECT_ATTRIBUTES attributes = {};
      attributes.Length = sizeof(attributes);
      HANDLE handle = nullptr;
      NTSTATUS status = share(1, &object, &attributes, D3DDDI_SYNC_OBJECT_ALL_ACCESS, &handle);
      if (status < 0 || !handle) {
         if (handle) CloseHandle(handle);
         return status < 0 ? HRESULT_FROM_NT(status) : E_FAIL;
      }
      VkImportSemaphoreWin32HandleInfoKHR import = {
         VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
      import.semaphore = i ? dev->ingress : dev->fence;
      import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
      import.handle = handle;
      wsi_win32_runtime_fence_import owner = {VK_STRUCTURE_TYPE_WSI_WIN32_RUNTIME_FENCE_IMPORT_MESA};
      if (dev->runtimeQueueAccepted) {
         owner.version = 1; owner.device_cookie = dev->hRTDevice.handle;
         owner.fence_token = dev->runtimeFenceOwners[i].token; import.pNext = &owner;
      }
      result = dev->vk.ImportSemaphoreWin32HandleKHR(dev->vkdev, &import);
      CloseHandle(handle);
      if (result != VK_SUCCESS)
         return resource_result(result);
      if (!i)
         dev->runtimeFenceValue = static_cast<const volatile UINT64 *>(
            create.Info.MonitoredFence.FenceValueCPUVirtualAddress);
   }
   return S_OK;
}

void sync_destroy(Device *dev)
{
   /* Close Vulkan imports before their runtime objects. */
   if (dev->ingress)
      dev->vk.DestroySemaphore(dev->vkdev, dev->ingress, nullptr);
   if (dev->fence)
      dev->vk.DestroySemaphore(dev->vkdev, dev->fence, nullptr);
   dev->ingress = dev->fence = VK_NULL_HANDLE;
   dev->runtimeFenceValue = nullptr;
   for (unsigned i = 0; i < 2; ++i) {
      if (dev->runtimeFenceOwners[i].token) {
         dev->runtimeTransport.release_fence(dev->runtimeTransport.context, dev->runtimeFenceOwners[i].token);
         dev->runtimeFenceOwners[i] = {};
         continue;
      }
      D3DKMT_HANDLE object = i ? dev->runtimeIngress : dev->runtimeFence;
      if (object && dev->kt.pfnDestroySynchronizationObjectCb) {
         D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT destroy = {};
         destroy.hSyncObject = object;
         dev->kt.pfnDestroySynchronizationObjectCb(dev->hRTDevice.handle, &destroy);
      }
   }
   dev->runtimeIngress = dev->runtimeFence = 0;
}

HRESULT cmd_create(Device *dev)
{
   VkCommandPoolCreateInfo info = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
   info.queueFamilyIndex = dev->caps->queueFamily;
   return resource_result(dev->vk.CreateCommandPool(dev->vkdev, &info, nullptr, &dev->cmdPool));
}

void cmd_destroy(Device *dev)
{
   for (auto pool : dev->framePools)
      dev->vk.DestroyDescriptorPool(dev->vkdev, pool, nullptr);
   for (auto pool : dev->freePools)
      dev->vk.DestroyDescriptorPool(dev->vkdev, pool, nullptr);
   for (auto &submitted : dev->submittedCommands)
      for (auto pool : submitted.pools)
         dev->vk.DestroyDescriptorPool(dev->vkdev, pool, nullptr);
   dev->framePools.clear();
   dev->freePools.clear();
   dev->submittedCommands.clear();
   dev->freeDeferred.clear();
   dev->sharedImages.clear();
   dev->gmWriter = {};
   dev->native.next = dev->native.end = nullptr;
   dev->commands.finish();
   if (dev->cmdPool)
      dev->vk.DestroyCommandPool(dev->vkdev, dev->cmdPool, nullptr);
   dev->cmdPool = VK_NULL_HANDLE;
   dev->cmd = VK_NULL_HANDLE;
}

/* ------------------------------------------------------------------ */

void bindings_reset(Device *dev)
{
   dev->native.touched = false;
   dev->dirty = DIRTY_ALL;
   dev->emittedVB = {};
   dev->emittedIB = VK_NULL_HANDLE;
   for (auto &stage : dev->stage) {
      stage.cbDirty = ~0u;
      stage.textures_changed();
      stage.bound = VK_NULL_HANDLE;
   }
   if (dev->directSrvs)
      memset(dev->handles, 0xff, sizeof(dev->handles));
   dev->textureSet = dev->texelBufferSet = VK_NULL_HANDLE;
}

/* NVK's part of a recording. */
static bool begin_nvk(Device *dev)
{
   VkCommandBuffer cmd = VK_NULL_HANDLE;
   if (!dev->freeCommands.empty()) {
      cmd = dev->freeCommands.back();
      dev->freeCommands.pop_back();
   } else {
      VkCommandBufferAllocateInfo info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      info.commandPool = dev->cmdPool;
      info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      info.commandBufferCount = 1;
      VkResult result = dev->vk.AllocateCommandBuffers(dev->vkdev, &info, &cmd);
      if (result != VK_SUCCESS) {
         /* QueryEnd (timestamps), Draw and Flush cannot report OOM. The
          * missing command cannot be skipped while keeping the device valid. */
         trace_error(resource_result(result), __FILE__, __LINE__);
         TG_ERROR(dev, D3DDDIERR_DEVICEREMOVED);
         return false;
      }
   }
   VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
   if (dev->vk.BeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
      /* It goes with its pool: keeping it could fail as well. */
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
      return false;
   }
   dev->cmd = cmd;
   const auto &direct = dev->vk.Gm20bDraw;
   if (direct.bind && direct.owner == dev->vkdev)
      direct.bind(dev->vkdev, cmd, &dev->gmWriter);
   /* It has to know that there are passes from here before it. */
   if (dev->native.known)
      dev->vk.Native.take(cmd);
   return true;
}

bool open_recording(Device *dev, bool nvk)
{
   if (FAILED(dev->lost))
      return false;
   if (dev->recording())
      return true;
   dev->native.known = dev->native.copying = false;
   if (dev->commands.usable()) {
      dev->commands.begin();
      /* What the CPU has written since the last recording may be in caches with
       * other contents. A command buffer of NVK's begins with that as well. */
      if (!nvk)
         native_words(dev, gm20b::DROP_HEADERS[0], gm20b::DROP_HEADERS[1], gm20b::DROP_HEADERS[2], gm20b::DROP_CONSTANTS);
   } else if (!begin_nvk(dev)) {
      return false;
   }
   dev->cmdHasWork = false;
   /* A new recording inherits no state. */
   bindings_reset(dev);
   dev->workSinceBarrier = true;
   /* Each submit waits for the preceding completion timeline value. */
   dev->barrierSerial = dev->writeSerial;
   dev->firstCommandQpc = trace_timing_enabled() ? qpc_now() : 0;
   return true;
}

void native_finish_copies(Device *dev)
{
   static_assert(sizeof(gm20b::COPIES_DONE) == CommandMemory::LAST_WORDS * sizeof(uint32_t));
   if (!dev->native.copying)
      return;
   dev->native.copying = false;
   for (const uint32_t word : gm20b::COPIES_DONE)
      *dev->commands.next++ = word;
}

/* NVK's command buffer behind everything which is recorded so far. Nothing
 * comes after the `last` call. */
static VkCommandBuffer hand_over(Device *dev, bool last)
{
#ifdef TGD3D_NATIVE_CHECKS
   if (dev->native.next) /* The words of an open pass would come too late. */
      __builtin_trap();
#endif
   if (!open_recording(dev, true))
      return VK_NULL_HANDLE;
   native_finish_copies(dev);
   const bool joins = !dev->cmd, words = dev->commands.pending();
   if (joins && !begin_nvk(dev))
      return VK_NULL_HANDLE;
   if (words) {
      uint32_t flags = joins && last ? NVK_TGD3D_NATIVE_ALONE : 0;
      dev->commands.hand_over([&](uint32_t *first, uint32_t count, bool header) {
         dev->vk.Native.append(dev->cmd, first, count, flags | (header ? NVK_TGD3D_NATIVE_HEADER : 0));
         flags = 0;
         dev->stats.commandWords += count;
      });
      /* A barrier from here does not reach the caches of compute shaders. */
      dev->workSinceBarrier = true;
   }
   if (!last && (joins || words))
      ++dev->stats.commandGaps;
   return dev->cmd;
}

VkCommandBuffer cmd_nvk(Device *dev)
{
   return hand_over(dev, false);
}

/* A barrier which either one can record is for who has recorded last. NVK's go
 * to the engine which it used then, and those from here to the 3D engine. */
static bool records_here(const Device *dev)
{
   return dev->commands.next && (!dev->cmd || dev->commands.pending());
}

void end_rendering(Device *dev)
{
   if (!dev->rendering)
      return;
   queries_stop(dev);
   if (dev->native.next)
      native_end(dev);
   else
      dev->vk.CmdEndRendering(dev->cmd);
   dev->workSinceBarrier = true;
   dev->rendering = dev->passReady = dev->depthSampled = false;
}

bool cmd_mark(Device *dev)
{
   if (!open_recording(dev))
      return false;
   dev->workSinceBarrier = dev->cmdHasWork = true;
   return true;
}

VkCommandBuffer cmd_draw(Device *dev)
{
   return cmd_mark(dev) ? cmd_nvk(dev) : VK_NULL_HANDLE;
}

bool prepare_image_writes(Device *dev, const ImageStorage *const *images, UINT count)
{
   if (FAILED(dev->lost)) return false;
   uint32_t incoming[WSI_WIN32_MAX_WRITTEN_PRIMARIES] = {};
   UINT unique = 0, additional = 0;
   for (UINT i = 0; i < count; ++i) {
      const uint32_t allocation = images[i] ? images[i]->writtenAllocation : 0;
      if (!allocation) continue;
      bool seen = false;
      for (UINT j = 0; j < unique; ++j) seen |= incoming[j] == allocation;
      if (seen) continue;
      if (unique == WSI_WIN32_MAX_WRITTEN_PRIMARIES) {
         TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED); return false;
      }
      incoming[unique++] = allocation;
      for (UINT j = 0; j < dev->writtenCount; ++j) seen |= dev->writtenAllocations[j] == allocation;
      additional += !seen;
   }
   /* Split before a complete operation acquires command/descriptor state.
    * Pending clears remain in their existing ordering domain; recursively
    * draining them here could execute a later clear before the current one. */
   if (dev->writtenCount + additional > WSI_WIN32_MAX_WRITTEN_PRIMARIES &&
       FAILED(flush_recorded(dev, false)))
      return false;
   return SUCCEEDED(dev->lost);
}

VkCommandBuffer cmd_begin(Device *dev, ImageStorage *write)
{
   end_rendering(dev);
   flush_pending_clears(dev, nullptr);
   const ImageStorage *image = write;
   if (!prepare_image_writes(dev, &image, 1))
      return VK_NULL_HANDLE;
   VkCommandBuffer cmd = cmd_nvk(dev);
   if (!cmd)
      return VK_NULL_HANDLE;
   dev->cmdHasWork = true;
   command_barrier(dev);
   dev->workSinceBarrier = true; // The caller now records its transfer/compute work.
   return cmd;
}

bool prepare_own_pass(Device *dev, ImageStorage &write, ImageStorage *read)
{
   end_rendering(dev);
   flush_pending_clears(dev, nullptr);
   const ImageStorage *image = &write;
   if (!prepare_image_writes(dev, &image, 1))
      return false;
   if (read)
      image_use(dev, *read, false);
   command_barrier(dev);
   image_use(dev, write, true);
   return cmd_mark(dev);
}

/* D3D's implicit ordering covers RAW, WAR and WAW hazards, including
 * attachment LOAD across separate dynamic rendering instances. */
void command_barrier(Device *dev)
{
   end_rendering(dev);
   // After this barrier, record further vk.Cmd* on the same command buffer through
   // cmd_draw/cmd_begin, or mark the work with buffer_written. Reads count for WAR.
   // A failed attachment setup can announce a write without recording a draw.
   if (dev->recording() && dev->barrierDedup && !dev->workSinceBarrier && dev->writeSerial == dev->barrierSerial)
      return;
   if (!open_recording(dev))
      return;
   if (records_here(dev)) {
      native_finish_copies(dev);
      native_words(dev, gm20b::WAIT_FOR_WRITES, gm20b::DROP_TEXELS, gm20b::DROP_BUFFERS, gm20b::WAIT_FOR_ENGINES);
   } else {
      VkMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
      barrier.srcStageMask = barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
      barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
      barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
      VkDependencyInfo info = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
      info.memoryBarrierCount = 1;
      info.pMemoryBarriers = &barrier;
      dev->vk.CmdPipelineBarrier2(dev->cmd, &info);
   }
   dev->cmdHasWork = true;
   dev->barrierSerial = dev->writeSerial;
   dev->workSinceBarrier = false;
   ++dev->frame.commandBarriers;
}

/* Before the first use of an image in this recording, or at all. Nothing which
 * is recorded has to be done first, only old contents have to go. */
static void image_barrier(Device *dev, const ImageStorage &storage, const VkImageMemoryBarrier2 &barrier)
{
   /* A new depth buffer can have memory of which only NVK knows. */
   if (records_here(dev) && !(storage.aspects & VK_IMAGE_ASPECT_DEPTH_BIT)) {
      native_words(dev, gm20b::DROP_TEXELS, gm20b::DROP_BUFFERS, gm20b::WAIT_FOR_ENGINES);
      return;
   }
   const VkCommandBuffer cmd = cmd_nvk(dev);
   if (!cmd)
      return;
   VkDependencyInfo info = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
   info.imageMemoryBarrierCount = 1;
   info.pImageMemoryBarriers = &barrier;
   dev->vk.CmdPipelineBarrier2(cmd, &info);
}

void image_use(Device *dev, ImageStorage &storage, bool write)
{
   if (write && storage.writtenAllocation) {
      bool seen = false;
      for (UINT i = 0; i < dev->writtenCount; ++i)
         seen |= dev->writtenAllocations[i] == storage.writtenAllocation;
      if (!seen) {
         if (dev->writtenCount == WSI_WIN32_MAX_WRITTEN_PRIMARIES) {
            TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED); return;
         }
         dev->writtenAllocations[dev->writtenCount++] = storage.writtenAllocation;
      }
   }
   storage.lastUse = dev->recordingSeq();
   if (dev->residencyChanged)
      runtime_use(dev, storage.runtime);
   if (storage.externalShared && storage.acquireSeq != dev->recordingSeq()) {
      end_rendering(dev);
      if (!open_recording(dev)) return;
      try {
         dev->sharedImages.push_back(storage.image);
      } catch (const std::bad_alloc &) {
         TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED); return;
      }
      VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
      barrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
      barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
      barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
      barrier.oldLayout = storage.layoutReady ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED;
      barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      barrier.srcQueueFamilyIndex = storage.layoutReady ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED;
      barrier.dstQueueFamilyIndex = storage.layoutReady ? dev->caps->queueFamily : VK_QUEUE_FAMILY_IGNORED;
      barrier.image = storage.image;
      barrier.subresourceRange = {storage.aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
      image_barrier(dev, storage, barrier);
      dev->workSinceBarrier = true;
      storage.layoutReady = true; storage.acquireSeq = dev->recordingSeq();
      dev->cmdHasWork = true;
   } else if (!storage.layoutReady) {
      /* Every image lives in GENERAL. Imported runtime allocations already
       * hold another owner's pixels, which the transition must keep. */
      end_rendering(dev);
      if (!open_recording(dev))
         return;
      dev->cmdHasWork = true;
      VkImageMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
      barrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
      barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
      barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
      barrier.oldLayout = storage.preinitialized ? VK_IMAGE_LAYOUT_PREINITIALIZED :
                                                   VK_IMAGE_LAYOUT_UNDEFINED;
      barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
      barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      barrier.image = storage.image;
      barrier.subresourceRange = {storage.aspects, 0, VK_REMAINING_MIP_LEVELS, 0,
                                  VK_REMAINING_ARRAY_LAYERS};
      image_barrier(dev, storage, barrier);
      dev->workSinceBarrier = true;
      storage.layoutReady = true;
   }
   if (write)
      storage.writeSerial = ++dev->writeSerial;
}

void buffer_written(Device *dev)
{
   dev->workSinceBarrier = true;
   dev->bufferWriteSerial = ++dev->writeSerial;
}

void barrier_for_read(Device *dev, uint64_t writeSerial)
{
   if (writeSerial <= dev->barrierSerial)
      return;
   command_barrier(dev);
}

/* Does the next pass draw into all of a view? It is as large as the smallest
 * of its attachments: in Direct3D 9 a depth buffer may be larger. */
static bool next_pass_covers(const Device *dev, const View *view)
{
   bool bound = false, covers = true;
   const auto attach = [&](const View *v) {
      if (!v)
         return;
      bound |= v == view;
      covers &= v->width >= view->width && v->height >= view->height && v->layers >= view->layers;
   };
   for (const View *rtv : dev->rtv)
      attach(rtv);
   attach(dev->dsv);
   return bound && covers;
}

/* Clears recorded before a draw become that render pass's load operation.
 * A clear of anything else is executed as its own one-attachment pass. */
void flush_pending_clears(Device *dev, const View *except_bound)
{
   if (dev->pendingClears.empty())
      return;
   const PendingClears clears = dev->pendingClears;
   dev->pendingClears.clear();
   for (const auto &clear : clears) {
      if (except_bound) {
         if (next_pass_covers(dev, clear.view)) {
            dev->pendingClears.push_back(clear);
            continue;
         }
      }
      View *view = clear.view;
      const ImageStorage *image = &view->res->storage;
      if (!prepare_image_writes(dev, &image, 1)) return;
      command_barrier(dev);
      image_use(dev, view->res->storage, true);
      if (!open_recording(dev))
         return;
      dev->cmdHasWork = true;
      VkRenderingAttachmentInfo attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      {
         /* Materializing a recorded clear inside Flush/Present/QueryEnd/Destroy
          * cannot report recoverable OOM or drop the clear while leaving lost == S_OK. */
         RemovalOnlyErrorScope errors(dev);
         attachment.imageView = view_get(view);
      }
      if (!attachment.imageView)
         return;
      attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      attachment.clearValue = clear.value;
      VkRenderingAttachmentInfo keep = attachment;
      keep.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      VkRenderingInfo info = {VK_STRUCTURE_TYPE_RENDERING_INFO};
      info.renderArea = {{0, 0}, {view->width, view->height}};
      info.layerCount = view->layers;
      if (view->type == ViewType::RTV) {
         info.colorAttachmentCount = 1;
         info.pColorAttachments = &attachment;
      } else {
         const uint16_t flags = view->formatFlags;
         if (flags & FMT_DEPTH)
            info.pDepthAttachment = (clear.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) ? &attachment : &keep;
         if (flags & FMT_STENCIL)
            info.pStencilAttachment = (clear.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) ? &attachment : &keep;
      }
      if (native_begin(dev, info, view->info.format)) {
         native_end(dev);
      } else {
         const VkCommandBuffer cmd = cmd_nvk(dev);
         if (!cmd)
            return;
         dev->vk.CmdBeginRendering(cmd, &info);
         dev->vk.CmdEndRendering(cmd);
      }
      dev->workSinceBarrier = true;
      if (trace_timing_enabled()) ++dev->stats.renderPasses;
   }
}

/* ------------------------------------------------------------------ */

static void destroy_deferred(Device *dev, const Deferred &d);

bool reserve_deferred(Device *dev, size_t count)
{
   while (dev->freeDeferred.size() < dev->deferredReserved + count) {
      try {
         dev->freeDeferred.emplace_back();
      } catch (const std::bad_alloc &) {
         return false;
      }
   }
   dev->deferredReserved += count;
   return true;
}

void unreserve_deferred(Device *dev, size_t count)
{
   dev->deferredReserved = dev->deferredReserved > count ? dev->deferredReserved - count : 0;
}

static bool has_pending_dependent(const Device *dev, DeferredType type, uint64_t handle)
{
   for (const Deferred &item : dev->deferred) {
      if (type == DeferredType::Image) {
         if (item.type == DeferredType::ImageView && item.image == (VkImage)handle)
            return true;
      } else if (type == DeferredType::Memory) {
         if (item.type == DeferredType::ImageView || item.type == DeferredType::Image)
            return true;
      } else if (type == DeferredType::Runtime) {
         if (item.type == DeferredType::ImageView || item.type == DeferredType::Image ||
             item.type == DeferredType::Memory)
            return true;
      }
   }
   return false;
}

void defer(Device *dev, DeferredType type, uint64_t handle, uint64_t seq, VkImage image)
{
   if (!handle)
      return;
   if (dev->deferredReserved)
      --dev->deferredReserved;
   if (!dev->freeDeferred.empty()) {
      auto it = dev->freeDeferred.begin();
      *it = {type, seq, handle, image};
      dev->deferred.splice(dev->deferred.end(), dev->freeDeferred, it);
      return;
   }
   try {
      dev->deferred.push_back({type, seq, handle, image});
      return;
   } catch (const std::bad_alloc &) {
   }
   if (SUCCEEDED(dev->lost) && (seq == 0 || sequence_done(dev, seq))) {
      retire(dev, false);
      if (!dev->freeDeferred.empty()) {
         auto it = dev->freeDeferred.begin();
         *it = {type, seq, handle, image};
         dev->deferred.splice(dev->deferred.end(), dev->freeDeferred, it);
         return;
      }
      if (SUCCEEDED(dev->lost) && !has_pending_dependent(dev, type, handle)) {
         destroy_deferred(dev, {type, seq, handle, image});
         return;
      }
   }
   /* Host allocation for an in-flight retirement record failed, or an earlier
    * dependent handle could not be drained before this parent/backing. Never
    * prematurely free the handle or advance the queue fence on CPU; mark the
    * device lost and retain device/ICD ownership until process exit. */
   dev->unqueuedDeferredHandles = true;
   TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
}

static void destroy_deferred(Device *dev, const Deferred &d)
{
   switch (d.type) {
   case DeferredType::Image:
      dev->vk.DestroyImage(dev->vkdev, (VkImage)d.handle, nullptr);
      break;
   case DeferredType::Memory:
      dev->vk.FreeMemory(dev->vkdev, (VkDeviceMemory)d.handle, nullptr);
      break;
   case DeferredType::ImageView:
      dev->vk.DestroyImageView(dev->vkdev, (VkImageView)d.handle, nullptr);
      break;
   case DeferredType::BufferView:
      dev->vk.DestroyBufferView(dev->vkdev, (VkBufferView)d.handle, nullptr);
      break;
   case DeferredType::Sampler:
      dev->vk.DestroySampler(dev->vkdev, (VkSampler)d.handle, nullptr);
      break;
   case DeferredType::Shader:
      dev->vk.DestroyShaderEXT(dev->vkdev, (VkShaderEXT)d.handle, nullptr);
      break;
   case DeferredType::PipelineLayout:
      dev->vk.DestroyPipelineLayout(dev->vkdev, (VkPipelineLayout)d.handle, nullptr);
      break;
   case DeferredType::SetLayout:
      dev->vk.DestroyDescriptorSetLayout(dev->vkdev, (VkDescriptorSetLayout)d.handle, nullptr);
      break;
   case DeferredType::QueryPool:
      dev->vk.DestroyQueryPool(dev->vkdev, (VkQueryPool)d.handle, nullptr);
      break;
   case DeferredType::Runtime: {
      HRESULT hr = runtime_destroy(reinterpret_cast<RuntimeResource *>((uintptr_t)d.handle));
      if (FAILED(hr))
         TG_ERROR(dev, hr);
      break;
   }
   }
}

void retire(Device *dev, bool force)
{
   if (!force && FAILED(dev->lost))
      return;
   const uint64_t done = force ? UINT64_MAX : dev->completed();
   if (!force && FAILED(dev->lost))
      return;
   /* Final teardown destroys the command pool and the submitted descriptor
    * pools directly in cmd_destroy. Only reset objects for actual reuse. */
   while (!force && !dev->submittedCommands.empty() && dev->submittedCommands.front().seq <= done) {
      SubmittedCommands &submitted = dev->submittedCommands.front();
      VkResult reset = dev->vk.ResetCommandBuffer(submitted.cmd, 0);
      for (auto pool : submitted.pools) {
         if (reset != VK_SUCCESS) break;
         reset = dev->vk.ResetDescriptorPool(dev->vkdev, pool, 0);
      }
      if (reset == VK_ERROR_OUT_OF_HOST_MEMORY || reset == VK_ERROR_OUT_OF_DEVICE_MEMORY) {
         /* Completion already established ownership. Losing an optional
          * reuse cache to memory pressure does not invalidate completed work. */
         dev->vk.FreeCommandBuffers(dev->vkdev, dev->cmdPool, 1, &submitted.cmd);
         for (auto pool : submitted.pools)
            dev->vk.DestroyDescriptorPool(dev->vkdev, pool, nullptr);
         dev->submittedCommands.pop_front();
         continue;
      }
      if (reset != VK_SUCCESS) {
         TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
         return;
      }
      /* Keep the submission record as owner until every reset succeeds.
       * Cache growth is optional. Under host-memory pressure release the
       * already completed objects instead of throwing through the DDI. */
      try {
         dev->freePools.insert(dev->freePools.end(), submitted.pools.begin(),
                               submitted.pools.end());
      } catch (const std::bad_alloc &) {
         for (auto pool : submitted.pools)
            dev->vk.DestroyDescriptorPool(dev->vkdev, pool, nullptr);
      }
      try {
         dev->freeCommands.push_back(submitted.cmd);
      } catch (const std::bad_alloc &) {
         dev->vk.FreeCommandBuffers(dev->vkdev, dev->cmdPool, 1, &submitted.cmd);
      }
      dev->submittedCommands.pop_front();
   }
   /* Deferred objects are queued in sequence order per kind, but a resource
    * destroyed early may carry an older sequence than its neighbours. */
   retire_shader_programs(dev, done);
   for (auto it = dev->deferred.begin(); it != dev->deferred.end();) {
      if (it->seq <= done) {
         Deferred d = *it;
         auto doneIt = it++;
         dev->freeDeferred.splice(dev->freeDeferred.end(), dev->deferred, doneIt);
         destroy_deferred(dev, d);
      } else {
         ++it;
      }
   }
   slices_retire(dev, done);
   while (dev->deferred.empty() && dev->freeDeferred.size() > dev->deferredReserved + 64)
      dev->freeDeferred.pop_back();
}

static HRESULT wait_cpu(Device *dev, uint64_t seq, tgd3d_wait_reason reason)
{
   if (FAILED(dev->lost))
      return dev->lost;
   const uint64_t completed = dev->completed();
   if (FAILED(dev->lost))
      return dev->lost;
   if (completed >= seq)
      return S_OK;
   const uint64_t begin = qpc_now();
   const uint64_t entering[4] = {begin, 0, 0, 0};
   const uint64_t requested[6] = {(uint64_t)reason, seq, 0, 0, 0, 0};
   trace_timing(TGD3D_TIMING_CPU_WAIT_BEGIN, E_PENDING, dev->submitted,
                completed, entering, requested);
   VkSemaphoreWaitInfo wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
   wait.semaphoreCount = 1;
   wait.pSemaphores = &dev->fence;
   wait.pValues = &seq;
   VkResult result = VK_TIMEOUT;
   /* The driver sleeps on the fence's kernel event. Exhausting this wait
    * fails the device; it does not establish GPU completion or permit
    * in-flight resources to be retired. */
   for (int second = 0; second < 30 && result == VK_TIMEOUT; second++)
      result = !dev->nativeQueue.context ? dev->vk.WaitSemaphores(dev->vkdev, &wait, UINT64_C(1000000000)) :
         dev->runtimeTransport.wait_cpu(dev->runtimeTransport.context, dev->runtimeFenceOwners[0].token, seq, 1000);
   const uint64_t end = qpc_now();
   if (reason == TGD3D_WAIT_BACKPRESSURE)
      dev->stats.backpressureNs += qpc_nanoseconds(end - begin);
   const uint64_t qpc[4] = {begin, end, 0, 0};
   const uint64_t value[6] = {(uint64_t)reason, seq, (uint32_t)result, 0, 0, 0};
   const uint64_t after = result == VK_SUCCESS ? dev->completed() : completed;
   const bool reached = result == VK_SUCCESS && SUCCEEDED(dev->lost) && after >= seq;
   trace_timing(TGD3D_TIMING_CPU_WAIT, reached ? S_OK : E_FAIL, dev->submitted,
                after, qpc, value);
   if (!reached) {
      if (SUCCEEDED(dev->lost))
         TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
      return dev->lost;
   }
   /* The completion sample used by timing can itself report device loss. */
   return dev->lost;
}

bool cleanup_idle(Device *dev)
{
   const VkResult result = dev->vk.DeviceWaitIdle(dev->vkdev);
   const uint64_t render = dev->runtimeFenceValue ? *dev->runtimeFenceValue : 0;
   const bool fenceProvesIdle = dev->runtimeFenceValue ?
      render != UINT64_MAX && (dev->uncertainSubmit ? render > dev->submitted : render >= dev->submitted) :
      !dev->uncertainSubmit || !dev->nvk;
   if (result == VK_SUCCESS && fenceProvesIdle)
      return true;

   if (SUCCEEDED(dev->lost))
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
   /* A local removal notification does not isolate the independent NVK
    * context. The runtime-owned queue, when negotiated, has an explicit
    * context destruction operation with its own checked result. */
   if (dev->runtimeQueue)
      return SUCCEEDED(runtime_queue_quiesce(dev));
   /* The optional external-host Vulkan control uses its provider's public
    * lost-device lifetime rules, rather than NVK's KMT fence status. */
   return !dev->nvk && result == VK_ERROR_DEVICE_LOST;
}

HRESULT wait_sequence(Device *dev, uint64_t seq, tgd3d_wait_reason reason)
{
   if (seq > dev->submitted) {
      HRESULT hr = flush(dev, false);
      if (FAILED(hr))
         return hr;
      /* Without any work in the recording there was nothing to submit. */
      seq = std::min(seq, dev->submitted);
   }
   HRESULT hr = wait_cpu(dev, seq, reason);
   if (FAILED(hr))
      return hr;
   retire(dev);
   return dev->lost;
}

static HRESULT gate_runtime(Device *dev)
{
   if (dev->oneContext || dev->gated >= dev->submitted || !dev->runtimeFence || !dev->hContext)
      return S_OK;
   /* Queued, not waited: the runtime context executes nothing after this
    * point until the render queue has signalled `submitted`. */
   D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU wait = {};
   wait.hContext = dev->hContext;
   wait.ObjectCount = 1;
   wait.ObjectHandleArray = &dev->runtimeFence;
   wait.MonitoredFenceValueArray = &dev->submitted;
   trace(TGD3D_TRACE_SUBMIT_PHASE, E_PENDING, 3, dev->submitted);
   HRESULT hr = dev->kt.pfnWaitForSynchronizationObjectFromGpuCb(dev->hRTDevice.handle, &wait);
   trace(TGD3D_TRACE_SUBMIT_PHASE, hr, 3, dev->submitted);
   if (FAILED(hr))
      return hr;
   dev->gated = dev->submitted;
   return S_OK;
}

/* Everything that is recorded, in a command buffer of NVK's. */
static VkResult submit_commands(Device *dev, VkCommandBuffer cmd, uint64_t value)
{
   VkSemaphoreSubmitInfo waits[2] = {};
   uint32_t waitCount = 0;
   if (dev->submitted && !dev->oneContext) {
      auto &wait = waits[waitCount++];
      wait = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
      wait.semaphore = dev->fence;
      wait.value = dev->submitted;
      wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
   }
   if (dev->runtimeIngress) {
      auto &wait = waits[waitCount++];
      wait = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
      wait.semaphore = dev->ingress;
      wait.value = value;
      wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
   }
   VkSemaphoreSubmitInfo signal = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
   signal.semaphore = dev->fence;
   signal.value = value;
   signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
   VkCommandBufferSubmitInfo buffer = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
   buffer.commandBuffer = cmd;
   VkSubmitInfo2 submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
   wsi_win32_written_primaries written = {VK_STRUCTURE_TYPE_WSI_WIN32_WRITTEN_PRIMARIES_MESA};
   written.version = 1; written.count = dev->writtenCount;
   memcpy(written.allocations, dev->writtenAllocations, written.count * sizeof(uint32_t));
   if (written.count) submit.pNext = &written;
   submit.waitSemaphoreInfoCount = waitCount;
   submit.pWaitSemaphoreInfos = waits;
   submit.commandBufferInfoCount = 1;
   submit.pCommandBufferInfos = &buffer;
   submit.signalSemaphoreInfoCount = 1;
   submit.pSignalSemaphoreInfos = &signal;
   return dev->vk.QueueSubmit2(dev->queue, 1, &submit, VK_NULL_HANDLE);
}

/* The same without NVK, which has recorded nothing of it and is not asked for
 * anything, unless it still has to do something with the objects which the
 * words use. The context gets to one submission after the other, so none has
 * to wait for those before it. If the runtime has no other one either, there
 * is nothing to wait for at all. */
static VkResult submit_words(Device *dev, uint64_t value)
{
   const nvk_tgd3d_native_queue &queue = dev->nativeQueue;
   const wsi_win32_runtime &runtime = dev->runtimeTransport;
   VkResult result = VK_SUCCESS;
   const uint64_t work = __atomic_load_n(queue.work, __ATOMIC_ACQUIRE);
   if (work != dev->queueWork) {
      dev->stats.submission |= FrameStats::PREPARED;
      result = dev->vk.Native.prepare(dev->queue);
      if (result != VK_SUCCESS)
         return result;
      dev->queueWork = work;
   }
   if (dev->runtimeIngress)
      result = runtime.gpu_sync(runtime.context, queue.context, false, 1, &dev->runtimeIngress, &value);
   dev->commands.hand_over([&](uint32_t *words, uint32_t count, bool header) {
#ifdef TGD3D_NATIVE_CHECKS
      if (!header) /* Somebody else has a part of this recording. */
         __builtin_trap();
#endif
      if (result == VK_SUCCESS && header)
         result = runtime_queue_submit(dev, words, count);
      dev->stats.commandWords += count;
      ++dev->stats.parts;
   });
   return result == VK_SUCCESS ? runtime.gpu_sync(runtime.context, queue.context, true, 1, &dev->runtimeFence, &value) : result;
}

static HRESULT flush_recorded(Device *dev, bool waitForSpace)
{
   if (FAILED(dev->lost))
      return dev->lost;
   bool submittedWork = false;
   if (dev->recording() && dev->cmdHasWork) {
      end_rendering(dev);
      if (FAILED(dev->lost))
         return dev->lost;
      /* Restore evicted backing before either queue can execute this batch.
       * Paging completion is independent of, and cannot advance, the render fence.
       * New memory may be on its way as well: nothing behind this gets ahead of it. */
      const bool timing = trace_timing_enabled();
      ResidencyRestore restore;
      const uint64_t restoreBegin = timing ? qpc_now() : 0;
      HRESULT residency = prepare_resource_residency(dev, timing ? &restore : nullptr);
      if (SUCCEEDED(residency)) residency = gate_paging(dev);
      const uint64_t restoreEnd = timing ? qpc_now() : 0;
      if (FAILED(residency)) {
         TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
         return dev->lost;
      }
      /* Every shared optimal image used by this recording leaves in GENERAL
       * before the real NVK fence is signaled. The runtime queue's GPU wait
       * then orders the next owner's access; no CPU completion is invented.
       * Track image handles, not Resource pointers, because DXGI may rotate
       * logical resource identities before this command buffer is submitted.
       *
       * Coherent upload/readback storage still needs a device-to-host
       * memory dependency before a CPU fence wait can expose GPU writes. */
      if (records_here(dev)) {
         /* That is one thing here: all writes are in memory. */
         native_finish_copies(dev);
         native_words(dev, gm20b::WAIT_FOR_WRITES, gm20b::WAIT_FOR_ENGINES);
         /* There may have been no room for that and no memory for more. Then
          * what is there now must not run, see CommandMemory::grow(). */
         if (FAILED(dev->lost))
            return dev->lost;
      } else {
         for (VkImage image : dev->sharedImages) {
            VkImageMemoryBarrier2 release = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            release.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            release.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
            release.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
            release.oldLayout = release.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            release.srcQueueFamilyIndex = dev->caps->queueFamily;
            release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            release.image = image;
            release.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0,
                                        VK_REMAINING_ARRAY_LAYERS};
            VkDependencyInfo info = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            info.imageMemoryBarrierCount = 1; info.pImageMemoryBarriers = &release;
            dev->vk.CmdPipelineBarrier2(dev->cmd, &info);
         }
         VkMemoryBarrier2 host = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
         host.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
         host.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
         host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
         host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
         VkDependencyInfo dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
         dependency.memoryBarrierCount = 1;
         dependency.pMemoryBarriers = &host;
         dev->vk.CmdPipelineBarrier2(dev->cmd, &dependency);
      }
      const uint64_t submit_begin = timing ? qpc_now() : 0;
      /* A command buffer is only needed if NVK has recorded something. */
      const bool native = dev->nativeQueue.context && !dev->cmd;
      VkCommandBuffer cmd = VK_NULL_HANDLE;
      std::list<SubmittedCommands> pending;
      if (!native) {
         cmd = hand_over(dev, true);
         /* No borrowed writer may outlive a recording, even on a failed End. */
         dev->gmWriter = {};
         if (!cmd)
            return dev->lost;
         if (dev->vk.EndCommandBuffer(cmd) != VK_SUCCESS) {
            TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
            return dev->lost;
         }
         /* Allocate a detached ownership record before either queue callback.
          * Once QueueSubmit2 succeeds, publishing the command and its pools must
          * not allocate or throw. Keep this record invisible to retire() until
          * submission succeeds; early returns leave framePools owned by dev. */
         try {
            pending.emplace_back();
         } catch (const std::bad_alloc &) {
            TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
            return dev->lost;
         }
      }
      const uint64_t value = dev->submitted + 1;
      if (dev->runtimeIngress) {
         D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU prepare = {};
         prepare.hContext = dev->hContext;
         prepare.ObjectCount = 1;
         prepare.ObjectHandleArray = &dev->runtimeIngress;
         prepare.MonitoredFenceValueArray = &value;
         trace(TGD3D_TRACE_SUBMIT_PHASE, E_PENDING, 1, value);
         HRESULT hr = dev->kt.pfnSignalSynchronizationObjectFromGpuCb(
            dev->hRTDevice.handle, &prepare);
         trace(TGD3D_TRACE_SUBMIT_PHASE, hr, 1, value);
         if (FAILED(hr)) {
            TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
            return dev->lost;
         }
      }
      trace(TGD3D_TRACE_SUBMIT_PHASE, E_PENDING, 2, value);
      const VkResult result = native ? submit_words(dev, value) : submit_commands(dev, cmd, value);
      trace(TGD3D_TRACE_SUBMIT_PHASE, result == VK_SUCCESS ? S_OK : E_FAIL, 2, value);
      if (timing) {
         const uint64_t qpc[4] = {restoreBegin, restoreEnd, 0, 0};
         const uint64_t counts[6] = {restore.allocations, restore.allocations, (uintptr_t)dev, (uint32_t)result,
                                     restore.ticks, 0};
         trace_timing(TGD3D_TIMING_RESIDENCY_SCAN, result == VK_SUCCESS ? S_OK : E_FAIL,
                      value, 0, qpc, counts);
      }
      if (result != VK_SUCCESS) {
         /* No wait is queued for a failed submission. Never fabricate GPU
          * completion on the CPU: older submissions can still own memory. */
         dev->uncertainSubmit = true;
         TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
         return dev->lost;
      }
      dev->sharedImages.clear();
      dev->writtenCount = 0;
      if (!native) {
         SubmittedCommands &done = pending.front();
         done.cmd = cmd;
         done.seq = value;
         done.pools.swap(dev->framePools);
         dev->submittedCommands.splice(dev->submittedCommands.end(), pending);
      }
      dev->cmd = VK_NULL_HANDLE;
      dev->commands.finish();
      dev->cmdHasWork = false;
      dev->submitted = value;
      submittedWork = true;
      if (timing) {
         ++dev->frame.submits;
         dev->frame.draws += dev->stats.draws;
         dev->frame.renderPasses += dev->stats.renderPasses;
      }
      if (submit_begin) {
         const uint64_t qpc[4] = {dev->firstCommandQpc, submit_begin, qpc_now(), 0};
         const uint64_t values[6] = {dev->stats.draws, dev->stats.renderPasses,
            dev->stats.uploadBytes, dev->stats.copyBytes, dev->stats.readbackBytes,
            (uint64_t(dev->stats.gm20bDraws) << 32) | dev->stats.gm20bFallbacks};
         trace_timing(TGD3D_TIMING_SUBMIT, result == VK_SUCCESS ? S_OK : E_FAIL, value,
                      dev->completed(), qpc, values);
         if (dev->vk.GmShader.upload && dev->stats.draws)
            trace(TGD3D_TRACE_GM20B_USE, result == VK_SUCCESS ? S_OK : E_FAIL,
                  value, dev->stats.gm20bUsage());
         if (dev->stats.gm20bPrepared || (dev->vk.GmShader.upload && dev->stats.draws)) {
            const uint32_t flags = dev->gm20bCompileFlags.load(std::memory_order_relaxed);
            trace(TGD3D_TRACE_GM20B_STATE, result == VK_SUCCESS ? S_OK : E_FAIL, value,
                  (uint64_t(flags) << 32) | dev->stats.gm20bPrepared);
         }
         if (dev->native.enabled && dev->stats.renderPasses)
            trace(TGD3D_TRACE_GM20B_NATIVE, result == VK_SUCCESS ? S_OK : E_FAIL, value,
                  (uint64_t(dev->stats.nativeDraws) << 32) | dev->stats.nativePasses);
         if (dev->native.batch && dev->stats.nativeDraws)
            trace(TGD3D_TRACE_GM20B_BATCH, result == VK_SUCCESS ? S_OK : E_FAIL, value,
                  (uint64_t(dev->stats.nativePacked()) << 32) | dev->stats.nativePackets());
         if (dev->commands.usable())
            trace(TGD3D_TRACE_GM20B_COMMANDS, result == VK_SUCCESS ? S_OK : E_FAIL, value,
                  (uint64_t(dev->stats.commandWords) << 32) | dev->stats.commandGaps);
         if (dev->native.copies && (dev->stats.nativeCopies || dev->stats.otherCopies))
            trace(TGD3D_TRACE_GM20B_COPIES, result == VK_SUCCESS ? S_OK : E_FAIL, value,
                  (uint64_t(dev->stats.nativeCopies) << 32) | dev->stats.otherCopies);
         if (dev->vk.NativeMemory && (dev->stats.nativeMemories || dev->stats.otherMemories))
            trace(TGD3D_TRACE_GM20B_MEMORY, result == VK_SUCCESS ? S_OK : E_FAIL, value,
                  (uint64_t(dev->stats.nativeMemories) << 32) | dev->stats.otherMemories);
         if (dev->native.blits && (dev->stats.nativeBlits || dev->stats.otherBlits))
            trace(TGD3D_TRACE_GM20B_BLITS, result == VK_SUCCESS ? S_OK : E_FAIL, value,
                  (uint64_t(dev->stats.nativeBlits) << 32) | dev->stats.otherBlits);
         if (dev->nativeQueue.context || dev->oneContext || dev->stats.submission)
            trace(TGD3D_TRACE_GM20B_SUBMIT, result == VK_SUCCESS ? S_OK : E_FAIL, value,
                  (uint64_t(dev->stats.parts) << 32) | dev->stats.submission | (native ? 0u : FrameStats::NVK) |
                  (dev->oneContext ? FrameStats::ONE_CONTEXT : 0u));
      }
      dev->stats.gm20bTotals = dev->stats.gm20bMask = dev->stats.gm20bStart = 0;
      dev->stats.draws = dev->stats.renderPasses = 0;
      dev->stats.gm20bDraws = dev->stats.gm20bFallbacks = dev->stats.gm20bPrepared = 0;
      dev->stats.nativeDraws = dev->stats.nativePasses = 0;
      dev->stats.nativeCalls = dev->stats.nativeLarge = dev->stats.nativeEmpty = dev->stats.nativeJoined = 0;
      dev->stats.commandWords = dev->stats.commandGaps = 0;
      dev->stats.nativeCopies = dev->stats.otherCopies = 0;
      dev->stats.nativeMemories = dev->stats.otherMemories = 0;
      dev->stats.nativeBlits = dev->stats.otherBlits = 0;
      dev->stats.parts = dev->stats.submission = 0;
      dev->stats.uploadBytes = dev->stats.copyBytes = dev->stats.readbackBytes = 0;

   } else if (FAILED(gate_paging(dev))) {
      /* What is presented now may be there only since a moment ago. */
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
      return dev->lost;
   } else {
      dev->stats.submission = 0; /* The next submission has not waited for that. */
   }
   /* Every submission, including upload/readback-triggered ones, must be
    * visible to subsequent runtime signals and waits, even if the optional
    * post-submit timing sample just observed device loss. */
   HRESULT hr = gate_runtime(dev);
   if (FAILED(hr)) {
      if (SUCCEEDED(dev->lost))
         TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
      return dev->lost;
   }
   if (FAILED(dev->lost))
      return dev->lost;
   retire(dev);
   /* Retirement reads the real completion fence. A failed read cannot be
    * turned into a successful Flush/Present/SetDisplayMode by returning the
    * earlier runtime-queue gate result. Keep outstanding objects owned. */
   if (FAILED(dev->lost))
      return dev->lost;
#ifdef TGD3D_CPU_SYNC_CONTROL
   /* Ordinary Flush, Present and shared-resource release must complete the
    * rendering before the runtime can signal its own context. Polling calls
    * still submit without waiting, preserving DONOTWAIT / QueryGetData. */
   if (waitForSpace && SUCCEEDED(hr)) {
      hr = wait_cpu(dev, dev->submitted, TGD3D_WAIT_SYNC_CONTROL);
      if (FAILED(hr))
         return hr;
      retire(dev);
   }
#else
   if (waitForSpace && SUCCEEDED(hr) && dev->submitted > TGD3D_MAX_IN_FLIGHT) {
      // retire() just sampled the submission fence. If space is still
      // tight, wait_cpu() rechecks completion before it sleeps.
      const uint64_t target = dev->submitted - TGD3D_MAX_IN_FLIGHT;
      if (dev->completedCache < target) {
         hr = wait_cpu(dev, target, TGD3D_WAIT_BACKPRESSURE);
         if (FAILED(hr))
            return hr;
         retire(dev);
      }
   }
#endif
   const HRESULT out = FAILED(hr) ? hr : dev->lost;
   if (submittedWork && SUCCEEDED(out))
      mark_amortized_processing(dev);
   return out;
}

HRESULT flush(Device *dev, bool waitForSpace)
{
   if (FAILED(dev->lost)) return dev->lost;
   flush_pending_clears(dev, nullptr);
   return flush_recorded(dev, waitForSpace);
}

HRESULT flush_present(Device *dev, uint64_t *submitEnd)
{
#ifdef TGD3D_CPU_SYNC_CONTROL
   // The diagnostic synchronous bridge also covers presentation.
   HRESULT hr = flush(dev, true);
#else
   HRESULT hr = flush(dev, false);
#endif
   if (submitEnd) *submitEnd = qpc_now();
   if (FAILED(hr)) return hr;

   const unsigned slot = dev->presentCursor;
   const uint64_t target = dev->presentSeq[(slot + 4 - dev->presentLatency) % 4];
   dev->presentSeq[slot] = dev->submitted;
   dev->presentCursor = (slot + 1) % 4;
   if (target > dev->completedCache) {
      hr = wait_cpu(dev, target, TGD3D_WAIT_BACKPRESSURE);
      if (FAILED(hr)) return hr;
      retire(dev);
   }
   return dev->lost;
}

void trace_frame(Device *dev, HRESULT hr)
{
   if (trace_timing_enabled()) {
      const FrameCounters &f = dev->frame;
      const uint64_t values[6] = {f.submits, f.renderPasses, f.draws,
         (uint64_t(f.sliceAlloc) << 32) | f.sliceReuse,
         (uint64_t(f.chunkCreate) << 32) | f.commandBarriers,
         (uint64_t(f.vertexBinds) << 32) | f.indexBinds};
      const uint64_t stamps[4] = {qpc_now(), 0, 0, 0};
      trace_timing(TGD3D_TIMING_FRAME, hr, dev->submitted, dev->completedCache, stamps, values);
   }
   // Both Present paths already consumed backpressure before PresentCb.
   // Any waits recorded during a reentrant callback belong to the next frame.
   dev->frame = {};
}

}
