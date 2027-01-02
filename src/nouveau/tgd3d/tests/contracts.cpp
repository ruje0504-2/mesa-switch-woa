/* SPDX-License-Identifier: MIT
 * CPU controls of the production DDI code. No Vulkan driver is loaded.
 */
#include "tgd3d.h"
#include "gm20b/signature.h"
#include "nouveau/vulkan/nvk_mme_slots.h"
#include "util/disk_cache.h"
#include "vulkan/util/vk_internal_exts.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <d3dcompiler.h>
#include "submodules/spirv_headers/include/spirv/unified1/spirv.h"
#include "gallium/targets/d3d10umd/tests/tri_vs_4_0.h"
#include "gallium/targets/d3d10umd/tests/tri_ps_4_0.h"

using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)
template<typename T> static T handle(uintptr_t n) { return (T)n; }
template<typename T> struct Stub;
template<typename R, typename... A> struct Stub<R(VKAPI_PTR *)(A...)> {
   static R VKAPI_CALL call(A...) { if constexpr (!std::is_void_v<R>) return R{}; }
};
static uint64_t completedValue;
static unsigned signals, submissions, gates, cpuWaits, cpuSignals, barriers, viewsDestroyed;
static unsigned failAt, layouts, descriptorSets, updates, setErrorCalls;
static HRESULT lastError;
static std::vector<unsigned> events;
static std::vector<std::vector<uint32_t>> writtenBatches;
static std::vector<uint32_t> cbBindings;
static VkDeviceSize cbOffsets[3];
static VkDeviceSize cbRanges[3];
static VkBuffer cbBuffers[3];
static const char *shaderOutput;
static Shader *failedShader;
static void *shaderAllocations[3];
static unsigned shaderAllocationFrees;
static VkResult shaderFailure;
static unsigned shaderBackendCalls;

/* Fault injection surrounds the actual production submission path. */
static bool failNextNew, countNewAfterSubmit;
static unsigned newAfterSubmit;
static bool countTextureAllocations;
static unsigned textureAllocations;
/* Compilers may take it that operator new looks at nothing. */
static thread_local volatile int programFailNewAfter = -1;
int program_fail_new_after(int count) { const int before = programFailNewAfter; programFailNewAfter = count; return before; }
static std::atomic<long> liveAllocations;
long program_live_allocations() { return liveAllocations; }
/* The same for this thread alone. A thread which an earlier contract has done
 * with may still be about to leave, and release something meanwhile. */
static thread_local volatile long ownAllocations;
long program_own_allocations() { return ownAllocations; }
/* When this block is released the next one of that size comes to its place, as
 * any allocator may have it. That goes for this thread, and ends with null. */
static thread_local struct { void *block; size_t bytes; bool left; } handedOn;
void program_hand_on(void *block, size_t bytes)
{
   if (handedOn.left) std::free(handedOn.block);
   handedOn = {block, bytes, false};
}
/* The size of a block which this thread has got not long ago, or zero. */
static thread_local struct { struct { void *block; size_t bytes; } last[1024]; unsigned next; } handedOut;
size_t program_block_bytes(void *block)
{
   for (unsigned i = 1; i <= std::size(handedOut.last); ++i) {
      const auto &one = handedOut.last[(handedOut.next - i) % std::size(handedOut.last)];
      if (one.block == block) return one.bytes;
   }
   return 0;
}
static void *hand_out(void *block, size_t bytes)
{
   ++liveAllocations; ownAllocations = ownAllocations + 1;
   handedOut.last[handedOut.next++ % std::size(handedOut.last)] = {block, bytes};
   return block;
}
void shader_cache_fail_next_new() { failNextNew = true; }
void *operator new(size_t bytes)
{
   if (programFailNewAfter == 0) throw std::bad_alloc();
   if (programFailNewAfter > 0) programFailNewAfter = programFailNewAfter - 1;
   if (failNextNew) { failNextNew = false; throw std::bad_alloc(); }
   if (countNewAfterSubmit) ++newAfterSubmit;
   if (countTextureAllocations) ++textureAllocations;
   if (handedOn.left && handedOn.bytes == bytes) {
      handedOn.left = false;
      return hand_out(std::exchange(handedOn.block, nullptr), bytes);
   }
   if (void *p = std::malloc(bytes ? bytes : 1)) return hand_out(p, bytes);
   throw std::bad_alloc();
}

/* These lead there as those of the library do, unlike those of a sanitizer. */
void *operator new(size_t bytes, const std::nothrow_t &) noexcept
{
   try { return ::operator new(bytes); } catch (const std::bad_alloc &) { return nullptr; }
}
void *operator new[](size_t bytes) { return ::operator new(bytes); }
void *operator new[](size_t bytes, const std::nothrow_t &none) noexcept { return ::operator new(bytes, none); }

/* Observe the real vector deallocations of a failed CreateShader. Do not
 * inspect its private storage after its C++ lifetime has ended. */
void operator delete(void *p) noexcept
{
   for (void *&allocation : shaderAllocations) {
      if (p && allocation == p) {
         allocation = nullptr;
         ++shaderAllocationFrees;
      }
   }
   if (p) { --liveAllocations; ownAllocations = ownAllocations - 1; }
   if (p && p == handedOn.block && !handedOn.left) {
      handedOn.left = true;
      return;
   }
   std::free(p);
}

void operator delete(void *p, size_t) noexcept { ::operator delete(p); }
void operator delete[](void *p) noexcept { ::operator delete(p); }
void operator delete[](void *p, size_t) noexcept { ::operator delete(p); }

static void init_device(Device &dev, Adapter *adapter)
{
   dev.adapter = adapter;
   adapter->vk.caps.cbSlots = D3D_CB_SLOTS;
   adapter->vk.caps.geometryShader = true;
   adapter->vk.caps.drawIndirectFirstInstance = true;
   adapter->vk.caps.maxViewports = 16;
   dev.caps = &adapter->vk.caps;
   dev.vkdev = handle<VkDevice>(1);
   dev.queue = handle<VkQueue>(2);
   dev.fence = handle<VkSemaphore>(3);
#ifndef TGD3D_CPU_SYNC_CONTROL
   dev.ingress = handle<VkSemaphore>(4);
   dev.runtimeFence = 0x20;
   dev.runtimeIngress = 0x21;
#endif
   dev.hContext = handle<HANDLE>(0x3000);
   dev.hRTDevice.handle = handle<HANDLE>(0x4000);
#define X(n) dev.vk.n = Stub<PFN_vk##n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { ++setErrorCalls; lastError = hr; };
   dev.vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out) VKAPI_CALL {
      *out = handle<VkCommandBuffer>(0x100); return VK_SUCCESS;
   };
   dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
      *out = completedValue; return VK_SUCCESS;
   };
   dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *info, uint64_t) VKAPI_CALL {
      ++cpuWaits; completedValue = *info->pValues; return VK_SUCCESS;
   };
   dev.vk.SignalSemaphore = [](VkDevice, const VkSemaphoreSignalInfo *) VKAPI_CALL {
      ++cpuSignals; return VK_SUCCESS;
   };
   dev.vk.CmdPipelineBarrier2 = [](VkCommandBuffer cmd, const VkDependencyInfo *info) VKAPI_CALL {
      CHECK(cmd && (info->memoryBarrierCount || info->imageMemoryBarrierCount)); ++barriers;
   };
   dev.kt.pfnSignalSynchronizationObjectFromGpuCb = [](HANDLE device,
         const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *info) APIENTRY -> HRESULT {
      CHECK(device == handle<HANDLE>(0x4000) && info->hContext == handle<HANDLE>(0x3000));
      CHECK(info->ObjectCount == 1 && info->ObjectHandleArray[0] == 0x21);
      CHECK(info->MonitoredFenceValueArray[0] == submissions + 1);
      ++signals; events.push_back(1); return failAt == 1 ? E_FAIL : S_OK;
   };
   dev.vk.QueueSubmit2 = [](VkQueue, uint32_t count, const VkSubmitInfo2 *info, VkFence) VKAPI_CALL {
      CHECK(count == 1 && info->commandBufferInfoCount == 1 && info->signalSemaphoreInfoCount == 1);
      CHECK(info->pSignalSemaphoreInfos[0].value == submissions + 1);
      CHECK(info->pSignalSemaphoreInfos[0].semaphore == handle<VkSemaphore>(3));
      if (info->pNext) {
         const auto *written = static_cast<const wsi_win32_written_primaries *>(info->pNext);
         CHECK(written->sType == VK_STRUCTURE_TYPE_WSI_WIN32_WRITTEN_PRIMARIES_MESA &&
               written->version == 1 && written->count && written->count <= 16 && !written->pNext);
         writtenBatches.emplace_back(written->allocations, written->allocations + written->count);
      }
#ifdef TGD3D_CPU_SYNC_CONTROL
      CHECK(info->waitSemaphoreInfoCount == (submissions ? 1u : 0u));
#else
      CHECK(info->waitSemaphoreInfoCount == (submissions ? 2u : 1u));
#endif
      if (submissions) {
         CHECK(info->pWaitSemaphoreInfos[0].semaphore == handle<VkSemaphore>(3));
         CHECK(info->pWaitSemaphoreInfos[0].value == submissions);
      }
#ifndef TGD3D_CPU_SYNC_CONTROL
      const auto &wait = info->pWaitSemaphoreInfos[info->waitSemaphoreInfoCount - 1];
      CHECK(wait.semaphore == handle<VkSemaphore>(4) && wait.value == submissions + 1);
      CHECK(wait.stageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
#endif
      ++submissions; events.push_back(2);
      return failAt == 2 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
   };
   dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE,
         const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *info) APIENTRY -> HRESULT {
      CHECK(info->hContext == handle<HANDLE>(0x3000) && info->ObjectCount == 1);
      CHECK(info->ObjectHandleArray[0] == 0x20 && info->MonitoredFenceValueArray[0] == submissions);
      ++gates; events.push_back(3); return failAt == 3 ? E_FAIL : S_OK;
   };
   dev.vk.DestroyImageView = [](VkDevice, VkImageView, const VkAllocationCallbacks *) VKAPI_CALL {
      ++viewsDestroyed; events.push_back(4);
   };
   dev.vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL { events.push_back(5); };
   dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL { events.push_back(6); };
}

static void reset_device(Device &dev, Adapter *adapter)
{
   dev.~Device();
   new (&dev) Device;
   init_device(dev, adapter);
}

/* Released slices and chunks which wait for the completion of their last use. */
static size_t waiting_slices(const Device &dev)
{
   size_t count = 0;
   for (const auto &bucket : dev.retirements)
      for (const Retirement *entry = bucket.first; entry; entry = entry->next) ++count;
   return count;
}

static void reset()
{
   completedValue = 0;
   signals = submissions = gates = cpuWaits = cpuSignals = barriers = viewsDestroyed = 0;
   failAt = layouts = descriptorSets = updates = setErrorCalls = 0;
   lastError = S_OK; events.clear(); cbBindings.clear(); writtenBatches.clear();
}

static void displayable_write_batches()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Resource resources[33]; View views[33];
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                              const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL -> VkResult {
      *out = (VkImageView)info->image; return VK_SUCCESS;
   };
   for (UINT i = 0; i < 33; ++i) {
      auto &res = resources[i]; res.dev = &dev; res.kind = ResKind::Image;
      res.storage.image = handle<VkImage>(0x1000 + i); res.storage.layoutReady = true;
      res.storage.writtenAllocation = 200 + i;
      auto &view = views[i]; view.dev = &dev; view.res = &res; view.type = ViewType::RTV;
      view.width = view.height = 32; view.layers = 1;
      clear_view(&dev, &view, VK_IMAGE_ASPECT_COLOR_BIT, {});
   }
   /* There is room for 32 of them. */
   CHECK(dev.pendingClears.size() == 1 && dev.pendingClears[0].view == &views[32]);
   CHECK(flush(&dev, false) == S_OK && dev.pendingClears.empty() && !dev.writtenCount);
   CHECK(writtenBatches.size() == 3 && submissions == 3 && !cpuSignals && !cpuWaits);
   CHECK(writtenBatches[0].size() == 16 && writtenBatches[1].size() == 16 && writtenBatches[2].size() == 1);
   for (UINT i = 0; i < 33; ++i) {
      CHECK(writtenBatches[i / 16][i % 16] == 200 + i);
      CHECK(resources[i].storage.lastUse == i / 16 + 1);
   }
   /* Read-only use is absent; identity moves preserve the backing's handle;
    * repeated writes are deduplicated without changing the GPU fence. */
   reset(); reset_device(dev, &adapter);
   ImageStorage image; image.image = handle<VkImage>(0x6000); image.layoutReady = true;
   image.writtenAllocation = 500;
   CHECK(cmd_begin(&dev)); image_use(&dev, image, false);
   CHECK(flush(&dev, false) == S_OK && writtenBatches.empty());
   ImageStorage moved = image; image = {};
   CHECK(cmd_begin(&dev, &moved)); image_use(&dev, moved, true); image_use(&dev, moved, true);
   CHECK(flush(&dev, false) == S_OK && writtenBatches.size() == 1 &&
         writtenBatches[0] == std::vector<uint32_t>({500}) && moved.lastUse == 2);
   CHECK(!cpuSignals && !cpuWaits);
   std::puts("PASS: displayable writes split 33 deferred clears into 16/16/1, exclude reads, deduplicate and follow backing identity without CPU completion");
}

static void shared_ownership_contract()
{
   static std::vector<VkImageMemoryBarrier2> transitions;
   for (bool imported : {false, true}) {
      Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
      adapter.vk.caps.queueFamily = 2; transitions.clear();
      dev.vk.CmdPipelineBarrier2 = [](VkCommandBuffer cmd, const VkDependencyInfo *info) VKAPI_CALL {
         CHECK(cmd);
         for (UINT i = 0; i < info->imageMemoryBarrierCount; ++i)
            transitions.push_back(info->pImageMemoryBarriers[i]);
      };
      ImageStorage image;
      image.image = handle<VkImage>(0x123); image.externalShared = true; image.layoutReady = imported;
      image_use(&dev, image, true);
      image_use(&dev, image, false); // same command recording acquires it once
      CHECK(transitions.size() == 1 && dev.sharedImages.size() == 1 && image.acquireSeq == 1);
      const auto &acquire = transitions[0];
      CHECK(acquire.image == image.image && acquire.newLayout == VK_IMAGE_LAYOUT_GENERAL &&
            acquire.oldLayout == (imported ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED));
      CHECK(acquire.srcQueueFamilyIndex == (imported ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED) &&
            acquire.dstQueueFamilyIndex == (imported ? 2u : VK_QUEUE_FAMILY_IGNORED));
      CHECK(acquire.dstAccessMask == (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
      // Move the backing exactly as RotateResourceIdentities does. Release
      // must still name the acquired image, not the logical Resource address.
      ImageStorage moved = image; image = {};
      CHECK(flush(&dev, false) == S_OK && transitions.size() == 2 && dev.sharedImages.empty());
      const auto &release = transitions[1];
      CHECK(release.image == moved.image && release.oldLayout == VK_IMAGE_LAYOUT_GENERAL &&
            release.newLayout == VK_IMAGE_LAYOUT_GENERAL && release.srcQueueFamilyIndex == 2 &&
            release.dstQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL);
      CHECK(release.srcStageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT &&
            (release.srcAccessMask & VK_ACCESS_2_MEMORY_WRITE_BIT) && !release.dstStageMask);
      CHECK((events == std::vector<unsigned>{1, 2, 3}) && dev.submitted == 1 && dev.completed() == 0);
      image_read(&dev, moved); // as for a texture, once more by a second draw
      image_read(&dev, moved);
      CHECK(transitions.size() == 3 && transitions[2].oldLayout == VK_IMAGE_LAYOUT_GENERAL &&
            transitions[2].srcQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL && moved.acquireSeq == 2);
      CHECK(flush(&dev, false) == S_OK && transitions.size() == 4 && dev.submitted == 2 &&
            !dev.completed() && !cpuWaits && !cpuSignals);
      // CPU-only fixture: model completions for command-buffer retirement.
      completedValue = dev.submitted; retire(&dev); cmd_destroy(&dev);
   }
   for (UINT failure : {1u, 2u, 3u}) {
      Adapter adapter; reset(); Device dev; init_device(dev, &adapter); failAt = failure;
      ImageStorage image; image.image = handle<VkImage>(0x124);
      image.externalShared = image.layoutReady = true;
      image_use(&dev, image, true);
      CHECK(FAILED(flush(&dev, false)) && FAILED(dev.lost) && !dev.completed() && !cpuSignals);
      CHECK(dev.submitted == (failure == 3 ? 1u : 0u));
      CHECK(dev.sharedImages.empty() == (failure == 3));
      // No real command buffers or memory exist in this substitute device.
      dev.cmd = VK_NULL_HANDLE; dev.cmdHasWork = false; dev.submittedCommands.clear();
      dev.sharedImages.clear();
   }
   std::puts("PASS: optimal shared images acquire/release external ownership in GENERAL per submission, survive identity moves, and preserve real Fence/error ordering without CPU completion (CPU control)");
}

static void clear_view_contract()
{
   Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   static struct {
      unsigned begins, ends, batches, views;
      VkAttachmentLoadOp load;
      VkClearValue value;
      std::vector<VkClearRect> rects;
   } seen;
   seen = {};
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                              const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
      CHECK(info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY &&
            info->subresourceRange.baseMipLevel == 1 &&
            info->subresourceRange.baseArrayLayer == 2 &&
            info->subresourceRange.layerCount == 3);
      *out = handle<VkImageView>(0x1000 + ++seen.views); return VK_SUCCESS;
   };
   dev.vk.CmdBeginRendering = [](VkCommandBuffer cmd, const VkRenderingInfo *info) VKAPI_CALL {
      CHECK(cmd && info->colorAttachmentCount == 1 && info->layerCount == 3 &&
            !info->renderArea.offset.x && !info->renderArea.offset.y &&
            info->renderArea.extent.width == 65 && info->renderArea.extent.height == 17);
      const auto &a = info->pColorAttachments[0];
      CHECK(a.imageLayout == VK_IMAGE_LAYOUT_GENERAL && a.storeOp == VK_ATTACHMENT_STORE_OP_STORE);
      seen.load = a.loadOp; seen.value = a.clearValue; ++seen.begins;
   };
   dev.vk.CmdClearAttachments = [](VkCommandBuffer, UINT count, const VkClearAttachment *a,
                                   UINT rectCount, const VkClearRect *rects) VKAPI_CALL {
      CHECK(count == 1 && a->aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && !a->colorAttachment);
      CHECK(rectCount && rectCount <= 32);
      seen.value = a->clearValue; ++seen.batches;
      for (UINT i = 0; i < rectCount; ++i) {
         CHECK(!rects[i].baseArrayLayer && rects[i].layerCount == 3);
         seen.rects.push_back(rects[i]);
      }
   };
   dev.vk.CmdEndRendering = [](VkCommandBuffer) VKAPI_CALL { ++seen.ends; };
   dev.vk.CmdBeginQuery = [](VkCommandBuffer, VkQueryPool, UINT, VkQueryControlFlags) VKAPI_CALL { CHECK(false); };
   dev.vk.CmdEndQuery = [](VkCommandBuffer, VkQueryPool, UINT) VKAPI_CALL { CHECK(false); };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT, UINT, UINT, UINT) VKAPI_CALL { CHECK(false); };
   Resource res; res.dev = &dev; res.kind = ResKind::Image;
   res.imageType = VK_IMAGE_TYPE_2D; res.storage.image = handle<VkImage>(0x800);
   res.storage.preinitialized = true; // imported pixels outside rectangles must survive
   View view; view.dev = &dev; view.res = &res; view.type = ViewType::RTV;
   view.width = 65; view.height = 17; view.layers = 3;
   view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
   view.info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
   view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, 2, 3};
   view.format = DXGI_FORMAT_B8G8R8X8_UNORM;
   view.formatFlags = FMT_ALPHA_ONE; view.info.format = VK_FORMAT_B8G8R8A8_UNORM;
   dev.views.push_back(&view);
   const FLOAT color[4] = {.25f, .5f, .75f, 0};
   auto clear = [&](const FLOAT *c, const RECT *rects, UINT count) {
      table.pfnClearView({&dev}, D3D10DDI_HT_RENDERTARGETVIEW, &view, c, rects, count);
   };
   const RECT empty[] = {{2, 3, 2, 8}, {-9, -9, -1, -1}, {65, 17, 90, 20}};
   clear(color, empty, 3); clear(color, empty, 0);
   CHECK(!dev.cmdHasWork && !seen.views && !barriers && !seen.begins);
   const RECT clipped[] = {{-2, 3, 9, 30}, {60, -8, 99, 8}, {2, 2, 2, 9}};
   clear(color, clipped, 3);
   CHECK(seen.begins == 1 && seen.ends == 1 && seen.batches == 1 && seen.rects.size() == 2);
   CHECK(seen.load == VK_ATTACHMENT_LOAD_OP_LOAD && seen.value.color.float32[3] == 1);
   CHECK(seen.rects[0].rect.offset.x == 0 && seen.rects[0].rect.offset.y == 3 &&
         seen.rects[0].rect.extent.width == 9 && seen.rects[0].rect.extent.height == 14);
   CHECK(seen.rects[1].rect.offset.x == 60 && seen.rects[1].rect.offset.y == 0 &&
         seen.rects[1].rect.extent.width == 5 && seen.rects[1].rect.extent.height == 8);
   CHECK(barriers >= 2 && res.storage.layoutReady && res.storage.lastUse == dev.recordingSeq());
   RECT many[65]; for (auto &r : many) r = {1, 2, 3, 4};
   const unsigned priorBatches = seen.batches;
   clear(color, many, 65);
   CHECK(seen.batches == priorBatches + 3 && seen.rects.size() == 67 && seen.views == 1);
   View numeric[7]; unsigned next = 0;
   const auto all = [&](DXGI_FORMAT format, const FLOAT *c) {
      CHECK(next < 7);
      View &v = numeric[next++];
      v.dev = &dev; v.res = &res; v.type = ViewType::RTV;
      v.width = view.width; v.height = view.height; v.layers = view.layers;
      v.info = view.info; v.format = format; v.formatFlags = format_info(format)->flags;
      v.info.format = resource_vk_format(&dev, format, D3D10_DDI_BIND_RENDER_TARGET);
      dev.views.push_back(&v);
      const unsigned batches = seen.batches;
      /* One of everything waits for the pass which comes next. So does one with
       * a rectangle around all of it, whatever else there is. */
      const RECT around[] = {{1, 2, 3, 4}, {-1, 0, 65, 18}, {5, 5, 5, 5}};
      table.pfnClearView({&dev}, D3D10DDI_HT_RENDERTARGETVIEW, &v, c, next & 1 ? nullptr : around, next & 1 ? 123 : 3);
      const unsigned begins = seen.begins;
      CHECK(dev.pendingClears.size() == 1 && dev.pendingClears[0].view == &v && seen.batches == batches);
      flush_pending_clears(&dev, nullptr);
      CHECK(dev.pendingClears.empty() && seen.begins == begins + 1);
      CHECK(seen.load == VK_ATTACHMENT_LOAD_OP_CLEAR && seen.batches == batches);
   };
   /* All but a row of it is not everything. */
   const RECT nearly[] = {{0, 0, 65, 16}, {0, 16, 64, 17}};
   clear(color, nearly, 2);
   CHECK(seen.load == VK_ATTACHMENT_LOAD_OP_LOAD && seen.batches == priorBatches + 4 && seen.rects.size() == 69);
   const FLOAT extremes[4] = {std::numeric_limits<float>::quiet_NaN(),
      std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), 9.75f};
   all(DXGI_FORMAT_R10G10B10A2_UINT, extremes);
   CHECK(seen.value.color.uint32[0] == 0 && seen.value.color.uint32[1] == 1023 &&
         seen.value.color.uint32[2] == 0 && seen.value.color.uint32[3] == 3);
   all(DXGI_FORMAT_R8G8B8A8_SINT, extremes);
   CHECK(seen.value.color.int32[0] == 0 && seen.value.color.int32[1] == 127 &&
         seen.value.color.int32[2] == -128 && seen.value.color.int32[3] == 9);
   all(DXGI_FORMAT_R32G32B32A32_UINT, extremes);
   CHECK(seen.value.color.uint32[1] == UINT32_MAX);
   all(DXGI_FORMAT_R32G32B32A32_SINT, extremes);
   CHECK(seen.value.color.int32[1] == INT32_MAX && seen.value.color.int32[2] == INT32_MIN);
   all(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, color);
   CHECK(seen.value.color.float32[0] == .25f && seen.value.color.float32[2] == .75f);
   all(DXGI_FORMAT_R8G8B8A8_SNORM, extremes);
   CHECK(seen.value.color.float32[0] == 0 && seen.value.color.float32[1] == 1 &&
         seen.value.color.float32[2] == -1);
   const FLOAT alpha[4] = {.9f, .8f, .7f, .125f};
   all(DXGI_FORMAT_A8_UNORM, alpha);
   CHECK(numeric[6].info.format == VK_FORMAT_R8_UNORM && seen.value.color.float32[0] == .125f);
   CHECK(seen.begins == seen.ends && !dev.rendering && !setErrorCalls &&
         !cpuWaits && !cpuSignals && !submissions && !gates);
   // No recorded use or cached view may retire before real queue completion.
   storage_destroy(&dev, res.storage, false); retire(&dev); CHECK(!viewsDestroyed);
   completedValue = dev.recordingSeq(); retire(&dev); CHECK(viewsDestroyed == seen.views);
   cmd_destroy(&dev); dev.views.clear();

   reset(); reset_device(dev, &adapter); res.dev = &dev;
   res.storage.image = handle<VkImage>(0x800); view.dev = &dev;
   const RECT invalid[] = {{0, 0, 5, 5}, {9, 0, 3, 4}};
   clear(color, invalid, 2);
   CHECK(!dev.cmdHasWork && !res.storage.lastUse && setErrorCalls == 1 &&
         lastError == D3DDDIERR_DEVICEREMOVED);
   std::puts("PASS: ClearView clips rectangles/all array slices, preserves outside pixels in command encoding, batches boundedly, converts integer/alpha formats, and retains in-flight backing (CPU only)");
}

static void clear_view_dimensions_contract()
{
   static bool depth;
   static UINT height, begins, rectangles;
   static VkImageViewType viewType;
   for (UINT variant = 0; variant < 3; ++variant) {
      Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
      depth = variant != 0; height = variant == 2 ? 3 : 1; begins = rectangles = 0;
      viewType = height == 1 ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      D3DWDDM2_0DDI_DEVICEFUNCS table = {}; device_fill_table20(&table);
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                                 const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         CHECK(info->viewType == viewType && info->subresourceRange.layerCount == 2);
         *out = handle<VkImageView>(0x410); return VK_SUCCESS;
      };
      dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
         CHECK(info->layerCount == 2 && info->renderArea.extent.width == 13 && info->renderArea.extent.height == height);
         const auto *a = depth ? info->pDepthAttachment : info->pColorAttachments;
         CHECK(a && !info->pStencilAttachment && info->colorAttachmentCount == (depth ? 0u : 1u));
         CHECK(a->loadOp == (begins ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD));
         CHECK(a->storeOp == VK_ATTACHMENT_STORE_OP_STORE);
         if (depth && begins) CHECK(a->clearValue.depthStencil.depth == 0.0f);
         ++begins;
      };
      dev.vk.CmdClearAttachments = [](VkCommandBuffer, UINT count, const VkClearAttachment *a,
                                     UINT n, const VkClearRect *r) VKAPI_CALL {
         CHECK(count == 1 && n == 1 && a->aspectMask == (depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT));
         CHECK(r->rect.offset.x == 1 && r->rect.offset.y == 0 && r->rect.extent.width == 7 &&
               r->rect.extent.height == height && r->layerCount == 2);
         if (depth) CHECK(a->clearValue.depthStencil.depth == 1.0f);
         ++rectangles;
      };
      Resource res; res.dev = &dev; res.kind = ResKind::Image;
      res.imageType = height == 1 ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
      res.aspects = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
      res.storage.image = handle<VkImage>(0x420); res.storage.aspects = res.aspects;
      View view; view.dev = &dev; view.res = &res; view.type = depth ? ViewType::DSV : ViewType::RTV;
      view.width = 13; view.height = height; view.layers = 2;
      view.format = depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM; view.formatFlags = depth ? FMT_DEPTH : 0;
      view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; view.info.viewType = viewType;
      view.info.format = depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
      view.info.subresourceRange = {res.aspects, 0, 1, 0, 2}; dev.views.push_back(&view);
      FLOAT color[4] = {std::numeric_limits<float>::infinity(), .25f, .5f, .75f};
      RECT rect = {1,0,8,4};
      const auto type = depth ? D3D10DDI_HT_DEPTHSTENCILVIEW : D3D10DDI_HT_RENDERTARGETVIEW;
      table.pfnClearView({&dev}, type, &view, color, &rect, 1);
      color[0] = std::numeric_limits<float>::quiet_NaN();
      table.pfnClearView({&dev}, type, &view, color, nullptr, 0);
      CHECK(begins == 1 && rectangles == 1 && dev.pendingClears.size() == 1);
      CHECK(flush(&dev, false) == S_OK);
      CHECK(begins == 2 && rectangles == 1 && !setErrorCalls && !cpuWaits && !cpuSignals);
      storage_destroy(&dev, res.storage, false); CHECK(!viewsDestroyed);
      completedValue = dev.submitted; retire(&dev); CHECK(viewsDestroyed == 1);
      cmd_destroy(&dev); dev.views.clear();
   }
   std::puts("PASS: ClearView handles 1D color/array and depth-only 1D/2D views, clipped rectangles, depth NaN/INF conversion and GPU-gated retirement (CPU control)");
}

static void legacy_depth_rect_clear_contract()
{
   Adapter adapter;reset();Device dev;init_device(dev,&adapter);
   static struct { UINT flags,begins,ends,batches,rectangles;bool full; } expected;
   expected={};
   dev.vk.CreateImageView=[](VkDevice,const VkImageViewCreateInfo *info,const VkAllocationCallbacks *,VkImageView *out) VKAPI_CALL {
      CHECK(info->subresourceRange.aspectMask==(VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT));
      *out=handle<VkImageView>(0x944);return VK_SUCCESS;
   };
   dev.vk.CmdBeginRendering=[](VkCommandBuffer,const VkRenderingInfo *info) VKAPI_CALL {
      CHECK(!info->colorAttachmentCount && info->pDepthAttachment && info->pStencilAttachment && info->layerCount==1);
      const auto &d=*info->pDepthAttachment,&s=*info->pStencilAttachment;
      CHECK(d.imageView==s.imageView && d.imageLayout==VK_IMAGE_LAYOUT_GENERAL && s.imageLayout==d.imageLayout);
      CHECK(d.storeOp==VK_ATTACHMENT_STORE_OP_STORE && s.storeOp==VK_ATTACHMENT_STORE_OP_STORE);
      CHECK(d.loadOp==((expected.full && (expected.flags&D3D10_DDI_CLEAR_DEPTH))?VK_ATTACHMENT_LOAD_OP_CLEAR:VK_ATTACHMENT_LOAD_OP_LOAD));
      CHECK(s.loadOp==((expected.full && (expected.flags&D3D10_DDI_CLEAR_STENCIL))?VK_ATTACHMENT_LOAD_OP_CLEAR:VK_ATTACHMENT_LOAD_OP_LOAD));
      CHECK(!expected.full || (d.clearValue.depthStencil.depth==.25f && s.clearValue.depthStencil.stencil==0xa5));
      ++expected.begins;
   };
   dev.vk.CmdClearAttachments=[](VkCommandBuffer,UINT count,const VkClearAttachment *a,UINT n,const VkClearRect *rects) VKAPI_CALL {
      CHECK(!expected.full && count==1 && n && n<=32);
      const UINT aspects=((expected.flags&D3D10_DDI_CLEAR_DEPTH)?VK_IMAGE_ASPECT_DEPTH_BIT:0)|
         ((expected.flags&D3D10_DDI_CLEAR_STENCIL)?VK_IMAGE_ASPECT_STENCIL_BIT:0);
      CHECK(a->aspectMask==aspects && a->clearValue.depthStencil.depth==.25f && a->clearValue.depthStencil.stencil==0xa5);
      for(UINT i=0;i<n;++i) CHECK(rects[i].rect.offset.x==0 && rects[i].rect.offset.y==2 &&
         rects[i].rect.extent.width==7 && rects[i].rect.extent.height==6 && rects[i].layerCount==1);
      ++expected.batches;expected.rectangles+=n;
   };
   dev.vk.CmdEndRendering=[](VkCommandBuffer) VKAPI_CALL {++expected.ends;};
   Resource resource;resource.dev=&dev;resource.kind=ResKind::Image;resource.imageType=VK_IMAGE_TYPE_2D;
   resource.aspects=VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
   resource.storage.image=handle<VkImage>(0x945);resource.storage.aspects=resource.aspects;resource.storage.preinitialized=true;
   View view;view.dev=&dev;view.res=&resource;view.type=ViewType::DSV;view.format=DXGI_FORMAT_D24_UNORM_S8_UINT;
   view.formatFlags=FMT_DEPTH|FMT_STENCIL;view.width=16;view.height=8;view.layers=1;
   view.info={VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};view.info.viewType=VK_IMAGE_VIEW_TYPE_2D;
   view.info.format=VK_FORMAT_D24_UNORM_S8_UINT;view.info.subresourceRange={resource.aspects,0,1,0,1};dev.views.push_back(&view);
   RECT rects[65];for(auto &r:rects) r={-3,2,7,19};
   for(UINT flags:{UINT(D3D10_DDI_CLEAR_DEPTH),UINT(D3D10_DDI_CLEAR_STENCIL),UINT(D3D10_DDI_CLEAR_DEPTH|D3D10_DDI_CLEAR_STENCIL)}) {
      expected.flags=flags;expected.full=false;const UINT batches=expected.batches,rectangles=expected.rectangles;
      clear_depth_stencil_rects(&dev,&view,flags,.25f,0xa5,rects,65);
      CHECK(expected.batches==batches+3 && expected.rectangles==rectangles+65);
      const UINT begins=expected.begins;
      expected.full=true;clear_depth_stencil_rects(&dev,&view,flags,.25f,0xa5,nullptr,0);
      CHECK(expected.begins==begins && dev.pendingClears.size()==1);flush_pending_clears(&dev,nullptr);
      CHECK(expected.begins==begins+1 && dev.pendingClears.empty());
   }
   const UINT begins=expected.begins;view.dsvFlags=D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH|D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL;
   clear_depth_stencil_rects(&dev,&view,D3D10_DDI_CLEAR_DEPTH|D3D10_DDI_CLEAR_STENCIL,.25f,0xa5,nullptr,0);
   CHECK(expected.begins==begins && begins==expected.ends && !setErrorCalls && !cpuWaits && !cpuSignals);
   CHECK(resource.storage.lastUse==dev.recordingSeq());storage_destroy(&dev,resource.storage,false);retire(&dev);CHECK(!viewsDestroyed);
   completedValue=dev.recordingSeq();retire(&dev);CHECK(viewsDestroyed==1);cmd_destroy(&dev);dev.views.clear();
   std::puts("PASS: legacy depth/stencil rectangle/full clears preserve the unselected plane, bound batches and real retirement (CPU transport)");
}

static void submission_record_contract()
{
#ifndef TGD3D_CPU_SYNC_CONTROL
   for (unsigned fail = 0; fail < 2; ++fail) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      CHECK(cmd_begin(&dev));
      dev.framePools.push_back(handle<VkDescriptorPool>(200));
      dev.vk.EndCommandBuffer = [](VkCommandBuffer) VKAPI_CALL {
         return VK_SUCCESS;
      };
      dev.kt.pfnSignalSynchronizationObjectFromGpuCb = [](HANDLE,
            const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT {
         ++signals; return S_OK;
      };
      dev.vk.QueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) VKAPI_CALL {
         ++submissions; countNewAfterSubmit = true; return VK_SUCCESS;
      };
      dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE,
            const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT {
         countNewAfterSubmit = false; ++gates; return S_OK;
      };
      if (fail) dev.vk.EndCommandBuffer = [](VkCommandBuffer) VKAPI_CALL {
         failNextNew = true; return VK_SUCCESS;
      };
      newAfterSubmit = 0;
      HRESULT hr = E_FAIL; bool escaped = false;
      try { hr = flush(&dev, false); }
      catch (const std::bad_alloc &) { escaped = true; }
      failNextNew = countNewAfterSubmit = false;
      CHECK(!escaped && !newAfterSubmit);
      if (fail) {
         CHECK(FAILED(hr) && FAILED(dev.lost) && !signals && !submissions && !gates);
         CHECK(!dev.submitted && dev.submittedCommands.empty());
         CHECK(dev.cmd && dev.framePools.size() == 1);
      } else {
         CHECK(hr == S_OK && signals == 1 && submissions == 1 && gates == 1);
         CHECK(dev.submitted == 1 && dev.submittedCommands.size() == 1);
         CHECK(!dev.cmd && dev.framePools.empty());
         CHECK(dev.submittedCommands.front().pools.size() == 1);
         CHECK(dev.submittedCommands.front().pools[0] == handle<VkDescriptorPool>(200));
      }
      cmd_destroy(&dev);
   }
   std::puts("PASS: submission ownership allocates before callbacks; publication after GPU acceptance cannot allocate (CPU control)");
#endif
}

static void recycle_failure_contract()
{
   static unsigned mode, commands, pools, destroyed, freed;
   for (mode = 0; mode < 6; ++mode) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      dev.cmdPool = handle<VkCommandPool>(8);
      const auto cmd = handle<VkCommandBuffer>(9);
      dev.submitted = 7;
      dev.submittedCommands.push_back({cmd, 7, {handle<VkDescriptorPool>(10),
                                                handle<VkDescriptorPool>(11)}});
      commands = pools = destroyed = freed = 0;
      dev.vk.ResetCommandBuffer = [](VkCommandBuffer, VkCommandBufferResetFlags) VKAPI_CALL {
         ++commands;
         return mode == 1 ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
      };
      dev.vk.ResetDescriptorPool = [](VkDevice, VkDescriptorPool, VkDescriptorPoolResetFlags) VKAPI_CALL {
         ++pools;
         if (mode == 4 && pools == 2) failNextNew = true;
         if (mode == 5 && pools == 2) return VK_ERROR_DEVICE_LOST;
         return mode == pools + 1 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
      };
      dev.vk.FreeCommandBuffers = [](VkDevice, VkCommandPool, uint32_t count, const VkCommandBuffer *buffers) VKAPI_CALL {
         CHECK(count == 1 && buffers[0] == handle<VkCommandBuffer>(9)); ++freed;
      };
      dev.vk.DestroyDescriptorPool = [](VkDevice, VkDescriptorPool, const VkAllocationCallbacks *) VKAPI_CALL {
         ++destroyed;
      };
      completedValue = 6; retire(&dev);
      CHECK(!commands && !pools && !dev.submittedCommands.empty());
      completedValue = 7; retire(&dev);
      CHECK(!failNextNew);
      if (mode > 0 && mode < 4) {
         CHECK(SUCCEEDED(dev.lost) && dev.submittedCommands.empty());
         CHECK(dev.freeCommands.empty() && dev.freePools.empty() && freed == 1 && destroyed == 2);
         CHECK(commands == 1 && pools == mode - 1);
      } else if (mode == 5) {
         CHECK(FAILED(dev.lost) && dev.freeCommands.empty() && dev.freePools.empty());
         CHECK(dev.submittedCommands.size() == 1 && dev.submittedCommands.front().pools.size() == 2);
         CHECK(!freed && !destroyed && commands == 1 && pools == 2);
      } else {
         CHECK(SUCCEEDED(dev.lost) && dev.submittedCommands.empty());
         CHECK(dev.freeCommands.size() == 1 && dev.freeCommands[0] == cmd);
         CHECK(dev.freePools.size() == (mode == 4 ? 0u : 2u));
      }
      const unsigned previous = pools;
      retire(&dev, true);
      CHECK(commands == 1 && pools == previous);
      cmd_destroy(&dev);
      CHECK(destroyed == 2);
   }
   std::puts("PASS: fence-gated resets, atomic publication to reuse caches and exactly-once pool disposal");
}

static void residency_use_contract()
{
   // Storage of the driver itself is always resident; its uses are only counted.
   Device dev; Chunk chunk;
   dev.submitted = 8; dev.residencyChanged = true;
   Resource image, buffer, staging, empty;
   image.kind = ResKind::Image; image.storage.layoutReady = true;
   staging.kind = ResKind::Staging; buffer.slice = staging.slice = {&chunk, 0, 64};
   image_use(&dev, image.storage, false);
   buffer_use(&dev, &buffer, true); buffer_use(&dev, &staging); buffer_use(&dev, &empty);
   CHECK(image.storage.lastUse == 9 && buffer.sliceLastUse == 9 && buffer.sliceLastWrite == 9);
   CHECK(staging.sliceLastUse == 9 && !staging.sliceLastWrite && empty.sliceLastUse == 9 && !dev.usedAbsent);
   ResidencyRestore restore = {1, 1};
   CHECK(prepare_resource_residency(&dev, &restore) == S_OK && !restore.allocations && !restore.ticks);
   CHECK(prepare_resource_residency(&dev) == S_OK);
   std::puts("PASS: uses of the driver's own storage extend its lifetime and need no residency");
}

static void ambiguous_submit_idle_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   dev.nvk = true; dev.submitted = 7; dev.uncertainSubmit = true;
   dev.vk.DeviceWaitIdle = [](VkDevice) VKAPI_CALL {return VK_SUCCESS;};
   CHECK(!cleanup_idle(&dev)); /* missing native completion evidence */
   uint64_t observed = 7; dev.runtimeFenceValue = &observed;
   CHECK(!cleanup_idle(&dev));
   observed = UINT64_MAX;
   CHECK(!cleanup_idle(&dev));
   observed = 8;
   CHECK(cleanup_idle(&dev));
   std::puts("PASS: a potentially partial native submit requires real non-removal progress beyond the previously committed value");
}

static void final_quiesce_contract()
{
   static unsigned idleCalls, destroys;
   reset(); Adapter adapter;
   Device *dev = new Device();
   init_device(*dev, &adapter);
   dev->nvk = true; dev->submitted = 3; dev->cmdPool = handle<VkCommandPool>(8);
   dev->lost = DXGI_ERROR_DEVICE_REMOVED;
   dev->submittedCommands.push_back({handle<VkCommandBuffer>(9), 3, {handle<VkDescriptorPool>(10)}});
   defer(dev, DeferredType::ImageView, 11, 3);
   idleCalls = destroys = 0;
   dev->vk.DeviceWaitIdle = [](VkDevice) VKAPI_CALL {++idleCalls; return VK_ERROR_OUT_OF_DEVICE_MEMORY;};
   dev->vk.DestroyDescriptorPool = [](VkDevice, VkDescriptorPool, const VkAllocationCallbacks *) VKAPI_CALL {++destroys;};
   dev->vk.DestroyCommandPool = [](VkDevice, VkCommandPool, const VkAllocationCallbacks *) VKAPI_CALL {++destroys;};
   dev->vk.DestroyDevice = [](VkDevice, const VkAllocationCallbacks *) VKAPI_CALL {++destroys;};
   D3D10DDI_DEVICEFUNCS table = {}; device_fill_table(&table);
   DeviceSlot slot{dev};
   table.pfnDestroyDevice({&slot});
   CHECK(!slot.state && adapter.undrainedDevices == dev && idleCalls == 1 && !destroys);
   CHECK(dev->submittedCommands.size() == 1 && !dev->deferred.empty() && !viewsDestroyed);
   Device replacement; slot.state = &replacement;
   CHECK(adapter.undrainedDevices->vkdev == handle<VkDevice>(1) && D({&slot}) == &replacement);
   /* Only the test owns this substitute. No GPU was launched; no production
    * retry is permitted after the device DDI ends. */
   adapter.undrainedDevices = nullptr;
   delete dev;
   std::puts("PASS: inconclusive final idle keeps independent device/adapter ownership; no forced retirement or stale runtime-private slot");
}

static void submission_contract()
{
   Adapter adapter;
   reset(); Device dev; init_device(dev, &adapter);
#ifdef TGD3D_CPU_SYNC_CONTROL
   dev.nvk = true;
   dev.vk.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo *info,
                               const VkAllocationCallbacks *, VkSemaphore *out) {
      const auto *type = static_cast<const VkSemaphoreTypeCreateInfo *>(info->pNext);
      CHECK(type && type->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE);
      *out = handle<VkSemaphore>(3); return VK_SUCCESS;
   };
   /* No runtime create/import callbacks are supplied. The diagnostic path
    * must not need them even for the native adapter. */
   CHECK(SUCCEEDED(sync_create(&dev)));
   CHECK(dev.fence && !dev.ingress && !dev.runtimeFence && !dev.runtimeIngress);
   for (unsigned i = 0; i < 4; i++) {
      CHECK(cmd_begin(&dev)); CHECK(SUCCEEDED(flush(&dev, false)));
   }
   CHECK(dev.submitted == 4 && !dev.gated && !cpuWaits && !signals && !gates);
   CHECK(events == std::vector<unsigned>({2,2,2,2}));
   CHECK(SUCCEEDED(flush(&dev, true)) && cpuWaits == 1 && completedValue == 4);
   CHECK(dev.submittedCommands.empty() && !cpuSignals && !signals && !gates);
   reset(); reset_device(dev, &adapter); failAt = 2;
   D3D10DDI_DEVICEFUNCS devTable = {}; device_fill_table(&devTable);
   CHECK(cmd_begin(&dev)); devTable.pfnFlush({&dev});
   CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED);
   CHECK(FAILED(dev.lost) && !cpuWaits && !cpuSignals && !signals && !gates);
   std::puts("PASS: CPU sync control has no cross-context fence; ordinary Flush completes, polling does not block");
#else
   for (unsigned i = 0; i < 4; i++) {
      CHECK(cmd_begin(&dev));
      CHECK(SUCCEEDED(flush(&dev, false)));
   }
   CHECK(dev.submitted == 4 && dev.gated == 4 && !cpuWaits && !cpuSignals);
   CHECK(events == std::vector<unsigned>({1,2,3,1,2,3,1,2,3,1,2,3}));
   CHECK(barriers >= 8);
   completedValue = 4; retire(&dev);
   CHECK(dev.submittedCommands.empty());
   D3D10DDI_DEVICEFUNCS devTable = {}; device_fill_table(&devTable);
   for (unsigned failure = 1; failure <= 3; failure++) {
      reset(); reset_device(dev, &adapter); failAt = failure;
      CHECK(cmd_begin(&dev)); devTable.pfnFlush({&dev});
      CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(FAILED(dev.lost) && !cpuSignals);
      CHECK(submissions == (failure >= 2) && gates == (failure == 3));
      CHECK(dev.submitted == (failure == 3));
      const unsigned previous = signals;
      devTable.pfnFlush({&dev});
      CHECK(signals == previous && setErrorCalls == 2 && lastError == D3DDDIERR_DEVICEREMOVED);
   }
   std::puts("PASS: every submit is bidirectional; failures never fabricate completion");
#endif
}

/* A device cannot be made if one of these fails, and the runtime is told why: a GPU which has gone away is no lack of memory. */
static void device_creation_contract()
{
   struct Case { VkResult vulkan; HRESULT ddi; };
   static VkResult failure;
   static unsigned calls, failing;
   Adapter adapter;
   for (const Case &c : {Case{VK_ERROR_DEVICE_LOST, D3DDDIERR_DEVICEREMOVED}, {VK_ERROR_OUT_OF_HOST_MEMORY, E_OUTOFMEMORY},
                         {VK_ERROR_OUT_OF_DEVICE_MEMORY, E_OUTOFMEMORY}, {VK_ERROR_UNKNOWN, E_FAIL}}) {
      failure = c.vulkan;
      reset(); Device dev; init_device(dev, &adapter);
#ifdef TGD3D_CPU_SYNC_CONTROL
      constexpr unsigned semaphores = 1;
#else
      constexpr unsigned semaphores = 2; // The second one lets the queue begin. Only NVK has it.
      dev.kt.pfnCreateSynchronizationObject2Cb = [](HANDLE, D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *) APIENTRY -> HRESULT {
         CHECK(false && "a fence although there is no semaphore for it"); return E_FAIL;
      };
      dev.kt.pfnDestroySynchronizationObjectCb = [](HANDLE, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *) APIENTRY -> HRESULT { return S_OK; };
      dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT { return S_OK; };
#endif
      dev.nvk = true;
      dev.vk.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo *, const VkAllocationCallbacks *, VkSemaphore *out) VKAPI_CALL {
         *out = handle<VkSemaphore>(0x40 + calls);
         return calls++ == failing ? failure : VK_SUCCESS;
      };
      for (failing = 0; failing < semaphores; failing++) {
         calls = 0;
         CHECK(sync_create(&dev) == c.ddi && calls == failing + 1);
      }
      dev.vk.CreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo *, const VkAllocationCallbacks *, VkCommandPool *) VKAPI_CALL { return failure; };
      CHECK(cmd_create(&dev) == c.ddi);
      dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *, const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
         *out = handle<VkDescriptorSetLayout>(0x50); return calls++ == failing ? failure : VK_SUCCESS;
      };
      dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *, const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
         *out = handle<VkPipelineLayout>(0x51); return calls++ == failing ? failure : VK_SUCCESS;
      };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
         *out = handle<VkSampler>(0x52); return calls++ == failing ? failure : VK_SUCCESS;
      };
      for (failing = 0;; failing++) { // The layouts of some sets, that of all of them, and the sampler for an empty slot.
         calls = 0;
         const HRESULT hr = device_layouts_create(&dev);
         if (calls == failing) { CHECK(hr == S_OK && calls > 3); break; }
         CHECK(hr == c.ddi && calls == failing + 1);
      }
      CHECK(!setErrorCalls && SUCCEEDED(dev.lost)); // CreateDevice returns it.
   }
   std::puts("PASS: every step of creating a device tells a lost GPU from a lack of memory");
}

static void nonblocking_map()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
   Chunk chunk; uint8_t bytes[64] = {}; chunk.cpu = bytes;
   Resource res; res.dev = &dev; res.size = sizeof(bytes); res.slice = {&chunk, 0, sizeof(bytes)};
   CHECK(cmd_begin(&dev)); res.sliceLastWrite = res.sliceLastUse = 1;
   D3D10DDI_MAPPED_SUBRESOURCE out = {};
   table.pfnStagingResourceMap({&dev}, {&res}, 0, D3D10_DDI_MAP_READ,
                              D3D10_DDI_MAP_FLAG_DONOTWAIT, &out);
   CHECK(!out.pData && lastError == DXGI_DDI_ERR_WASSTILLDRAWING);
   CHECK(!cpuWaits && dev.submitted == 1 && SUCCEEDED(dev.lost));
   completedValue = 1; lastError = S_OK;
   table.pfnStagingResourceMap({&dev}, {&res}, 0, D3D10_DDI_MAP_READ,
                              D3D10_DDI_MAP_FLAG_DONOTWAIT, &out);
   CHECK(out.pData == bytes && out.RowPitch == sizeof(bytes) && lastError == S_OK);
   std::puts("PASS: DONOTWAIT submits progress without a CPU wait");
}

static void amortized_processing_contract()
{
   /* 1. Negotiated UM callback table read with guard pages: DDI10 must not read
    * beyond D3D10DDI_CORELAYER_DEVICECALLBACKS, while DDI11.1 and WDDM2.0 must
    * capture pfnPerformAmortizedProcessingCb. */
   SYSTEM_INFO sys{};
   GetSystemInfo(&sys);
   auto *page = static_cast<unsigned char *>(VirtualAlloc(nullptr, sys.dwPageSize * 2,
      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
   CHECK(page);
   DWORD oldProtect = 0;
   CHECK(VirtualProtect(page + sys.dwPageSize, sys.dwPageSize, PAGE_NOACCESS, &oldProtect));

   static unsigned amortizedCalls;
   static DWORD entryThreadId;
   static Device *activeAmortizedDev;
   static D3D11_1DDI_DEVICEFUNCS *activeTable11;
   static D3D10DDI_HDEVICE activeHandle;
   static D3D10DDI_HSAMPLER reentrantSampler;
   static bool doReentrantDestroy, doNestedFlush, checkUnlockedFromOtherThread;
   static bool otherThreadSawUnlocked, sameThreadMatched;

   auto make_adapter = [](Adapter &adapter) {
      adapter.vk.caps.cbSlots = D3D_CB_SLOTS;
      adapter.vk.caps.maxViewports = 16;
      adapter.vk.vk.GetPhysicalDeviceFeatures2 = [](VkPhysicalDevice, VkPhysicalDeviceFeatures2 *) VKAPI_CALL {};
      adapter.vk.vk.CreateDevice = [](VkPhysicalDevice, const VkDeviceCreateInfo *,
                                      const VkAllocationCallbacks *, VkDevice *out) VKAPI_CALL {
         *out = handle<VkDevice>(0x100);
         return VK_SUCCESS;
      };
      static VkDeviceApi api;
#define X(n) api.n = Stub<PFN_vk##n>::call;
      TGD3D_VK_DEVICE_FUNCS(X)
      TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
      api.GetDeviceQueue = [](VkDevice, UINT, UINT, VkQueue *out) VKAPI_CALL { *out = handle<VkQueue>(0x200); };
      api.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo *, const VkAllocationCallbacks *, VkSemaphore *out) VKAPI_CALL {
         *out = handle<VkSemaphore>(3); return VK_SUCCESS;
      };
      api.CreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo *, const VkAllocationCallbacks *, VkCommandPool *out) VKAPI_CALL {
         *out = handle<VkCommandPool>(4); return VK_SUCCESS;
      };
      api.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *, const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
         *out = handle<VkDescriptorSetLayout>(5); return VK_SUCCESS;
      };
      api.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *, const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
         *out = handle<VkPipelineLayout>(6); return VK_SUCCESS;
      };
      api.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
         *out = handle<VkSampler>(7); return VK_SUCCESS;
      };
      api.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
         *out = completedValue; return VK_SUCCESS;
      };
      adapter.vk.vk.GetDeviceProcAddr = [](VkDevice, const char *name) VKAPI_CALL -> PFN_vkVoidFunction {
#define X(n) if (!std::strcmp(name, "vk" #n)) return reinterpret_cast<PFN_vkVoidFunction>(api.n);
         TGD3D_VK_DEVICE_FUNCS(X)
         TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
         return nullptr;
      };
   };

   auto make_runtime_callbacks = [](D3DDDI_DEVICECALLBACKS &kt) {
      /* CreateDevice always establishes the runtime context and paging queue,
       * including this CPU Vulkan substitute. Supply the same required
       * callback contract as the existing device-construction controls. */
      static UINT64 pagingValue;
      pagingValue = 0;
      kt.pfnCreateContextVirtualCb = [](HANDLE h, D3DDDICB_CREATECONTEXTVIRTUAL *ctx) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && ctx->EngineAffinity == 1);
         ctx->hContext = handle<HANDLE>(0x3000); return S_OK;
      };
      kt.pfnDestroyContextCb = [](HANDLE h, const D3DDDICB_DESTROYCONTEXT *ctx) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && ctx->hContext == handle<HANDLE>(0x3000));
         return S_OK;
      };
      kt.pfnCreatePagingQueueCb = [](HANDLE h, D3DDDICB_CREATEPAGINGQUEUE *queue) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && queue->Priority == D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL);
         queue->hPagingQueue = 0x600; queue->hSyncObject = 0x601;
         queue->FenceValueCPUVirtualAddress = &pagingValue; return S_OK;
      };
      kt.pfnDestroyPagingQueueCb = [](HANDLE h, const D3DDDI_DESTROYPAGINGQUEUE *queue) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && queue->hPagingQueue == 0x600);
         return S_OK;
      };
      kt.pfnAllocateCb = [](HANDLE, D3DDDICB_ALLOCATE *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnDeallocateCb = [](HANDLE, const D3DDDICB_DEALLOCATE *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnMakeResidentCb = [](HANDLE, D3DDDI_MAKERESIDENT *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnEvictCb = [](HANDLE, D3DDDICB_EVICT *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnMapGpuVirtualAddressCb = [](HANDLE, D3DDDI_MAPGPUVIRTUALADDRESS *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnFreeGpuVirtualAddressCb = [](HANDLE, const D3DDDICB_FREEGPUVIRTUALADDRESS *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnLock2Cb = [](HANDLE, D3DDDICB_LOCK2 *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
      kt.pfnUnlock2Cb = [](HANDLE, const D3DDDICB_UNLOCK2 *) APIENTRY -> HRESULT { CHECK(false); return E_FAIL; };
   };

   const auto amortizedCb = [](D3D10DDI_HRTCORELAYER h) APIENTRY {
      CHECK(h.handle == handle<HANDLE>(0x7777));
      ++amortizedCalls;
      sameThreadMatched = GetCurrentThreadId() == entryThreadId;
      if (checkUnlockedFromOtherThread && activeAmortizedDev) {
         /* A thread can also be inside without the section. */
         CHECK(!activeAmortizedDev->ddiMutex.held());
         std::thread probe([&] {
            if (TryEnterCriticalSection(&activeAmortizedDev->ddiMutex.section)) {
               otherThreadSawUnlocked = true;
               LeaveCriticalSection(&activeAmortizedDev->ddiMutex.section);
            }
         });
         probe.join();
      }
      if (doReentrantDestroy && activeTable11 && activeHandle.pDrvPrivate) {
         if (reentrantSampler.pDrvPrivate) {
            activeTable11->pfnDestroySampler(activeHandle, reentrantSampler);
            reentrantSampler.pDrvPrivate = nullptr;
         }
      }
      if (doNestedFlush && activeTable11 && activeHandle.pDrvPrivate)
         CHECK(activeTable11->pfnFlush(activeHandle, 0));
   };

   for (UINT iface : {D3D10_0_7_DDI_INTERFACE_VERSION, D3D11_1_DDI_INTERFACE_VERSION,
                      D3DWDDM2_0_DDI_INTERFACE_VERSION}) {
      Adapter adapter;
      make_adapter(adapter);
      D3DDDI_DEVICECALLBACKS kt{};
      make_runtime_callbacks(kt);
      DeviceSlot slot{};
      D3D10DDIARG_CREATEDEVICE args{};
      args.hDrvDevice.pDrvPrivate = &slot;
      args.hRTDevice.handle = handle<HANDLE>(0x4000);
      args.hRTCoreLayer.handle = handle<HANDLE>(0x7777);
      args.pKTCallbacks = &kt;
      DXGI_DDI_BASE_CALLBACKS dxgiCb{};
      DXGI1_4_DDI_BASE_FUNCTIONS dxgi14{};
      DXGI1_2_DDI_BASE_FUNCTIONS dxgi12{};
      DXGI1_1_DDI_BASE_FUNCTIONS dxgi11{};
      D3D10DDI_DEVICEFUNCS t10{};
      D3D11_1DDI_DEVICEFUNCS t11{};
      D3DWDDM2_0DDI_DEVICEFUNCS t20{};
      PFND3D10DDI_RETRIEVESUBOBJECT retrieve = nullptr;
      args.Interface = iface;
      args.Version = iface == D3DWDDM2_0_DDI_INTERFACE_VERSION ?
         (UINT(D3DWDDM2_0_DDI_BUILD_VERSION) << 16) : 0;
      args.DXGIBaseDDI.pDXGIBaseCallbacks = &dxgiCb;
      if (iface == D3D10_0_7_DDI_INTERFACE_VERSION) {
         auto *um10 = reinterpret_cast<D3D10DDI_CORELAYER_DEVICECALLBACKS *>(
            page + sys.dwPageSize - sizeof(D3D10DDI_CORELAYER_DEVICECALLBACKS));
         std::memset(um10, 0, sizeof(*um10));
         um10->pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY {};
         args.pUMCallbacks = um10;
         args.pDeviceFuncs = &t10;
         args.DXGIBaseDDI.pDXGIDDIBaseFunctions2 = &dxgi11;
         CHECK(CreateDevice({&adapter}, &args) == S_OK);
         CHECK(slot.state && !slot.state->performAmortizedProcessing);
         t10.pfnFlush({&slot});
         t10.pfnDestroyDevice({&slot});
         CHECK(!slot.state);
      } else if (iface == D3D11_1_DDI_INTERFACE_VERSION) {
         auto *um11 = reinterpret_cast<D3D11DDI_CORELAYER_DEVICECALLBACKS *>(
            page + sys.dwPageSize - sizeof(D3D11DDI_CORELAYER_DEVICECALLBACKS));
         std::memset(um11, 0, sizeof(*um11));
         um11->pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY {};
         um11->pfnPerformAmortizedProcessingCb = amortizedCb;
         args.p11UMCallbacks = um11;
         args.p11_1DeviceFuncs = &t11;
         args.DXGIBaseDDI.pDXGIDDIBaseFunctions3 = &dxgi12;
         args.ppfnRetrieveSubObject = &retrieve;
         CHECK(CreateDevice({&adapter}, &args) == S_OK);
         CHECK(slot.state && slot.state->performAmortizedProcessing == amortizedCb);
         t11.pfnDestroyDevice({&slot});
         CHECK(!slot.state);
      } else {
         auto *um20 = reinterpret_cast<D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS *>(
            page + sys.dwPageSize - sizeof(D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS));
         std::memset(um20, 0, sizeof(*um20));
         um20->pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY {};
         um20->pfnPerformAmortizedProcessingCb = amortizedCb;
         um20->pfnCreateContextVirtualCb = [](D3D10DDI_HRTCORELAYER,
            D3DWDDM2_0DDICB_CREATECONTEXTVIRTUAL *ctx) APIENTRY -> HRESULT {
            ctx->hContext = handle<HANDLE>(0x3000); return S_OK;
         };
         args.pWDDM2_0UMCallbacks = um20;
         args.pWDDM2_0DeviceFuncs = &t20;
         args.DXGIBaseDDI.pDXGIDDIBaseFunctions5 = &dxgi14;
         args.ppfnRetrieveSubObject = &retrieve;
         CHECK(CreateDevice({&adapter}, &args) == S_OK);
         CHECK(slot.state && slot.state->performAmortizedProcessing == amortizedCb);
         t20.pfnDestroyDevice({&slot});
         CHECK(!slot.state);
      }
   }
   CHECK(VirtualFree(page, 0, MEM_RELEASE));

   /* 2. Same-thread, outside-lock, reentrant DestroySampler, nested DDI11->DDI10
    * Flush single-shot, empty Flush, non-Present submit, Present/Present1, and
    * failed submit exclusion. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_device(dev, &adapter);
      dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
      dev.hRTCoreLayer.handle = handle<HANDLE>(0x7777);
      dev.performAmortizedProcessing = amortizedCb;
      static unsigned samplersDestroyed;
      samplersDestroyed = 0;
      dev.vk.DestroySampler = [](VkDevice, VkSampler, const VkAllocationCallbacks *) VKAPI_CALL {
         ++samplersDestroyed;
      };
      D3D11_1DDI_DEVICEFUNCS t11{}; device_fill_table11(&t11);
      D3DWDDM2_0DDI_DEVICEFUNCS t20{}; device_fill_table20(&t20);
      DXGI1_4_DDI_BASE_FUNCTIONS dxgi14{}; dxgi_fill_presentation14(&dxgi14);
      static HRESULT presentCbResult;
      presentCbResult = S_OK;
      DXGI_DDI_BASE_CALLBACKS dxgiCb{};
      dxgiCb.pfnPresentCb = [](HANDLE, DXGIDDICB_PRESENT *) APIENTRY -> HRESULT { return presentCbResult; };
      dev.dxgi = &dxgiCb;

      Sampler sampler{&dev, handle<VkSampler>(0x900)};
      /* Give DestroySampler an actual in-flight sequence. An unused sampler
       * has sequence zero and the nested empty Flush may retire it at once. */
      CHECK(cmd_begin(&dev) && flush(&dev, false) == S_OK);
      CHECK(submissions == 1 && completedValue == 0);
      amortizedCalls = 0;
      entryThreadId = GetCurrentThreadId();
      activeAmortizedDev = &dev;
      activeTable11 = &t11;
      activeHandle = {&dev};
      reentrantSampler = {&sampler};
      doReentrantDestroy = true;
      doNestedFlush = true;
      checkUnlockedFromOtherThread = true;
      otherThreadSawUnlocked = false;
      sameThreadMatched = false;

      /* Nested DDI11 -> DDI10 Flush with no recorded work still triggers once,
       * outside the lock, on the same thread; reentrant DestroySampler + nested
       * Flush inside the callback do not recursively re-fire the callback. */
      CHECK(t11.pfnFlush({&dev}, 0));
      CHECK(amortizedCalls == 1 && sameThreadMatched && otherThreadSawUnlocked);
      CHECK(dev.deferred.size() == 1 && samplersDestroyed == 0);
      completedValue = 1;
      /* WDDM2.0 Flush -> DDI11 Flush -> DDI10 Flush with recorded work: single shot. */
      CHECK(cmd_begin(&dev));
      amortizedCalls = 0;
      doReentrantDestroy = false;
      doNestedFlush = false;
      otherThreadSawUnlocked = false;
      CHECK(t20.pfnFlush({&dev}, D3DWDDM2_0DDI_CONTEXTTYPE_3D, 0));
      CHECK(amortizedCalls == 1 && submissions == 2 && sameThreadMatched && otherThreadSawUnlocked);
      CHECK(dev.deferred.empty() && samplersDestroyed == 1);

      /* Non-Present, non-Flush actual submission (QueryGetData flushing a pending query). */
      Query q{}; q.dev = &dev; q.type = D3D10DDI_QUERY_EVENT; q.state = QueryState::Ended;
      CHECK(cmd_begin(&dev));
      q.seq = dev.recordingSeq();
      amortizedCalls = 0;
      otherThreadSawUnlocked = false;
      BOOL queryDone = FALSE;
      t11.pfnQueryGetData({&dev}, {&q}, &queryDone, sizeof(queryDone), 0);
      CHECK(submissions == 3 && amortizedCalls == 1 && sameThreadMatched && otherThreadSawUnlocked);

      /* DXGI Present and Present1 (single-shot outside lock). */
      RuntimeResource *rt = nullptr;
      Resource primary{}; primary.dev = &dev; primary.kind = ResKind::Image;
      primary.storage.image = handle<VkImage>(0x10);
      D3D10DDIARG_CREATERESOURCE resDesc{};
      D3D10DDI_MIPINFO mip{720, 1280, 1, 720, 1280, 1};
      DXGI_DDI_PRIMARY_DESC pdesc{};
      pdesc.ModeDesc.Width = 720;
      pdesc.ModeDesc.Height = 1280;
      pdesc.ModeDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      pdesc.ModeDesc.RefreshRate = {60, 1};
      pdesc.ModeDesc.ScanlineOrdering = DXGI_DDI_MODE_SCANLINE_ORDER_PROGRESSIVE;
      pdesc.ModeDesc.Rotation = DXGI_DDI_MODE_ROTATION_IDENTITY;
      resDesc.pPrimaryDesc = &pdesc; resDesc.pMipInfoList = &mip;
      resDesc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      resDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; resDesc.MipLevels = resDesc.ArraySize = 1;
      resDesc.SampleDesc.Count = 1;
      dev.pagingQueue = 0x600;
      dev.kt.pfnMakeResidentCb = [](HANDLE h, D3DDDI_MAKERESIDENT *resident) APIENTRY -> HRESULT {
         CHECK(h == handle<HANDLE>(0x4000) && resident->hPagingQueue == 0x600 &&
               resident->NumAllocations == 1 && resident->AllocationList[0] == 0x55);
         resident->PagingFenceValue = 0; return S_OK;
      };
      dev.kt.pfnSetDisplayModeCb = [](HANDLE, D3DDDICB_SETDISPLAYMODE *) APIENTRY -> HRESULT { return S_OK; };
      dev.kt.pfnAllocateCb = [](HANDLE, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
         a->pAllocationInfo2[0].hAllocation = 0x55;
         a->hKMResource = 0x56;
         return S_OK;
      };
      dev.kt.pfnDeallocateCb = [](HANDLE, const D3DDDICB_DEALLOCATE *) APIENTRY -> HRESULT { return S_OK; };
      CHECK(runtime_primary_create(&dev, &resDesc, {handle<HANDLE>(0x88)}, &rt,
         &primary.width, &primary.height, &primary.pitch) == S_OK);
      primary.storage.runtime = rt;

      DXGI_DDI_ARG_PRESENT present{};
      present.hDevice = reinterpret_cast<DXGI_DDI_HDEVICE>(&dev);
      present.hSurfaceToPresent = reinterpret_cast<DXGI_DDI_HRESOURCE>(&primary);
      present.Flags.Flip = 1;
      present.FlipInterval = DXGI_DDI_FLIP_INTERVAL_ONE;
      amortizedCalls = 0; otherThreadSawUnlocked = false;
      CHECK(dxgi14.pfnPresent(&present) == S_OK);
      CHECK(amortizedCalls == 1 && sameThreadMatched && otherThreadSawUnlocked);

      DXGI_DDI_ARG_PRESENTSURFACE surf{present.hSurfaceToPresent, 0};
      DXGI_DDI_ARG_PRESENT1 present1{};
      present1.hDevice = present.hDevice;
      present1.phSurfacesToPresent = &surf;
      present1.SurfacesToPresent = 1;
      present1.Flags.Flip = 1;
      present1.FlipInterval = DXGI_DDI_FLIP_INTERVAL_ONE;
      amortizedCalls = 0; otherThreadSawUnlocked = false;
      CHECK(dxgi14.pfnPresent1(&present1) == S_OK);
      CHECK(amortizedCalls == 1 && sameThreadMatched && otherThreadSawUnlocked);

      /* Failed PresentCb (device removed) and failed submit must not call amortized cb. */
      amortizedCalls = 0;
      presentCbResult = DXGI_ERROR_DEVICE_REMOVED;
      CHECK(dxgi14.pfnPresent(&present) == DXGI_ERROR_DEVICE_REMOVED);
      CHECK(amortizedCalls == 0 && FAILED(dev.lost));
      CHECK(!t11.pfnFlush({&dev}, 0) && amortizedCalls == 0);

      CHECK(runtime_destroy(rt) == S_OK);
      cmd_destroy(&dev);

      /* Failed QueueSubmit2 must not invoke amortized processing. */
      reset(); reset_device(dev, &adapter);
      dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
      dev.hRTCoreLayer.handle = handle<HANDLE>(0x7777);
      dev.performAmortizedProcessing = amortizedCb;
      failAt = 2; amortizedCalls = 0;
      CHECK(cmd_begin(&dev));
      CHECK(!t11.pfnFlush({&dev}, 0));
      CHECK(FAILED(dev.lost) && amortizedCalls == 0);
      cmd_destroy(&dev);
   }

   /* 3. Device lifetime retention: cross-thread DestroyDevice waits until callback
    * finishes without deadlocking reentrant DDIs, and same-thread DestroyDevice
    * inside callback defers `delete dev` until callback returns. */
   for (bool sameThreadDestroy : {false, true}) {
      Adapter adapter; make_adapter(adapter);
      D3DDDI_DEVICECALLBACKS kt{};
      make_runtime_callbacks(kt);
      D3D11_1DDI_DEVICEFUNCS t11{};
      DXGI1_2_DDI_BASE_FUNCTIONS dxgi12{};
      DXGI_DDI_BASE_CALLBACKS dxgiCb{};
      PFND3D10DDI_RETRIEVESUBOBJECT retrieve = nullptr;
      DeviceSlot slot{};
      static std::atomic<bool> destroyReturned;
      static std::thread destroyer;
      static D3D11_1DDI_DEVICEFUNCS *sTable;
      static DeviceSlot *sSlot;
      static bool sSameThread;
      destroyReturned = false;
      sTable = &t11; sSlot = &slot; sSameThread = sameThreadDestroy;
      amortizedCalls = 0;

      D3D11DDI_CORELAYER_DEVICECALLBACKS um11{};
      um11.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY {};
      um11.pfnPerformAmortizedProcessingCb = [](D3D10DDI_HRTCORELAYER) APIENTRY {
         ++amortizedCalls;
         Sampler s{sSlot->state, handle<VkSampler>(0x91)};
         if (sSameThread) {
            sTable->pfnDestroySampler({sSlot}, {&s});
            sTable->pfnDestroyDevice({sSlot});
            CHECK(!sSlot->state);
         } else {
            destroyer = std::thread([&] {
               sTable->pfnDestroyDevice({sSlot});
               destroyReturned = true;
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            CHECK(!destroyReturned && sSlot->state);
            sTable->pfnDestroySampler({sSlot}, {&s});
         }
      };
      D3D10DDIARG_CREATEDEVICE args{};
      args.hDrvDevice.pDrvPrivate = &slot;
      args.hRTDevice.handle = handle<HANDLE>(0x4000);
      args.hRTCoreLayer.handle = handle<HANDLE>(0x7777);
      args.pKTCallbacks = &kt;
      args.p11UMCallbacks = &um11;
      args.p11_1DeviceFuncs = &t11;
      args.DXGIBaseDDI.pDXGIBaseCallbacks = &dxgiCb;
      args.DXGIBaseDDI.pDXGIDDIBaseFunctions3 = &dxgi12;
      args.ppfnRetrieveSubObject = &retrieve;
      args.Interface = D3D11_1_DDI_INTERFACE_VERSION;
      CHECK(CreateDevice({&adapter}, &args) == S_OK);
      CHECK(t11.pfnFlush({&slot}, 0));
      if (!sameThreadDestroy) destroyer.join();
      CHECK(amortizedCalls == 1 && !slot.state);
   }
   activeAmortizedDev = nullptr; activeTable11 = nullptr;
   doReentrantDestroy = doNestedFlush = checkUnlockedFromOtherThread = false;
   std::puts("PASS: pfnPerformAmortizedProcessingCb negotiated read, same-thread/unlocked/reentrant/nested single-shot, Flush/Present/submit/fail and device lifetime (CPU controls)");
}

static void retirement_oom_contract()
{
   const auto init_retirement_device = [](Device &dev, Adapter &adapter) {
      init_device(dev, &adapter);
      adapter.vk.caps.memory.memoryTypeCount = 1;
      adapter.vk.caps.memory.memoryTypes[0].propertyFlags =
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   };
   /* 1. Creation-time reservation allows zero-allocation retirement under OOM,
    * preserving exact lastUse/seq, slice refs, and View-before-Image order. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_retirement_device(dev, adapter);
      D3D10DDI_DEVICEFUNCS t10{};
      resource_fill_table(&t10);
      state_fill_table(&t10);
      query_fill_table(&t10);
      static unsigned imagesCreated, imagesDestroyed, memoriesDestroyed, samplersDestroyed, poolsDestroyed;
      imagesCreated = imagesDestroyed = memoriesDestroyed = samplersDestroyed = poolsDestroyed = 0;
      dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
         *out = handle<VkImage>(0x100 + ++imagesCreated); return VK_SUCCESS;
      };
      dev.vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *req) VKAPI_CALL {
         req->size = 4096; req->alignment = 256; req->memoryTypeBits = 1;
      };
      dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
         *out = handle<VkDeviceMemory>(0x200); return VK_SUCCESS;
      };
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         *out = handle<VkImageView>(0x300); return VK_SUCCESS;
      };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
         *out = handle<VkSampler>(0x400); return VK_SUCCESS;
      };
      dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
         *out = handle<VkBuffer>(0x500); return VK_SUCCESS;
      };
      dev.vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements *req) VKAPI_CALL {
         req->size = 4096; req->alignment = 256; req->memoryTypeBits = 1;
      };
      static uint8_t chunkMem[4096];
      dev.vk.MapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **out) VKAPI_CALL {
         *out = chunkMem; return VK_SUCCESS;
      };
      dev.vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL {
         ++imagesDestroyed; events.push_back(5);
      };
      dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL {
         ++memoriesDestroyed; events.push_back(6);
      };
      dev.vk.DestroySampler = [](VkDevice, VkSampler, const VkAllocationCallbacks *) VKAPI_CALL {
         ++samplersDestroyed;
      };
      dev.vk.DestroyQueryPool = [](VkDevice, VkQueryPool, const VkAllocationCallbacks *) VKAPI_CALL {
         ++poolsDestroyed;
      };
      dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *, const VkAllocationCallbacks *, VkQueryPool *out) VKAPI_CALL {
         *out = handle<VkQueryPool>(0x600); return VK_SUCCESS;
      };

      /* The DDI constructs and destroys these objects in runtime-owned bytes;
       * avoid a second C++ destructor on scope exit after DestroyResource. */
      alignas(Resource) BYTE imgBytes[sizeof(Resource)]{}, bufBytes[sizeof(Resource)]{};
      D3D10DDI_MIPINFO imgMip{32, 32, 1, 32, 32, 1};
      D3D10DDIARG_CREATERESOURCE imgDesc{};
      imgDesc.pMipInfoList = &imgMip; imgDesc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      imgDesc.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE; imgDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      imgDesc.MipLevels = imgDesc.ArraySize = 1; imgDesc.SampleDesc.Count = 1;
      t10.pfnCreateResource({&dev}, &imgDesc, {imgBytes}, {});
      CHECK(SUCCEEDED(dev.lost));
      auto &imgRes = *std::launder(reinterpret_cast<Resource *>(imgBytes));
      CHECK(SUCCEEDED(dev.lost) && imgRes.storage.image);

      alignas(View) BYTE viewBytes[sizeof(View)]{};
      D3D10DDIARG_CREATESHADERRESOURCEVIEW srvDesc{};
      srvDesc.hDrvResource = {&imgRes}; srvDesc.Format = imgRes.format;
      srvDesc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      srvDesc.Tex2D = {0, 0, 1, 1};
      t10.pfnCreateShaderResourceView({&dev}, &srvDesc, {viewBytes}, {});
      CHECK(SUCCEEDED(dev.lost));
      CHECK(view_get(std::launder(reinterpret_cast<View *>(viewBytes))) != VK_NULL_HANDLE);

      Sampler sampMem{};
      D3D10_DDI_SAMPLER_DESC sampDesc{};
      sampDesc.AddressU = sampDesc.AddressV = sampDesc.AddressW = D3D10_DDI_TEXTURE_ADDRESS_CLAMP;
      t10.pfnCreateSampler({&dev}, &sampDesc, {&sampMem}, {});

      alignas(Query) BYTE queryBytes[sizeof(Query)]{};
      D3D10DDIARG_CREATEQUERY queryDesc{D3D10DDI_QUERY_OCCLUSION, 0};
      t10.pfnCreateQuery({&dev}, &queryDesc, {queryBytes}, {});

      D3D10DDI_MIPINFO bufMip{256, 1, 1, 256, 1, 1};
      D3D10DDIARG_CREATERESOURCE bufDesc{};
      bufDesc.pMipInfoList = &bufMip; bufDesc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
      bufDesc.Usage = D3D10_DDI_USAGE_DYNAMIC; bufDesc.BindFlags = D3D10_DDI_BIND_CONSTANT_BUFFER;
      bufDesc.MapFlags = D3D10_DDI_CPU_ACCESS_WRITE; bufDesc.MipLevels = bufDesc.ArraySize = 1;
      bufDesc.SampleDesc.Count = 1;
      t10.pfnCreateResource({&dev}, &bufDesc, {bufBytes}, {});
      CHECK(SUCCEEDED(dev.lost));
      auto &bufRes = *std::launder(reinterpret_cast<Resource *>(bufBytes));
      Chunk *bufChunk = bufRes.slice.chunk;
      CHECK(bufChunk && bufChunk->live == 1);

      dev.submitted = 3;
      imgRes.storage.lastUse = 3;
      bufRes.sliceLastUse = 3;
      completedValue = 2;

      bool escaped = false;
      program_fail_new_after(0);
      try {
         t10.pfnDestroyShaderResourceView({&dev}, {viewBytes});
         t10.pfnDestroyResource({&dev}, {&imgRes});
         t10.pfnDestroySampler({&dev}, {&sampMem});
         t10.pfnDestroyQuery({&dev}, {queryBytes});
         t10.pfnDestroyResource({&dev}, {&bufRes});
      } catch (const std::bad_alloc &) {
         escaped = true;
      }
      program_fail_new_after(-1);
      CHECK(!escaped && SUCCEEDED(dev.lost));
      CHECK(!viewsDestroyed && !imagesDestroyed && !memoriesDestroyed && !samplersDestroyed && !poolsDestroyed);
      CHECK(!bufChunk->live && bufChunk->used && dev.deferred.size() == 4 && waiting_slices(dev) == 1);

      retire(&dev);
      CHECK(!viewsDestroyed && !imagesDestroyed && dev.deferred.size() == 4 && waiting_slices(dev) == 1 && bufChunk->used);

      completedValue = 3;
      events.clear();
      retire(&dev);
      CHECK(viewsDestroyed == 1 && imagesDestroyed == 1 && memoriesDestroyed == 1 &&
            samplersDestroyed == 1 && !poolsDestroyed);
      CHECK(dev.deferred.empty() && !waiting_slices(dev) && !bufChunk->used);
      CHECK(events == std::vector<unsigned>({4, 5, 6}));
      queries_trim(&dev); retire(&dev);
      CHECK(poolsDestroyed == 1 && !dev.deferredReserved);
      upload_destroy(&dev);
      cmd_destroy(&dev);
   }

   /* 2. Direct/unreserved defer() OOM during view_destroy and storage_destroy:
    * partial enqueued + unqueued GPU handles retain ownership, exception does
    * not escape, device is marked lost and retained on undrainedDevices. */
   {
      reset();
      Adapter adapter;
      Device *dev = new Device();
      init_device(*dev, &adapter);
      D3D10DDI_DEVICEFUNCS t10{};
      resource_fill_table(&t10);
      device_fill_table(&t10);
      static unsigned imagesDestroyed, memoriesDestroyed, bufferViewsDestroyed, vkDeviceDestroys;
      imagesDestroyed = memoriesDestroyed = bufferViewsDestroyed = vkDeviceDestroys = 0;
      dev->vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL { ++imagesDestroyed; };
      dev->vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL { ++memoriesDestroyed; };
      dev->vk.DestroyBufferView = [](VkDevice, VkBufferView, const VkAllocationCallbacks *) VKAPI_CALL { ++bufferViewsDestroyed; };
      dev->vk.DestroyDevice = [](VkDevice, const VkAllocationCallbacks *) VKAPI_CALL { ++vkDeviceDestroys; };

      alignas(Resource) unsigned char resBytes[sizeof(Resource)]{};
      Resource *res = new (resBytes) Resource();
      res->dev = dev; res->kind = ResKind::Image;
      res->storage.image = handle<VkImage>(0x10);
      res->storage.memory = handle<VkDeviceMemory>(0x20);
      res->storage.lastUse = 2;
      dev->resources = res;
      alignas(View) unsigned char viewBytes[sizeof(View)]{};
      View *view = new (viewBytes) View();
      view->dev = dev; view->res = res; view->next = nullptr;
      res->views = view;
      dev->views.push_back(view);
      view->cache[0] = {res->storage.image, handle<VkImageView>(0x30), false};
      view->cache[1] = {res->storage.image, handle<VkImageView>(0x31), true};
      view->bufferView = handle<VkBufferView>(0x40);
      dev->submitted = 2;
      completedValue = 1;

      /* Let the 1st defer() allocate & enqueue, then fail all subsequent news. */
      bool escaped = false;
      program_fail_new_after(1);
      try {
         t10.pfnDestroyShaderResourceView({dev}, {view});
         t10.pfnDestroyResource({dev}, {res});
      } catch (const std::bad_alloc &) {
         escaped = true;
      }
      program_fail_new_after(-1);
      CHECK(!escaped && dev->views.empty() && !dev->resources);
      CHECK(dev->deferred.size() == 1 && dev->deferred.front().seq == 2);
      CHECK(!viewsDestroyed && !imagesDestroyed && !memoriesDestroyed && !bufferViewsDestroyed);
      /* DestroyResource's removal-only DDI scope records the D3D status as
       * well as reporting it through SetErrorCb. */
      CHECK(dev->lost == D3DDDIERR_DEVICEREMOVED && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(dev->unqueuedDeferredHandles);

      /* Advancing completedValue after removal must not retire deferred items. */
      completedValue = 2;
      retire(dev, false);
      CHECK(dev->deferred.size() == 1 && !viewsDestroyed && !imagesDestroyed && !memoriesDestroyed);

      /* DestroyDevice retains dev in adapter.undrainedDevices without DestroyDevice. */
      DeviceSlot slot{dev};
      t10.pfnDestroyDevice({&slot});
      CHECK(!slot.state && adapter.undrainedDevices == dev && !vkDeviceDestroys);
      CHECK(!viewsDestroyed && !imagesDestroyed && !memoriesDestroyed);
      adapter.undrainedDevices = nullptr;
      delete dev;
   }

   /* 3. Direct/unreserved defer() OOM when seq is already idle (seq == 0 or
    * sequence_done): disposes immediately without error or leaking handles. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_device(dev, &adapter);
      completedValue = 5;
      dev.submitted = 5;
      program_fail_new_after(0);
      defer(&dev, DeferredType::ImageView, 0x77, 5, handle<VkImage>(0x10));
      defer(&dev, DeferredType::ImageView, 0x78, 0, handle<VkImage>(0x10));
      program_fail_new_after(-1);
      CHECK(SUCCEEDED(dev.lost) && !dev.unqueuedDeferredHandles && viewsDestroyed == 2 && dev.deferred.empty());
   }

   /* 4. A released slice needs no memory for its retirement. It does not
    * retire before its last use completes, not at all on a lost device before
    * the teardown has proven it idle, and other slices keep their chunk. */
   for (bool lost : {false, true}) {
      reset();
      Adapter adapter;
      Device dev;
      init_device(dev, &adapter);
      D3D10DDI_DEVICEFUNCS t10{};
      resource_fill_table(&t10);
      static unsigned buffersDestroyed;
      buffersDestroyed = 0;
      dev.vk.DestroyBuffer = [](VkDevice, VkBuffer, const VkAllocationCallbacks *) VKAPI_CALL { ++buffersDestroyed; };
      Chunk *chunk = new Chunk();
      chunk->kind = ChunkKind::Dedicated;
      chunk->buffer = handle<VkBuffer>(0x77);
      chunk->live = 2;
      dev.chunks.push_back(chunk);
      dev.submitted = 5;
      completedValue = 3;

      alignas(Resource) unsigned char bufBytes[2][sizeof(Resource)]{};
      Resource *buf[2];
      for (unsigned i = 0; i < 2; ++i) {
         buf[i] = new (bufBytes[i]) Resource();
         buf[i]->dev = &dev; buf[i]->kind = ResKind::Buffer; buf[i]->size = 64;
         buf[i]->slice = {chunk, i * 256, 64}; buf[i]->sliceLastUse = 5 - i;
         buf[i]->next = dev.resources; dev.resources = buf[i];
         if (i) buf[0]->previous = buf[1];
      }
      bool escaped = false;
      program_fail_new_after(0);
      try {
         t10.pfnDestroyResource({&dev}, {buf[0]});
         CHECK(chunk->live == 1 && !waiting_slices(dev));
         t10.pfnDestroyResource({&dev}, {buf[1]});
      } catch (const std::bad_alloc &) {
         escaped = true;
      }
      program_fail_new_after(-1);
      CHECK(!escaped && !dev.resources && SUCCEEDED(dev.lost) && lastError == S_OK);
      CHECK(!chunk->live && waiting_slices(dev) == 1 && !buffersDestroyed);

      completedValue = 4; // The first released slice is in use until 5.
      retire(&dev, false);
      CHECK(waiting_slices(dev) == 1 && !buffersDestroyed);
      if (lost) dev.lost = DXGI_ERROR_DEVICE_REMOVED;
      completedValue = 5;
      retire(&dev, false);
      CHECK(waiting_slices(dev) == (lost ? 1 : 0) && buffersDestroyed == (lost ? 0 : 1));
      retire(&dev, true);
      CHECK(!waiting_slices(dev) && buffersDestroyed == 1 && dev.chunks.empty());
      upload_destroy(&dev);
   }

   /* 5. R1 balanced reservation: repeated image_create, view_get, compile,
    * CreateSampler, and CreateQuery failures leave deferredReserved and
    * freeDeferred node count stable without GPU child leaks. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_retirement_device(dev, adapter);
      D3D10DDI_DEVICEFUNCS t10{};
      resource_fill_table(&t10);
      state_fill_table(&t10);
      query_fill_table(&t10);
      shader_fill_table(&t10);

      static unsigned liveImages, liveMemories, liveImageViews, liveSamplers, livePools, liveShaders;
      static int failMode;
      liveImages = liveMemories = liveImageViews = liveSamplers = livePools = liveShaders = 0;
      failMode = 0;
      dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
         if (failMode == 1) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
         *out = handle<VkImage>(0x1100 + ++liveImages);
         return VK_SUCCESS;
      };
      dev.vk.DestroyImage = [](VkDevice, VkImage img, const VkAllocationCallbacks *) VKAPI_CALL {
         if (img) --liveImages;
      };
      dev.vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *req) VKAPI_CALL {
         req->size = 4096; req->alignment = 256; req->memoryTypeBits = 1;
      };
      dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
         if (failMode == 2) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
         *out = handle<VkDeviceMemory>(0x1200 + ++liveMemories);
         return VK_SUCCESS;
      };
      dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory mem, const VkAllocationCallbacks *) VKAPI_CALL {
         if (mem) --liveMemories;
      };
      dev.vk.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) VKAPI_CALL {
         return failMode == 3 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
      };
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         if (failMode == 4) return VK_ERROR_OUT_OF_HOST_MEMORY;
         *out = handle<VkImageView>(0x1300 + ++liveImageViews);
         return VK_SUCCESS;
      };
      dev.vk.DestroyImageView = [](VkDevice, VkImageView v, const VkAllocationCallbacks *) VKAPI_CALL {
         if (v) --liveImageViews;
      };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *) VKAPI_CALL {
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      };
      dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *, const VkAllocationCallbacks *, VkQueryPool *) VKAPI_CALL {
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      };
      dev.vk.CreateShadersEXT = [](VkDevice, uint32_t, const VkShaderCreateInfoEXT *, const VkAllocationCallbacks *, VkShaderEXT *) VKAPI_CALL {
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      };

      D3D10DDI_MIPINFO mip{32, 32, 1, 32, 32, 1};
      D3D10DDIARG_CREATERESOURCE imgDesc{};
      imgDesc.pMipInfoList = &mip; imgDesc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
      imgDesc.BindFlags = D3D10_DDI_BIND_SHADER_RESOURCE; imgDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      imgDesc.MipLevels = imgDesc.ArraySize = 1; imgDesc.SampleDesc.Count = 1;

      size_t peakFree = 0;
      for (int iter = 0; iter < 12; ++iter) {
         failMode = 1 + (iter % 3);
         Resource res{};
         res.dev = &dev; res.kind = ResKind::Image; res.imageType = VK_IMAGE_TYPE_2D;
         res.format = imgDesc.Format; res.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
         res.width = 32; res.height = 32; res.depth = 1; res.mips = 1; res.arraySize = 1; res.samples = VK_SAMPLE_COUNT_1_BIT;
         res.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
         CHECK(FAILED(image_create(&dev, &res)));
         CHECK(dev.deferredReserved == 0 && !liveImages && !liveMemories);
         if (!iter) peakFree = dev.freeDeferred.size();
         CHECK(dev.freeDeferred.size() == peakFree);
      }

      failMode = 0;
      Resource okImg{};
      okImg.dev = &dev; okImg.kind = ResKind::Image; okImg.imageType = VK_IMAGE_TYPE_2D;
      okImg.format = imgDesc.Format; okImg.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
      okImg.width = 32; okImg.height = 32; okImg.depth = 1; okImg.mips = 1; okImg.arraySize = 1; okImg.samples = VK_SAMPLE_COUNT_1_BIT;
      okImg.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      CHECK(SUCCEEDED(image_create(&dev, &okImg)));
      CHECK(dev.deferredReserved == 2 && liveImages == 1 && liveMemories == 1);

      View view{};
      view.dev = &dev; view.res = &okImg; view.type = ViewType::SRV;
      view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.info.format = VK_FORMAT_R8G8B8A8_UNORM;
      view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      failMode = 4;
      for (int iter = 0; iter < 6; ++iter) {
         CHECK(view_get(&view) == VK_NULL_HANDLE);
         CHECK(dev.deferredReserved == 2 && !liveImageViews);
         CHECK(dev.freeDeferred.size() == 3);
      }

      for (int iter = 0; iter < 4; ++iter) {
         dev.lost = S_OK;
         Sampler samp{};
         D3D10_DDI_SAMPLER_DESC sd{};
         sd.AddressU = sd.AddressV = sd.AddressW = D3D10_DDI_TEXTURE_ADDRESS_CLAMP;
         t10.pfnCreateSampler({&dev}, &sd, {&samp}, {});
         dev.lost = S_OK;
         alignas(Query) BYTE queryBytes[sizeof(Query)]{};
         D3D10DDIARG_CREATEQUERY qd{D3D10DDI_QUERY_OCCLUSION, 0};
         t10.pfnCreateQuery({&dev}, &qd, {queryBytes}, {});
         CHECK(dev.deferredReserved == 2 && dev.freeDeferred.size() == 3);
      }

      const auto u32_le = [](const BYTE *p) {
         UINT v = 0;
         std::memcpy(&v, p, sizeof(v));
         return v;
      };
      std::vector<UINT> vsTokens;
      std::vector<D3D10DDIARG_SIGNATURE_ENTRY> vsIn, vsOut;
      for (UINT c = 0; c < u32_le(g_VS + 28); ++c) {
         const BYTE *chunk = g_VS + u32_le(g_VS + 32 + 4 * c);
         const BYTE *data = chunk + 8;
         if (!std::memcmp(chunk, "SHDR", 4) || !std::memcmp(chunk, "SHEX", 4)) {
            vsTokens.resize(u32_le(chunk + 4) / 4);
            std::memcpy(vsTokens.data(), data, u32_le(chunk + 4));
         } else if (!std::memcmp(chunk, "ISGN", 4) || !std::memcmp(chunk, "OSGN", 4)) {
            auto &entries = chunk[0] == 'I' ? vsIn : vsOut;
            for (UINT i = 0; i < u32_le(data); ++i) {
               const BYTE *e = data + 8 + 24 * i;
               entries.push_back({(D3D10_SB_NAME)u32_le(e + 8), u32_le(e + 16), e[20]});
            }
         }
      }
      D3D10DDIARG_STAGE_IO_SIGNATURES vsSig{vsIn.data(), (UINT)vsIn.size(), vsOut.data(), (UINT)vsOut.size()};
      const UINT badTokens[2] = {(uint32_t(D3D10_SB_VERTEX_SHADER) << 16) | 0x0050u, 2u};
      D3D10DDIARG_STAGE_IO_SIGNATURES emptySig{};
      for (int iter = 0; iter < 4; ++iter) {
         dev.lost = S_OK;
         alignas(Shader) BYTE badMem[sizeof(Shader)];
         t10.pfnCreateVertexShader({&dev}, badTokens, {badMem}, {}, &emptySig);
         dev.lost = S_OK;
         alignas(Shader) BYTE vsMem[sizeof(Shader)];
         t10.pfnCreateVertexShader({&dev}, vsTokens.data(), {vsMem}, {}, &vsSig);
         CHECK(dev.deferredReserved == 2 && !liveShaders && dev.freeDeferred.size() == 3);
      }

      completedValue = 0;
      storage_destroy(&dev, okImg.storage, true);
      CHECK(dev.deferredReserved == 0 && !liveImages && !liveMemories);
      dev.freeDeferred.clear();
      cmd_destroy(&dev);
   }

   /* 6. R2 completion-advancing defer() OOM preserves View -> Image -> Memory order. */
   {
      reset();
      Adapter adapter;
      Device dev;
      init_device(dev, &adapter);
      static unsigned imagesDestroyed, memoriesDestroyed;
      imagesDestroyed = memoriesDestroyed = 0;
      dev.vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(viewsDestroyed == 1 && memoriesDestroyed == 0);
         ++imagesDestroyed;
         events.push_back(5);
      };
      dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(viewsDestroyed == 1 && imagesDestroyed == 1);
         ++memoriesDestroyed;
         events.push_back(6);
      };

      const VkImage img = handle<VkImage>(0x2100);
      const VkImageView view = handle<VkImageView>(0x2200);
      const VkDeviceMemory mem = handle<VkDeviceMemory>(0x2300);
      dev.submitted = 7;
      completedValue = 6;
      defer(&dev, DeferredType::ImageView, (uint64_t)view, 7, img);
      CHECK(dev.deferred.size() == 1 && dev.freeDeferred.empty() && !viewsDestroyed);

      completedValue = 7;
      program_fail_new_after(0);
      defer(&dev, DeferredType::Image, (uint64_t)img, 7);
      defer(&dev, DeferredType::Memory, (uint64_t)mem, 7);
      program_fail_new_after(-1);
      retire(&dev, false);
      CHECK(SUCCEEDED(dev.lost) && !dev.unqueuedDeferredHandles);
      CHECK(viewsDestroyed == 1 && imagesDestroyed == 1 && memoriesDestroyed == 1);
      CHECK(events == std::vector<unsigned>({4, 5, 6}) && dev.deferred.empty());

      /* If an earlier dependent ImageView cannot drain (ResetCommandBuffer
       * fails inside retire(false) on completed=8), Memory/Image must retain
       * rather than destroying ahead of the pending View. */
      viewsDestroyed = imagesDestroyed = memoriesDestroyed = 0;
      events.clear();
      dev.freeDeferred.clear(); /* Force the intended record-allocation OOM. */
      submissions = 7; /* Match the existing submitted timeline in the stubs. */
      CHECK(cmd_begin(&dev));
      CHECK(SUCCEEDED(flush(&dev, false))); /* submitted == 8 */
      CHECK(dev.submitted == 8 && submissions == 8);
      completedValue = 7;
      defer(&dev, DeferredType::ImageView, (uint64_t)view, 8, img);
      completedValue = 8;
      dev.vk.ResetCommandBuffer = [](VkCommandBuffer, VkCommandBufferResetFlags) VKAPI_CALL {
         return VK_ERROR_DEVICE_LOST;
      };
      program_fail_new_after(0);
      defer(&dev, DeferredType::Image, (uint64_t)img, 8);
      program_fail_new_after(-1);
      CHECK(dev.lost == D3DDDIERR_DEVICEREMOVED && dev.unqueuedDeferredHandles);
      CHECK(!viewsDestroyed && !imagesDestroyed && dev.deferred.size() == 1);
      cmd_destroy(&dev);
   }
   std::puts("PASS: retirement OOM reservation/fallback preserves ownership, seq/slice refs, retirement order and no DDI exception escape (CPU controls)");
}

/* An allocation of the driver which fails is an error of the call and never an
 * exception: what has called cannot catch any. Each one of these fails once
 * while resources, their views and those of Vulkan come into being. */
static void memory_failure_contract()
{
   static struct { int images, buffers, memories, views, bufferViews, pools; uintptr_t serial; VkDeviceSize bytes; } alive;
   const auto memory_device = [](Device &dev, Adapter &adapter) {
      reset(); init_device(dev, &adapter); alive = {};
      adapter.vk.caps.compute = true;
      adapter.vk.caps.storageTexelAlignment = adapter.vk.caps.uniformTexelAlignment = adapter.vk.caps.counterAlignment = 16;
      adapter.vk.caps.maxTexelBufferElements = 65536;
      adapter.vk.vk.GetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat, VkFormatProperties *out) VKAPI_CALL { *out = {~0u, ~0u, ~0u}; };
      auto &memory = adapter.vk.caps.memory;
      memory.memoryTypeCount = 1;
      memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
#define OBJECT(name, type, count) \
      dev.vk.Create##name = [](VkDevice, const Vk##name##CreateInfo *, const VkAllocationCallbacks *, type *out) VKAPI_CALL { \
         ++alive.count; *out = handle<type>(0x1000 + ++alive.serial); return VK_SUCCESS; \
      }; \
      dev.vk.Destroy##name = [](VkDevice, type object, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(object); --alive.count; }
      OBJECT(Image, VkImage, images); OBJECT(ImageView, VkImageView, views); OBJECT(BufferView, VkBufferView, bufferViews);
      OBJECT(DescriptorPool, VkDescriptorPool, pools); OBJECT(Buffer, VkBuffer, buffers);
#undef OBJECT
      dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *info, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
         ++alive.buffers; alive.bytes = info->size; *out = handle<VkBuffer>(0x1000 + ++alive.serial); return VK_SUCCESS;
      };
      dev.vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements *out) VKAPI_CALL { *out = {alive.bytes, 256, 1}; };
      dev.vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *out) VKAPI_CALL { *out = {65536, 256, 1}; };
      /* Not from where the driver gets its own. */
      dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
         void *bytes = std::calloc(1, size_t(info->allocationSize)); CHECK(bytes);
         ++alive.memories; *out = handle<VkDeviceMemory>(uintptr_t(bytes)); return VK_SUCCESS;
      };
      dev.vk.MapMemory = [](VkDevice, VkDeviceMemory memory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **out) VKAPI_CALL {
         *out = (void *)(uintptr_t)memory; return VK_SUCCESS;
      };
      dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory memory, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(memory); --alive.memories; std::free((void *)(uintptr_t)memory);
      };
   };
   const auto nothing_left = [] {
      return !alive.images && !alive.buffers && !alive.memories && !alive.views && !alive.bufferViews && !alive.pools;
   };
   /* Whether an exception came out of the driver. `left` allocations work, after
    * that none does; what is left of them afterwards. */
   const auto escapes = [](int &left, auto &&call) {
      bool escaped = false;
      program_fail_new_after(left);
      try { call(); } catch (const std::bad_alloc &) { escaped = true; }
      left = program_fail_new_after(-1);
      return escaped;
   };

   struct Kind {
      D3D10DDIRESOURCE_TYPE dimension; UINT usage, bind, cpu, misc; DXGI_FORMAT format;
      UINT width, mips, layers, stride; bool filled;
      DXGI_FORMAT read, unordered, target, depth; /* of the views it gets, one for each way to bind it */
   };
   constexpr DXGI_FORMAT none = DXGI_FORMAT_UNKNOWN;
   static const Kind kinds[] = {
      {D3D10DDIRESOURCE_BUFFER, D3D10_DDI_USAGE_DYNAMIC, D3D10_DDI_BIND_CONSTANT_BUFFER, D3D10_DDI_CPU_ACCESS_WRITE, 0, none,
       256, 1, 1, 0, false, none, none, none, none},
      {D3D10DDIRESOURCE_BUFFER, D3D10_DDI_USAGE_DEFAULT, D3D10_DDI_BIND_SHADER_RESOURCE | D3D11_DDI_BIND_UNORDERED_ACCESS, 0, 0, none,
       4096, 1, 1, 0, true, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, none, none},
      {D3D10DDIRESOURCE_BUFFER, D3D10_DDI_USAGE_DEFAULT, D3D10_DDI_BIND_SHADER_RESOURCE | D3D11_DDI_BIND_UNORDERED_ACCESS, 0,
       D3D11_DDI_RESOURCE_MISC_BUFFER_STRUCTURED, none, 4096, 1, 1, 16, false, none, none, none, none},
      {D3D10DDIRESOURCE_TEXTURE2D, D3D10_DDI_USAGE_STAGING, 0, D3D10_DDI_CPU_ACCESS_READ | D3D10_DDI_CPU_ACCESS_WRITE, 0,
       DXGI_FORMAT_R8G8B8A8_UNORM, 64, 3, 2, 0, true, none, none, none, none},
      {D3D10DDIRESOURCE_TEXTURE2D, D3D10_DDI_USAGE_DEFAULT,
       D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE | D3D11_DDI_BIND_UNORDERED_ACCESS, 0, 0,
       DXGI_FORMAT_R8G8B8A8_TYPELESS, 64, 3, 2, 0, false, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM,
       DXGI_FORMAT_R8G8B8A8_UNORM, none},
      {D3D10DDIRESOURCE_TEXTURE2D, D3D10_DDI_USAGE_DEFAULT, D3D10_DDI_BIND_DEPTH_STENCIL | D3D10_DDI_BIND_SHADER_RESOURCE, 0, 0,
       DXGI_FORMAT_R32_TYPELESS, 64, 1, 1, 0, false, DXGI_FORMAT_R32_FLOAT, none, none, DXGI_FORMAT_D32_FLOAT},
      {D3D10DDIRESOURCE_TEXTURE2D, D3D10_DDI_USAGE_DEFAULT, D3D10_DDI_BIND_SHADER_RESOURCE, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM,
       64, 3, 2, 0, true, DXGI_FORMAT_R8G8B8A8_UNORM, none, none, none},
      {D3D10DDIRESOURCE_TEXTURE2D, D3D10_DDI_USAGE_STAGING, 0, D3D10_DDI_CPU_ACCESS_READ | D3D10_DDI_CPU_ACCESS_WRITE, 0,
       DXGI_FORMAT_NV12, 32, 1, 2, 0, true, none, none, none, none},
   };
   static BYTE texels[64 * 64 * 4];
   unsigned failures = 0, kind_failures[std::size(kinds)] = {};
   for (const Kind &kind : kinds) for (int allocations = 0;; ++allocations) {
      const long before = program_own_allocations();
      int left = allocations;
      {
         Adapter adapter; Device dev; memory_device(dev, adapter);
         if (kind.format == DXGI_FORMAT_NV12) {
            adapter.videoEnabled = true; adapter.videoFirmware.resize(128000);
            dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
         }
         D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
         const D3D10DDI_HDEVICE h = {&dev};
         /* One call. If it has to fail nothing but the error is left of it, and
          * it works as soon as there is memory. */
         const auto make = [&](auto &&create) {
            Resource *const resources = dev.resources; const size_t views = dev.views.size();
            const auto made = alive;
            CHECK(!escapes(left, create) && SUCCEEDED(dev.lost));
            if (!setErrorCalls) return;
            CHECK(setErrorCalls == 1 && lastError == E_OUTOFMEMORY && !left);
            CHECK(dev.resources == resources && dev.views.size() == views && alive.images == made.images &&
                  alive.views == made.views && alive.bufferViews == made.bufferViews);
            setErrorCalls = 0; left = -1;
            ++failures; ++kind_failures[&kind - kinds];
            create();
            CHECK(!setErrorCalls && SUCCEEDED(dev.lost));
         };
         D3D10DDI_MIPINFO mips[3];
         const bool buffer = kind.dimension == D3D10DDIRESOURCE_BUFFER;
         for (UINT i = 0; i < 3; ++i) {
            const UINT size = kind.width >> i, height = buffer ? 1 : size;
            mips[i] = {size, height, 1, size, height, 1};
         }
         D3D10_DDIARG_SUBRESOURCE_UP data[6];
         for (auto &one : data) one = {texels, 64 * 4, sizeof(texels)};
         D3D11DDIARG_CREATERESOURCE desc = {};
         desc.pMipInfoList = mips; desc.ResourceDimension = kind.dimension; desc.Usage = kind.usage; desc.BindFlags = kind.bind;
         desc.MapFlags = kind.cpu; desc.MiscFlags = kind.misc; desc.Format = kind.format; desc.SampleDesc.Count = 1;
         desc.MipLevels = kind.mips; desc.ArraySize = kind.layers; desc.ByteStride = kind.stride;
         desc.pInitialDataUP = kind.filled ? data : nullptr;
         alignas(Resource) BYTE resource[sizeof(Resource)];
         alignas(View) BYTE views[4][sizeof(View)];
         const D3D10DDI_HRESOURCE target = {resource};
         make([&] { table.pfnCreateResource(h, &desc, target, {}); });
         const bool has[] = {(kind.bind & D3D10_DDI_BIND_SHADER_RESOURCE) != 0, (kind.bind & D3D11_DDI_BIND_UNORDERED_ACCESS) != 0,
                             (kind.bind & D3D10_DDI_BIND_RENDER_TARGET) != 0, (kind.bind & D3D10_DDI_BIND_DEPTH_STENCIL) != 0};
         const UINT elements = kind.width / (kind.stride ? kind.stride : 4);
         if (has[0]) {
            D3D11DDIARG_CREATESHADERRESOURCEVIEW view = {};
            view.hDrvResource = target; view.Format = kind.read; view.ResourceDimension = kind.dimension;
            if (buffer) view.Buffer.NumElements = elements; else view.Tex2D = {0, 0, kind.mips, kind.layers};
            make([&] { table.pfnCreateShaderResourceView(h, &view, {views[0]}, {}); });
         }
         if (has[1]) {
            D3D11DDIARG_CREATEUNORDEREDACCESSVIEW view = {};
            view.hDrvResource = target; view.Format = kind.unordered; view.ResourceDimension = kind.dimension;
            if (buffer) view.Buffer = {0, elements, kind.stride ? UINT(D3D11_DDI_BUFFER_UAV_FLAG_COUNTER) : 0};
            else view.Tex2D = {0, 0, kind.layers};
            make([&] { table.pfnCreateUnorderedAccessView(h, &view, {views[1]}, {}); });
         }
         if (has[2]) {
            D3D10DDIARG_CREATERENDERTARGETVIEW view = {};
            view.hDrvResource = target; view.Format = kind.target; view.ResourceDimension = kind.dimension;
            view.Tex2D = {1, 0, kind.layers};
            make([&] { table.pfnCreateRenderTargetView(h, &view, {views[2]}, {}); });
         }
         if (has[3]) {
            D3D11DDIARG_CREATEDEPTHSTENCILVIEW view = {};
            view.hDrvResource = target; view.Format = kind.depth; view.ResourceDimension = kind.dimension;
            view.Tex2D = {0, 0, kind.layers};
            make([&] { table.pfnCreateDepthStencilView(h, &view, {views[3]}, {}); });
         }
         for (unsigned i = 0; i < 4; ++i)
            if (has[i] && !buffer) make([&] { view_get(reinterpret_cast<View *>(views[i])); });
         CHECK(dev.views.size() == unsigned(has[0] + has[1] + has[2] + has[3]) && dev.resources);
         CHECK(buffer || alive.views == int(dev.views.size()));
         /* They go without any. */
         int no = 0;
         CHECK(!escapes(no, [&] {
            if (has[0]) table.pfnDestroyShaderResourceView(h, {views[0]});
            if (has[1]) table.pfnDestroyUnorderedAccessView(h, {views[1]});
            if (has[2]) table.pfnDestroyRenderTargetView(h, {views[2]});
            if (has[3]) table.pfnDestroyDepthStencilView(h, {views[3]});
            table.pfnDestroyResource(h, target);
         }));
         CHECK(!setErrorCalls && SUCCEEDED(dev.lost) && dev.views.empty() && !dev.resources);
         completedValue = dev.recordingSeq(); retire(&dev, true);
         upload_destroy(&dev); cmd_destroy(&dev);
         CHECK(nothing_left());
      }
      CHECK(program_own_allocations() == before);
      if (left > 0) break; /* more than all of them need */
   }
   for (const unsigned one : kind_failures) CHECK(one);

   /* Clears wait for the next pass of their view without any memory. */
   static struct { unsigned passes; VkImageView view[40]; VkClearValue value[40]; bool depth[40]; } seen;
   for (const bool memory : {true, false}) {
      Adapter adapter; Device dev; memory_device(dev, adapter); seen = {};
      D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
      const D3D10DDI_HDEVICE h = {&dev};
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL -> VkResult {
         *out = (VkImageView)info->image; return VK_SUCCESS;
      };
      dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
         CHECK(seen.passes < 40);
         const auto *color = info->colorAttachmentCount ? info->pColorAttachments : nullptr;
         const auto &one = color && color->imageView ? *color : *info->pDepthAttachment;
         CHECK(one.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
         seen.depth[seen.passes] = &one != color; seen.view[seen.passes] = one.imageView; seen.value[seen.passes++] = one.clearValue;
      };
      enum { COUNT = PendingClears::ROOM + 1 };
      Resource resources[COUNT]; View views[COUNT];
      for (unsigned i = 0; i < COUNT; ++i) {
         auto &res = resources[i]; res.dev = &dev; res.kind = ResKind::Image; res.imageType = VK_IMAGE_TYPE_2D;
         res.storage.image = handle<VkImage>(0x2000 + i); res.storage.layoutReady = true;
         auto &view = views[i]; view.dev = &dev; view.res = &res; view.width = view.height = 32; view.layers = 1;
         const bool depth = i % 4 == 3;
         view.type = depth ? ViewType::DSV : ViewType::RTV;
         view.format = depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
         view.formatFlags = format_info(view.format)->flags;
         view.info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
         view.info.format = depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
         view.info.subresourceRange = {VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1};
      }
      const auto clear = [&](unsigned i) {
         const float value = float(i) / 64;
         FLOAT color[4] = {value, 0, 0, 1};
         const RECT around[] = {{0, 0, 32, 32}};
         switch (i % 4) {
         case 0: table.pfnClearRenderTargetView(h, {&views[i]}, color); break;
         case 1: table.pfnClearView(h, D3D10DDI_HT_RENDERTARGETVIEW, &views[i], color, nullptr, 0); break;
         case 2: table.pfnClearView(h, D3D10DDI_HT_RENDERTARGETVIEW, &views[i], color, around, 1); break;
         case 3: table.pfnClearDepthStencilView(h, {&views[i]}, D3D10_DDI_CLEAR_DEPTH, value, 0); break;
         }
      };
      int no = 0;
      CHECK(!escapes(no, [&] { for (unsigned i = 0; i + 1 < COUNT; ++i) clear(i); }));
      CHECK(!setErrorCalls && dev.pendingClears.size() == COUNT - 1 && dev.pendingClears.full() && !dev.cmdHasWork && !seen.passes);
      /* There is no more room. They happen now, or the device is gone. */
      no = memory ? -1 : 0;
      CHECK(!escapes(no, [&] { clear(COUNT - 1); }));
      if (memory) {
         CHECK(!setErrorCalls && dev.pendingClears.size() == 1 && seen.passes == COUNT - 1);
         flush_pending_clears(&dev, nullptr);
         CHECK(!setErrorCalls && dev.pendingClears.empty() && seen.passes == COUNT);
         for (unsigned i = 0; i < COUNT; ++i) {
            const bool depth = i % 4 == 3; const float value = float(i) / 64;
            CHECK(seen.view[i] == (VkImageView)resources[i].storage.image && seen.depth[i] == depth &&
                  (depth ? seen.value[i].depthStencil.depth : seen.value[i].color.float32[0]) == value);
         }
      } else {
         CHECK(setErrorCalls && lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && !seen.passes);
      }
      for (auto &res : resources) res.storage = {};
      for (auto &view : views) for (auto &entry : view.cache) entry = {};
      dev.pendingClears.clear();
      completedValue = dev.recordingSeq(); retire(&dev, true); cmd_destroy(&dev);
   }

   /* A descriptor pool which cannot be noted goes again. */
   {
      Adapter adapter; Device dev; memory_device(dev, adapter);
      int no = 0; VkDescriptorSet set = handle<VkDescriptorSet>(1);
      CHECK(!escapes(no, [&] { set = descriptor_set_alloc(&dev, 0); }));
      CHECK(!set && setErrorCalls == 1 && lastError == E_OUTOFMEMORY && SUCCEEDED(dev.lost) && dev.framePools.empty() && nothing_left());
      dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
         *out = handle<VkDescriptorSet>(300); return VK_SUCCESS;
      };
      CHECK(descriptor_set_alloc(&dev, 0) == handle<VkDescriptorSet>(300) && setErrorCalls == 1 && dev.framePools.size() == 1 && alive.pools == 1);
      cmd_destroy(&dev);
      CHECK(nothing_left());
   }

   /* So does a command buffer which Vulkan has no memory to begin. */
   {
      Adapter adapter; Device dev; memory_device(dev, adapter);
      dev.vk.BeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo *) VKAPI_CALL { return VK_ERROR_OUT_OF_HOST_MEMORY; };
      int no = 0; bool began = true;
      CHECK(!escapes(no, [&] { began = cmd_begin(&dev); }));
      CHECK(!began && !dev.cmd && setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && dev.freeCommands.empty());
      cmd_destroy(&dev);
   }
   std::printf("PASS: %u allocations fail once while buffers, textures and their views are made: no exception, one error, nothing left, and then it works; "
               "%u clears wait without any (CPU control)\n", failures, unsigned(PendingClears::ROOM));
}

static void recording_and_frame_boundaries()
{
   Adapter adapter;
   reset(); Device dev; init_device(dev, &adapter);
   static unsigned reads;
   reads = 0;
   dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *value) VKAPI_CALL {
      ++reads; *value = completedValue; return VK_SUCCESS;
   };
   dev.barrierDedup = true;
   CHECK(!sequence_done(&dev, 1) && sequence_done(&dev, 0) && reads == 0);
   command_barrier(&dev);
   CHECK(barriers == 1);
   command_barrier(&dev);
   CHECK(barriers == 1);
   CHECK(cmd_begin(&dev));
   command_barrier(&dev);
   CHECK(barriers == 2);
   ImageStorage img; img.image = handle<VkImage>(730); img.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   image_use(&dev, img, false);
   CHECK(barriers == 3);
   command_barrier(&dev);
   command_barrier(&dev);
   CHECK(barriers == 4);
   image_use(&dev, img, true); // Already in GENERAL, no Vulkan work since the last barrier.
   CHECK(!dev.workSinceBarrier && img.writeSerial > dev.barrierSerial);
   barrier_for_read(&dev, img.writeSerial);
   CHECK(barriers == 5 && dev.barrierSerial == img.writeSerial);
   command_barrier(&dev);
   CHECK(barriers == 5);
   CHECK(flush(&dev, false) == S_OK);
   completedValue = 1;
   const unsigned before = reads;
   CHECK(sequence_done(&dev, 1) && sequence_done(&dev, 1) && reads == before + 1);
   CHECK(!sequence_done(&dev, 2) && reads == before + 1);
   cmd_destroy(&dev);
   // Each generated mip consumes the previous blit. No layout transition
   // intervenes on this ready image, so every level must re-arm the work bit.
   reset(); Device mips; init_device(mips, &adapter);
   Resource texture; texture.dev = &mips; texture.kind = ResKind::Image;
   texture.width = texture.height = 8; texture.depth = texture.arraySize = 1; texture.mips = 4;
   texture.storage.image = handle<VkImage>(731); texture.storage.layoutReady = true;
   View srv; srv.res = &texture; srv.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
   srv.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 4, 0, 1};
   static Device *recording;
   static UINT blits;
   recording = &mips; blits = 0;
   mips.vk.CmdBlitImage = [](VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout,
                             UINT count, const VkImageBlit *region, VkFilter) VKAPI_CALL {
      CHECK(count == 1 && recording->workSinceBarrier && region->srcSubresource.mipLevel == blits);
      CHECK(region->dstSubresource.mipLevel == blits + 1 && barriers == blits + 2);
      ++blits;
   };
   D3D10DDI_DEVICEFUNCS table{}; resource_fill_table(&table);
   table.pfnGenMips({&mips}, {&srv});
   barrier_for_read(&mips, texture.storage.writeSerial);
   CHECK(blits == 3 && barriers == 5);
   cmd_destroy(&mips);
   // The per-device fallback emits full dependencies even for an idle pair.
   reset(); Device fallback; init_device(fallback, &adapter);
   fallback.barrierDedup = false;
   command_barrier(&fallback); command_barrier(&fallback);
   CHECK(barriers == 2 && fallback.barrierSerial == fallback.writeSerial);
   cmd_destroy(&fallback);
#ifndef TGD3D_CPU_SYNC_CONTROL
   for (unsigned latency = 1; latency <= 4; ++latency) {
      reset(); Device frames; init_device(frames, &adapter);
      frames.presentLatency = latency;
      for (unsigned frame = 1; frame <= 9; ++frame) {
         for (unsigned i = 0; i < 3; ++i) {
            CHECK(cmd_begin(&frames));
            CHECK(flush(&frames, false) == S_OK);
         }
         CHECK(flush_present(&frames) == S_OK);
         CHECK(frames.submitted == frame * 3);
         CHECK(completedValue == (frame > latency ? (frame - latency) * 3 : 0));
      }
      cmd_destroy(&frames);
   }
   reset(); Device capped; init_device(capped, &adapter);
   for (unsigned i = 1; i <= 10; ++i) {
      CHECK(cmd_begin(&capped) && flush(&capped, true) == S_OK);
      CHECK(completedValue == (i > 8 ? i - 8 : 0));
   }
   cmd_destroy(&capped);
#endif
}

static void incomplete_fence_keeps_resources()
{
   Adapter adapter;
   for (VkResult result : {VK_TIMEOUT, VK_ERROR_DEVICE_LOST}) {
      reset(); Device dev; init_device(dev, &adapter);
      CHECK(cmd_begin(&dev)); CHECK(SUCCEEDED(flush(&dev, false)));
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      if (result == VK_ERROR_DEVICE_LOST) {
         dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
            if (cpuWaits) return VK_ERROR_DEVICE_LOST;
            *out = completedValue; return VK_SUCCESS;
         };
      }
      dev.vk.WaitSemaphores = result == VK_TIMEOUT ?
         +[](VkDevice, const VkSemaphoreWaitInfo *, uint64_t timeout) VKAPI_CALL -> VkResult {
            CHECK(timeout == UINT64_C(1000000000)); ++cpuWaits; return VK_TIMEOUT;
         } : +[](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) VKAPI_CALL -> VkResult {
            ++cpuWaits; return VK_ERROR_DEVICE_LOST;
         };
      CHECK(wait_sequence(&dev, 1, TGD3D_WAIT_DESTROY) == D3DDDIERR_DEVICEREMOVED);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(cpuWaits == (result == VK_TIMEOUT ? 30u : 1u));
      CHECK(!completedValue && !cpuSignals && !viewsDestroyed);
      CHECK(dev.submittedCommands.size() == 1 && dev.deferred.size() == 1);
      const unsigned previous = cpuWaits;
      CHECK(FAILED(wait_sequence(&dev, 1, TGD3D_WAIT_READBACK)) && cpuWaits == previous);
      CHECK(setErrorCalls == 1);
   }
   std::puts("PASS: timeout and device loss never complete or retire in-flight resources");
}

static void removed_fence_never_completes()
{
   Adapter adapter;
   for (unsigned mode = 0; mode < 3; ++mode) {
      reset(); Device dev; init_device(dev, &adapter);
      CHECK(cmd_begin(&dev));
      if (mode) CHECK(flush(&dev, false) == S_OK);
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      if (mode == 2) {
         dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) VKAPI_CALL -> VkResult {
            ++cpuWaits; completedValue = UINT64_MAX; return VK_SUCCESS;
         };
      } else {
         completedValue = UINT64_MAX;
      }
      const HRESULT hr = mode == 0 ? flush(&dev, false) :
         wait_sequence(&dev, 1, TGD3D_WAIT_READBACK);
      CHECK(hr == D3DDDIERR_DEVICEREMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(dev.submitted == 1 && submissions == 1 && !viewsDestroyed && !cpuSignals);
      CHECK(dev.submittedCommands.size() == 1 && dev.deferred.size() == 1);
      CHECK(cpuWaits == (mode == 2 ? 1u : 0u));
      retire(&dev);
      CHECK(!sequence_done(&dev, 1) && dev.completed() == 0);
      CHECK(flush(&dev, false) == hr && !viewsDestroyed && setErrorCalls == 1);
   }
   std::puts("PASS: all-ones render fence, including successful wait, never retires in-flight resources");
}

static unsigned completionReads, completionFailureRead;
static VkResult clearViewFailure;

static void completion_failure_propagates()
{
   Adapter adapter;
   auto hook_counter = [](Device &dev) {
      dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
         if (++completionReads >= completionFailureRead)
            return VK_ERROR_DEVICE_LOST;
         *out = completedValue;
         return VK_SUCCESS;
      };
   };
   auto verify_quiescent = [](Device &dev, HRESULT hr, unsigned reads) {
      retire(&dev);
      CHECK(!sequence_done(&dev, 1) && dev.completed() == 0);
      CHECK(flush(&dev, false) == hr);
      CHECK(wait_sequence(&dev, 1, TGD3D_WAIT_MODE_CHANGE) == hr);
      CHECK(completionReads == reads && setErrorCalls == 1 && !viewsDestroyed);
   };

   /* Active submission through flush(false): bidirectional GPU fence bridge
    * completes before retirement's completion sample reports device loss. */
   {
      reset(); Device dev; init_device(dev, &adapter);
      CHECK(cmd_begin(&dev));
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      completionReads = 0; completionFailureRead = 1;
      hook_counter(dev);
      const HRESULT hr = flush(&dev, false);
      CHECK(hr == D3DDDIERR_DEVICEREMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(dev.submitted == 1 && submissions == 1 && completionReads == 1);
#ifndef TGD3D_CPU_SYNC_CONTROL
      CHECK(dev.gated == 1 && events == std::vector<unsigned>({1, 2, 3}));
#endif
      CHECK(!cpuWaits && !cpuSignals && !viewsDestroyed);
      CHECK(dev.submittedCommands.size() == 1 && dev.deferred.size() == 1);
      verify_quiescent(dev, hr, 1);
   }

   constexpr unsigned overLimit = 9; // One more than the command queue limit.
   // A fresh submission crosses the limit, but the first sample already
   // covers it. A later removal must still be detected on the very first
   // read even when the previous sample would have allowed progress.
   {
      reset(); Device dev; init_device(dev, &adapter);
      for (unsigned i = 0; i + 1 < overLimit; ++i) {
         CHECK(cmd_begin(&dev) && flush(&dev, false) == S_OK);
      }
      CHECK(cmd_begin(&dev));
      completedValue = dev.submitted + 1;
      completionReads = 0; completionFailureRead = UINT_MAX;
      hook_counter(dev);
      CHECK(flush(&dev, true) == S_OK && !cpuWaits && !setErrorCalls);
      CHECK(dev.submitted == completedValue && dev.completedCache == completedValue);
#ifndef TGD3D_CPU_SYNC_CONTROL
      CHECK(completionReads == 1);
#endif
      completionReads = 0; completionFailureRead = 1;
      CHECK(flush(&dev, true) == D3DDDIERR_DEVICEREMOVED && dev.lost == D3DDDIERR_DEVICEREMOVED);
      CHECK(completionReads == 1 && !cpuWaits && setErrorCalls == 1);
      cmd_destroy(&dev);
   }

   /* Real backpressure / sync-control flush(true) with > MAX_IN_FLIGHT queued
    * submissions: test every completion-read site without duplicate SetErrorCb
    * or post-failure retirement. */
   // In both modes the samples are retirement, wait entry, wait completion
   // and final retirement. Flush reuses the first sample for backpressure.
   const unsigned flushReads = 4, waitStartRead = 3;
   D3D10DDI_DEVICEFUNCS devTable = {}; device_fill_table(&devTable);
   for (unsigned failRead = 1; failRead <= flushReads; ++failRead) {
      reset(); Device dev; init_device(dev, &adapter);
      for (unsigned s = 0; s < overLimit; ++s) {
         CHECK(cmd_begin(&dev)); CHECK(flush(&dev, false) == S_OK);
      }
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      completionReads = 0; completionFailureRead = failRead;
      hook_counter(dev);
      const HRESULT hr = flush(&dev, true);
      CHECK(hr == D3DDDIERR_DEVICEREMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(completionReads == failRead);
      CHECK(cpuWaits == (failRead >= waitStartRead ? 1u : 0u));
      CHECK(!cpuSignals && !viewsDestroyed);
      CHECK(dev.submittedCommands.size() == overLimit && dev.deferred.size() == 1);
      verify_quiescent(dev, hr, failRead);
      devTable.pfnFlush({&dev});
      CHECK(setErrorCalls == 2 && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(completionReads == failRead && !viewsDestroyed);
   }

   /* wait_sequence: seq == 0 early-return trap, initial wait sample, post-wait
    * timing sample, and retirement after an already-completed sequence. */
   for (unsigned mode = 0; mode < 4; ++mode) {
      reset(); Device dev; init_device(dev, &adapter);
      if (mode) {
         CHECK(cmd_begin(&dev)); CHECK(flush(&dev, false) == S_OK);
      }
      defer(&dev, DeferredType::ImageView, 0x500, 1);
      completionReads = 0;
      completionFailureRead = mode < 2 ? 1 : 2;
      completedValue = mode == 3 ? 1 : 0;
      hook_counter(dev);
      const HRESULT hr = wait_sequence(&dev, mode ? 1 : 0, TGD3D_WAIT_MODE_CHANGE);
      CHECK(hr == D3DDDIERR_DEVICEREMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1);
      CHECK(completionReads == completionFailureRead);
      CHECK(cpuWaits == (mode == 2 ? 1u : 0u) && !cpuSignals && !viewsDestroyed);
      CHECK(dev.submittedCommands.size() == (mode ? 1u : 0u) && dev.deferred.size() == 1);
      verify_quiescent(dev, hr, completionFailureRead);
   }

   /* Deferred clear materialization failure inside flush must set dev.lost and
    * report D3DDDIERR_DEVICEREMOVED rather than leaking OOM or S_OK. */
   for (VkResult failure : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                            VK_ERROR_UNKNOWN, VK_ERROR_DEVICE_LOST}) {
      reset(); Device dev; init_device(dev, &adapter);
      clearViewFailure = failure;
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *,
                                  const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         *out = VK_NULL_HANDLE; return clearViewFailure;
      };
      Resource target; target.dev = &dev; target.kind = ResKind::Image;
      target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
      View view; view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
      view.width = view.height = 32; view.layers = 1;
      dev.pendingClears.push_back({&view, {}, VK_IMAGE_ASPECT_COLOR_BIT});
      const HRESULT hr = flush(&dev, true);
      CHECK(hr == D3DDDIERR_DEVICEREMOVED && dev.lost == hr);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && setErrorCalls == 1 && !submissions);
   }
   std::puts("PASS: completion-read failure propagates from Flush/wait/retirement; no further wait, submission or early resource release (CPU control)");
}

static void device_error_contract()
{
   Adapter adapter;
   for (HRESULT error : {DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_RESET,
                         D3DDDIERR_DEVICEREMOVED}) {
      reset(); Device dev; init_device(dev, &adapter);
      TG_ERROR(&dev, error);
      CHECK(dev.lost == D3DDDIERR_DEVICEREMOVED && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(!cmd_begin(&dev) && flush(&dev, true) == D3DDDIERR_DEVICEREMOVED && !submissions);
   }
   reset(); Device dev; init_device(dev, &adapter);
   TG_ERROR(&dev, E_INVALIDARG);
   CHECK(lastError == E_INVALIDARG && SUCCEEDED(dev.lost));
   std::puts("PASS: device loss uses the D3D DDI code for the callback and for what is returned, and blocks new submissions");
}

/* A fifth source subresource evicts a blit view. If creating the
 * destination fails, no submission will retire it before the image. */
static void evicted_blit_view()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   dev.blitPipelineLayout = handle<VkPipelineLayout>(1);
   dev.blitVertex[0] = dev.blitFragment = handle<VkShaderEXT>(2);
   dev.blitPointSampler = handle<VkSampler>(3);
   Resource src, dst;
   for (Resource *r : {&src, &dst}) {
      r->dev = &dev;
      r->kind = ResKind::Image;
      r->format = DXGI_FORMAT_B8G8R8A8_UNORM;
      r->vkFormat = VK_FORMAT_B8G8R8A8_UNORM;
      r->width = r->height = 16;
      r->bind = D3D10_DDI_BIND_RENDER_TARGET;
   }
   src.mips = 5;
   src.storage.image = handle<VkImage>(10);
   dst.storage.image = handle<VkImage>(11);
   CHECK(reserve_deferred(&dev, 5)); // Four cached views and the source image.
   for (UINT i = 0; i < 4; ++i)
      src.storage.blitViews[i] = {handle<VkImageView>(20 + i), src.vkFormat, i, 0, true};
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *,
                                VkImageView *out) VKAPI_CALL {
      if (info->image == handle<VkImage>(11)) return VK_ERROR_OUT_OF_HOST_MEMORY;
      CHECK(info->image == handle<VkImage>(10) && info->subresourceRange.baseMipLevel == 4);
      *out = handle<VkImageView>(24);
      return VK_SUCCESS;
   };
   const RECT pixel = {0, 0, 1, 1};
   CHECK(blit_bgra_targets(&dev, &dst, 0, pixel, &src, 4, pixel) == E_OUTOFMEMORY);
   CHECK(dev.deferred.size() == 1 && !src.storage.lastUse && !src.storage.cachedViews);
   storage_destroy(&dev, src.storage, false);
   CHECK(events == std::vector<unsigned>({4, 4, 4, 4, 4, 5}) && dev.deferred.empty() && !dev.deferredReserved);
   std::puts("PASS: an evicted blit view precedes its image after destination allocation fails");
}

static void rotated_views()
{
   evicted_blit_view();
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Resource a, b; a.dev = b.dev = &dev;
   a.kind = b.kind = ResKind::Image;
   a.storage.image = handle<VkImage>(10); b.storage.image = handle<VkImage>(11);
   a.storage.memory = handle<VkDeviceMemory>(20); b.storage.memory = handle<VkDeviceMemory>(21);
   a.storage.lastUse = b.storage.lastUse = 0;
   View va, vb; va.res = &a; vb.res = &b;
   va.cache[0] = {a.storage.image, handle<VkImageView>(30), false};
   vb.cache[0] = {a.storage.image, handle<VkImageView>(31), false};
   a.storage.cachedViews = 3; // With one that `vb` gave up since.
   va.handle = 7; va.handleImage = vb.handleImage = a.storage.image; vb.handle = 8;
   dev.views = {&va, &vb};
   defer(&dev, DeferredType::ImageView, 32, 0, a.storage.image);
   DXGI1_1_DDI_BASE_FUNCTIONS table = {}; dxgi_fill_table(&table, true);
   DXGI_DDI_HRESOURCE resources[2] = {(DXGI_DDI_HRESOURCE)&a, (DXGI_DDI_HRESOURCE)&b};
   DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES rotate = {};
   rotate.hDevice = (DXGI_DDI_HDEVICE)&dev; rotate.Resources = 2; rotate.pResources = resources;
   CHECK(SUCCEEDED(table.pfnRotateResourceIdentities(&rotate)));
   CHECK(b.storage.image == handle<VkImage>(10));
   storage_destroy(&dev, b.storage, true);
   CHECK(events == std::vector<unsigned>({4,4,4,5,6}) && dev.deferred.empty());
   CHECK(!va.cache[0].view && !vb.cache[0].view);
   CHECK(!va.handle && !vb.handle); // The next image may have the same address.
   events.clear();
   a.storage.lastUse = 2;
   va.cache[0] = {a.storage.image, handle<VkImageView>(33), false}; a.storage.cachedViews = 1;
   storage_destroy(&dev, a.storage, false);
   CHECK(events.empty() && dev.deferred.size() == 3);
   completedValue = 1; retire(&dev); CHECK(events.empty());
   completedValue = 2; retire(&dev);
   CHECK(events == std::vector<unsigned>({4,5,6}) && dev.deferred.empty());
   std::puts("PASS: rotated cached/deferred views die before their image and memory");
}

/* The clears which have to be recorded before buffers change places can lose
 * the device, and it may have been lost before. Then every buffer keeps its
 * storage, with its owner at the runtime, and nobody hears of a success. */
static void lost_rotation_contract()
{
   static std::vector<HANDLE> released;
   static VkResult failure;
   const auto runtime = [](unsigned i) { return handle<HANDLE>(0x200 + i); };
   const struct { HRESULT before; VkResult commands, view; UINT count; } cases[] = {
      {S_OK, VK_SUCCESS, VK_SUCCESS, 3}, {S_OK, VK_SUCCESS, VK_SUCCESS, 1},
      {DXGI_ERROR_DEVICE_RESET, VK_SUCCESS, VK_SUCCESS, 3}, {D3DDDIERR_DEVICEREMOVED, VK_SUCCESS, VK_SUCCESS, 1},
      {DXGI_ERROR_DEVICE_REMOVED, VK_SUCCESS, VK_SUCCESS, 0}, {S_OK, VK_ERROR_OUT_OF_HOST_MEMORY, VK_SUCCESS, 3},
      {S_OK, VK_SUCCESS, VK_ERROR_OUT_OF_HOST_MEMORY, 3}, {S_OK, VK_SUCCESS, VK_ERROR_OUT_OF_DEVICE_MEMORY, 2},
      {S_OK, VK_SUCCESS, VK_ERROR_UNKNOWN, 3}, {S_OK, VK_SUCCESS, VK_ERROR_DEVICE_LOST, 3},
   };
   for (const auto &c : cases) for (const bool rendering : {false, true}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      dev.nvk = true; dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION; dev.pagingQueue = 0x40; dev.pagingFence = 0x41;
      dev.kt.pfnAllocateCb = [](HANDLE, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
         a->pAllocationInfo2->hAllocation = 0x60 + UINT(uintptr_t(a->hResource)); return S_OK;
      };
      dev.kt.pfnMakeResidentCb = [](HANDLE, D3DDDI_MAKERESIDENT *a) APIENTRY -> HRESULT { a->PagingFenceValue = 0; return S_OK; };
      dev.kt.pfnDeallocateCb = [](HANDLE, const D3DDDICB_DEALLOCATE *a) APIENTRY -> HRESULT { released.push_back(a->hResource); return S_OK; };
      const D3D10DDI_MIPINFO mip = {64, 32, 1, 64, 32, 1};
      D3D10DDIARG_CREATERESOURCE desc = {};
      desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
      desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT; desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
      Resource buffers[3]; View views[3]; DXGI_DDI_HRESOURCE resources[3];
      for (unsigned i = 0; i < 3; ++i) {
         Resource &r = buffers[i]; r.dev = &dev; r.kind = ResKind::Image; r.hRT.handle = runtime(i); r.width = 64; r.height = 32;
         CHECK(runtime_shared_create(&dev, &desc, r.hRT, &r.storage.runtime, &r.pitch) == S_OK);
         r.storage.image = handle<VkImage>(700 + i); r.storage.layoutReady = true;
         View &v = views[i]; v.dev = &dev; v.res = &r; v.type = ViewType::RTV; v.width = 64; v.height = 32; v.layers = 1;
         resources[i] = (DXGI_DDI_HRESOURCE)&r;
      }
      failure = c.commands;
      dev.vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out) VKAPI_CALL {
         *out = failure ? VK_NULL_HANDLE : handle<VkCommandBuffer>(0x100); return failure;
      };
      if (rendering && !failure) { // A pass is open, in a recording which has begun.
         CHECK(cmd_begin(&dev)); dev.rendering = true;
      }
      static VkResult view; view = c.view;
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         *out = view ? VK_NULL_HANDLE : (VkImageView)info->image; return view;
      };
      static unsigned cleared; cleared = 0;
      dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
         CHECK(info->pColorAttachments->imageView == handle<VkImageView>(701)); ++cleared; // Where it was when it was cleared.
      };
      dev.pendingClears.push_back({&views[1], {}, VK_IMAGE_ASPECT_COLOR_BIT});
      dev.lost = c.before; dev.dirty = 0;
      DXGI1_1_DDI_BASE_FUNCTIONS table = {}; dxgi_fill_table(&table, true);
      DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES rotate = {};
      rotate.hDevice = (DXGI_DDI_HDEVICE)&dev; rotate.Resources = c.count; rotate.pResources = resources;
      const bool lost = FAILED(c.before) || c.commands || c.view, moved = !lost && c.count > 1;
      const HRESULT hr = table.pfnRotateResourceIdentities(&rotate);
      CHECK(lost ? hr == dev.lost && FAILED(hr) : hr == S_OK && SUCCEEDED(dev.lost));
      if (FAILED(c.before)) CHECK(hr == c.before && !setErrorCalls && dev.pendingClears.size() == 1 && dev.rendering == rendering);
      else CHECK(setErrorCalls == unsigned(lost) && (!lost || lastError == D3DDDIERR_DEVICEREMOVED));
      CHECK(cleared == unsigned(moved) && !submissions && !cpuWaits);
      // Only a recording which had begun before shows what the call itself makes dirty: a new one needs all.
      if (FAILED(c.before) || (rendering && !c.commands)) CHECK(((dev.dirty & DIRTY_GRAPHICS_UAVS) != 0) == moved);
      const uint32_t order[] = {moved ? (0 + 1) % c.count : 0u, moved ? (1 + 1) % c.count : 1u, moved && c.count == 3 ? 0u : 2u};
      for (unsigned i = 0; i < 3; ++i)
         CHECK(buffers[i].storage.image == handle<VkImage>(700 + order[i]) && buffers[i].hRT.handle == runtime(i) &&
               runtime_allocation(buffers[i].storage.runtime) == 0x260 + order[i]);
      released.clear(); // Through the buffer which has it now.
      for (Resource &r : buffers) { CHECK(runtime_destroy(r.storage.runtime) == S_OK); r.storage.runtime = nullptr; }
      CHECK(released == std::vector<HANDLE>({runtime(0), runtime(1), runtime(2)}));
      dev.rendering = false; dev.pendingClears.clear();
   }
   std::puts("PASS: buffers of a chain change places after what was recorded for them, or not at all if the device is lost before or by that (CPU control)");
}

/* Textures and views come and go while a game draws. In whatever order that
 * happens, a Vulkan view has to outlive the commands which use it and to go
 * before its image. The end of something must not disturb the open render pass
 * or a clear which waits, unless that is about the same. */
static struct Lifetimes {
   struct Used { uint64_t image, until; }; // The last submission with a command which uses it.
   Device *dev; uint64_t created; unsigned draws; bool pass;
   std::map<uint64_t, uint64_t> images;
   std::map<uint64_t, Used> views;
   uint32_t handles[NVK_TGD3D_MAX_HANDLES];
   void use(uint64_t view)
   {
      CHECK(views.count(view) && images.count(views[view].image));
      views[view].until = images[views[view].image] = dev->recordingSeq();
   }
} lifetimes;

static void view_lifetime_contract()
{
   unsigned passes = 0, clears = 0, atOnce = 0, later = 0, foreign = 0;
   for (uint32_t run = 1; run <= 24; ++run) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      lifetimes = {}; lifetimes.dev = &dev;
      adapter.vk.caps.memory.memoryTypeCount = 1;
      adapter.vk.vk.GetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat, VkFormatProperties *out) VKAPI_CALL { *out = {~0u, ~0u, ~0u}; };
      dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
      auto &binding = dev.vk.Binding; binding.owner = dev.vkdev;
      binding.set_handles = [](VkCommandBuffer, uint32_t first, uint32_t count, const uint32_t *handles) VKAPI_CALL { std::copy_n(handles, count, lifetimes.handles + first); };
      binding.set_constant_buffers = [](VkCommandBuffer, uint32_t, uint32_t, const nvk_tgd3d_constant_buffer *) VKAPI_CALL {};
      binding.get_sampler_handle = [](VkSampler) VKAPI_CALL { return 1u << 20; };
      binding.get_image_handle = [](VkImageView v) VKAPI_CALL { return uint32_t(uintptr_t(v)); };
      binding.get_texel_buffer_handle = [](VkBufferView v) VKAPI_CALL { return uint32_t(uintptr_t(v)); };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL { *out = handle<VkSampler>(5); return VK_SUCCESS; };
      dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
         *out = handle<VkImage>(++lifetimes.created); lifetimes.images[lifetimes.created] = 0; return VK_SUCCESS;
      };
      dev.vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *out) VKAPI_CALL { *out = {16384, 4096, 1}; };
      dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL { *out = handle<VkDeviceMemory>(6); return VK_SUCCESS; };
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         CHECK(lifetimes.images.count((uint64_t)info->image));
         *out = handle<VkImageView>(++lifetimes.created); lifetimes.views[lifetimes.created] = {(uint64_t)info->image, 0}; return VK_SUCCESS;
      };
      dev.vk.DestroyImageView = [](VkDevice, VkImageView view, const VkAllocationCallbacks *) VKAPI_CALL {
         const auto found = lifetimes.views.find((uint64_t)view);
         CHECK(found != lifetimes.views.end() && found->second.until <= completedValue && lifetimes.images.count(found->second.image));
         lifetimes.views.erase(found);
      };
      dev.vk.DestroyImage = [](VkDevice, VkImage image, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(lifetimes.images.count((uint64_t)image) && lifetimes.images[(uint64_t)image] <= completedValue);
         for (const auto &view : lifetimes.views) CHECK(view.second.image != (uint64_t)image);
         lifetimes.images.erase((uint64_t)image);
      };
      dev.vk.BeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo *) VKAPI_CALL { std::fill_n(lifetimes.handles, NVK_TGD3D_MAX_HANDLES, 0xbad); return VK_SUCCESS; };
      dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
         CHECK(!lifetimes.pass); lifetimes.pass = true;
         for (uint32_t i = 0; i < info->colorAttachmentCount; ++i)
            if (info->pColorAttachments[i].imageView) lifetimes.use((uint64_t)info->pColorAttachments[i].imageView);
         if (info->pDepthAttachment) lifetimes.use((uint64_t)info->pDepthAttachment->imageView);
      };
      dev.vk.CmdEndRendering = [](VkCommandBuffer) VKAPI_CALL { CHECK(lifetimes.pass); lifetimes.pass = false; };
      dev.vk.CmdDraw = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) VKAPI_CALL {
         CHECK(lifetimes.pass); ++lifetimes.draws;
         for (uint32_t slot = 0; slot < 4; ++slot)
            if (const uint32_t view = lifetimes.handles[STAGE_PS * 48 + 16 + slot]) lifetimes.use(view);
      };
      dev.framePools.push_back(handle<VkDescriptorPool>(200));
      CHECK(device_layouts_create(&dev) == S_OK && dev.directSrvs == 32);
      D3D10DDI_DEVICEFUNCS table = {}; draw_fill_table(&table); state_fill_table(&table); shader_fill_table(&table); resource_fill_table(&table);
      DXGI1_1_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_table(&dxgi, true);
      Shader vs, ps; vs.dev = ps.dev = &dev; vs.stage = STAGE_VS; ps.stage = STAGE_PS;
      vs.variants.push_back({0, handle<VkShaderEXT>(600)}); ps.variants.push_back({0, handle<VkShaderEXT>(601)});
      ps.srvMask[0] = 15; ps.srvKind[0] = ps.srvKind[1] = 5; ps.srvKind[2] = ps.srvKind[3] = 6; // Texture2D and Texture2DArray
      vs.srvs_known(); ps.srvs_known();
      table.pfnVsSetShader({&dev}, {&vs}); table.pfnPsSetShader({&dev}, {&ps});
      const D3D10_DDI_VIEWPORT viewport{0, 0, 32, 32, 0, 1}; table.pfnSetViewports({&dev}, 1, 0, &viewport);

      struct AView { alignas(View) BYTE bytes[sizeof(View)]; View *get() { return reinterpret_cast<View *>(bytes); } };
      struct Texture {
         alignas(Resource) BYTE bytes[sizeof(Resource)];
         bool depth; std::vector<std::unique_ptr<AView>> views;
         Resource *get() { return reinterpret_cast<Resource *>(bytes); }
      };
      std::vector<std::unique_ptr<Texture>> textures;
      uint32_t seed = run;
      const auto pick = [&](size_t n) { seed = seed * 1103515245 + 12345; return (seed >> 16) % uint32_t(n); };
      const auto create = [&] {
         auto t = std::make_unique<Texture>(); t->depth = !pick(4);
         const D3D10DDI_MIPINFO mip{32, 32, 1, 32, 32, 1};
         D3D10DDIARG_CREATERESOURCE d = {}; d.pMipInfoList = &mip; d.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
         d.BindFlags = t->depth ? UINT(D3D10_DDI_BIND_DEPTH_STENCIL) : UINT(D3D10_DDI_BIND_SHADER_RESOURCE | D3D10_DDI_BIND_RENDER_TARGET);
         d.Format = t->depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
         d.SampleDesc.Count = 1; d.MipLevels = 1; d.ArraySize = 2;
         table.pfnCreateResource({&dev}, &d, {t->bytes}, {}); CHECK(!setErrorCalls && t->get()->storage.image);
         textures.push_back(std::move(t));
      };
      const auto create_view = [&](Texture &t) {
         auto v = std::make_unique<AView>();
         const auto fill = [&](auto d) {
            d.hDrvResource = {t.bytes}; d.Format = t.depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
            d.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; return d;
         };
         if (t.depth) {
            auto d = fill(D3D10DDIARG_CREATEDEPTHSTENCILVIEW{}); d.Tex2D = {0, pick(2), 1};
            table.pfnCreateDepthStencilView({&dev}, &d, {v->bytes}, {});
         } else if (pick(2)) {
            auto d = fill(D3D10DDIARG_CREATERENDERTARGETVIEW{}); d.Tex2D = {0, pick(2), 1};
            table.pfnCreateRenderTargetView({&dev}, &d, {v->bytes}, {});
         } else {
            auto d = fill(D3D10DDIARG_CREATESHADERRESOURCEVIEW{}); d.Tex2D = {0, 0, 1, 2};
            table.pfnCreateShaderResourceView({&dev}, &d, {v->bytes}, {});
         }
         CHECK(!setErrorCalls && v->get()->res == t.get()); t.views.push_back(std::move(v));
      };
      const auto waiting = [&](const View *view) {
         for (const PendingClear &clear : dev.pendingClears) if (clear.view == view) return true;
         return false;
      };
      const auto idle = [&](const Resource &res) { return res.storage.lastUse <= completedValue; };
      const auto destroy_view = [&](Texture &t, size_t n) {
         View *view = t.views[n]->get(); const ViewType type = view->type;
         const bool target = view == dev.dsv || std::count(std::begin(dev.rtv), std::end(dev.rtv), view);
         const bool pass = lifetimes.pass, clear = waiting(view); const size_t clears = dev.pendingClears.size();
         const std::vector<View::Entry> entries(std::begin(view->cache), std::end(view->cache));
         const uint64_t image = (uint64_t)t.get()->storage.image;
         if (type == ViewType::SRV) table.pfnDestroyShaderResourceView({&dev}, {view});
         else if (type == ViewType::RTV) table.pfnDestroyRenderTargetView({&dev}, {view});
         else table.pfnDestroyDepthStencilView({&dev}, {view});
         CHECK(lifetimes.pass == (pass && !target) && dev.pendingClears.size() == (clear ? 0 : clears));
         CHECK(dev.dsv != view && !std::count(std::begin(dev.rtv), std::end(dev.rtv), view));
         for (const auto &stage : dev.stage) CHECK(!std::count(std::begin(stage.srv), std::end(stage.srv), view));
         passes += lifetimes.pass; ::events.clear();
         for (const auto &entry : entries) {
            if (!entry.view) continue;
            const bool own = (uint64_t)entry.image == image, gone = !lifetimes.views.count((uint64_t)entry.view);
            CHECK(!own || gone == idle(*t.get()));
            atOnce += gone; later += !gone; foreign += !own;
         }
         t.views.erase(t.views.begin() + n);
      };
      const auto destroy = [&](size_t n) {
         Texture &t = *textures[n];
         while (!t.views.empty()) destroy_view(t, pick(t.views.size()));
         const bool pass = lifetimes.pass, done = idle(*t.get()); const size_t clears = dev.pendingClears.size();
         const uint64_t image = (uint64_t)t.get()->storage.image;
         table.pfnDestroyResource({&dev}, {t.bytes});
         CHECK(lifetimes.pass == pass && dev.pendingClears.size() == clears && lifetimes.images.count(image) == !done);
         textures.erase(textures.begin() + n);
      };
      const auto submit = [&] { if (dev.cmdHasWork || !dev.pendingClears.empty()) CHECK(flush(&dev, false) == S_OK && !lifetimes.pass); };
      const auto complete = [&](uint64_t value) { completedValue = value; if (pick(2)) retire(&dev); };
      for (unsigned step = 0; step < 4000; ++step) {
         const uint32_t kind = pick(32);
         Texture *t = textures.empty() ? nullptr : textures[pick(textures.size())].get();
         View *view = t && !t->views.empty() ? t->views[pick(t->views.size())]->get() : nullptr;
         if (!t || (kind < 2 && textures.size() < 12)) create();
         else if (kind < 5) { if (t->views.size() < 5) create_view(*t); }
         else if (kind < 9) {
            /* Also where no shader looks, and with nothing around it. */
            D3D10DDI_HSHADERRESOURCEVIEW slots[3]{}; const UINT count = 1 + pick(3), at = pick(count), first = pick(8) ? pick(5) : pick(D3D_SRV_SLOTS - 2);
            slots[at] = {view};
            const auto set = pick(8) ? table.pfnPsSetShaderResources : table.pfnVsSetShaderResources;
            if (view && view->type == ViewType::SRV) { set({&dev}, first, count, slots); CHECK(dev.stage[set == table.pfnPsSetShaderResources ? STAGE_PS : STAGE_VS].srv[first + at] == view); }
         } else if (kind == 9) { const D3D10DDI_HSHADERRESOURCEVIEW none[D3D_SRV_SLOTS]{}; table.pfnPsSetShaderResources({&dev}, 0, pick(2) ? 5 : D3D_SRV_SLOTS, none); }
         else if (kind < 13) {
            /* One of the two kinds of targets, the others stay. */
            D3D10DDI_HRENDERTARGETVIEW rtvs[2]{{dev.rtv[0]}, {dev.rtv[1]}}; D3D10DDI_HDEPTHSTENCILVIEW dsv{dev.dsv};
            if (view && view->type == ViewType::RTV) { rtvs[pick(2)] = {view}; if (rtvs[0].pDrvPrivate == rtvs[1].pDrvPrivate) rtvs[1] = {}; }
            else if (view && view->type == ViewType::DSV) dsv = {view};
            else if (pick(2)) dsv = {}; else rtvs[pick(2)] = {};
            table.pfnSetRenderTargets({&dev}, rtvs, 2, 6, dsv);
         } else if (kind < 22) {
            const unsigned before = lifetimes.draws; const bool any = dev.rtv[0] || dev.rtv[1] || dev.dsv;
            table.pfnDraw({&dev}, 3, 0); CHECK(lifetimes.draws == before + any && lifetimes.pass == any);
         } else if (kind < 24) {
            FLOAT color[4]{1, 1, 1, 1};
            if (view && view->type == ViewType::RTV) table.pfnClearRenderTargetView({&dev}, {view}, color);
            else if (view && view->type == ViewType::DSV) table.pfnClearDepthStencilView({&dev}, {view}, D3D10_DDI_CLEAR_DEPTH, 1, 0);
            clears += !dev.pendingClears.empty();
         } else if (kind == 24) submit();
         else if (kind < 27) complete(completedValue + pick(size_t(dev.submitted - completedValue) + 1));
         else if (kind == 27) {
            std::vector<DXGI_DDI_HRESOURCE> chain; // In front, as they are and with their views.
            for (auto &other : textures) if (!other->depth && chain.size() < 3) chain.push_back((DXGI_DDI_HRESOURCE)other->get());
            DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES rotate = {};
            rotate.hDevice = (DXGI_DDI_HDEVICE)&dev; rotate.Resources = UINT(chain.size()); rotate.pResources = chain.data();
            if (chain.size() > 1) CHECK(SUCCEEDED(dxgi.pfnRotateResourceIdentities(&rotate)));
         } else if (kind < 31) { if (view) destroy_view(*t, pick(t->views.size())); }
         else destroy(pick(textures.size()));
         CHECK(!setErrorCalls && SUCCEEDED(dev.lost));
         /* What the driver keeps to find things quickly has to be right. */
         size_t count = 0; std::map<uint64_t, unsigned> cached;
         for (const Resource *r = dev.resources; r; r = r->next) {
            CHECK(++count <= textures.size() && (r->previous ? r->previous->next == r : dev.resources == r));
            CHECK(std::any_of(textures.begin(), textures.end(), [&](auto &x) { return x->get() == r; }));
         }
         CHECK(count == textures.size()); count = 0;
         for (auto &x : textures) for (auto &v : x->views) { CHECK(dev.views[v->get()->index] == v->get()); ++count; }
         CHECK(count == dev.views.size());
         for (const auto &stage : dev.stage) CHECK(std::all_of(stage.srv + stage.srvEnd, std::end(stage.srv), [](const View *v) { return !v; }));
         for (const View *v : dev.views) for (const auto &entry : v->cache) if (entry.view) ++cached[(uint64_t)entry.image];
         for (auto &x : textures) CHECK(cached[(uint64_t)x->get()->storage.image] <= x->get()->storage.cachedViews);
      }
      while (!textures.empty()) destroy(pick(textures.size()));
      submit(); completedValue = dev.submitted; retire(&dev);
      CHECK(lifetimes.images.empty() && lifetimes.views.empty() && dev.views.empty() && !dev.resources && dev.deferred.empty() && !dev.deferredReserved);
      cmd_destroy(&dev);
   }
   CHECK(passes > 2000 && clears > 500 && atOnce > 500 && later > 2000 && foreign > 500);
   std::puts("PASS: views outlive the commands which use them and go before their image, also after rotations, and what ends leaves the open render pass and clears of others alone (CPU control)");
}

/* Every stage has slots of its own for textures. Once a view is destroyed none
 * of them has it any more, wherever it was, and nothing else was changed. */
static void bound_views_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   decltype(table.pfnPsSetShaderResources) const set[] = {table.pfnVsSetShaderResources, table.pfnHsSetShaderResources, table.pfnDsSetShaderResources,
                                                         table.pfnGsSetShaderResources, table.pfnPsSetShaderResources, table.pfnCsSetShaderResources};
   constexpr Stage stages[] = {STAGE_VS, STAGE_HS, STAGE_DS, STAGE_GS, STAGE_PS, STAGE_CS};
   Resource image; image.dev = &dev; image.kind = ResKind::Image;
   alignas(View) BYTE storage[2][sizeof(View)];
   for (unsigned i = 0; i < std::size(set); ++i) {
      View *views[2];
      for (unsigned v = 0; v < 2; ++v) {
         views[v] = new (storage[v]) View; views[v]->dev = &dev; views[v]->res = &image; views[v]->type = ViewType::SRV;
         views[v]->index = v; dev.views.push_back(views[v]);
      }
      auto &slots = dev.stage[stages[i]].srv;
      std::vector<View *> expected(D3D_SRV_SLOTS);
      const auto bind = [&](UINT start, UINT count, std::initializer_list<View *> list) {
         std::vector<D3D10DDI_HSHADERRESOURCEVIEW> handles(D3D_SRV_SLOTS + 2);
         std::transform(list.begin(), list.end(), handles.begin(), [](View *v) { return D3D10DDI_HSHADERRESOURCEVIEW{v}; });
         set[i]({&dev}, start, count, handles.data());
         return std::equal(expected.begin(), expected.end(), slots);
      };
      const auto failed = [&] { const bool once = setErrorCalls == 1 && lastError == E_INVALIDARG; setErrorCalls = 0; return once; };
      CHECK(bind(0, D3D_SRV_SLOTS, {}) && bind(D3D_SRV_SLOTS, 0, {}) && !setErrorCalls); // The runtime clears all when it begins.
      expected[3] = views[0]; CHECK(bind(3, 1, {views[0]}));
      expected[0] = views[1]; CHECK(bind(0, 3, {views[1]}));
      expected[9] = views[0]; CHECK(bind(9, 100, {views[0]}));
      expected[126] = views[0]; CHECK(bind(126, 2, {views[0]}));
      expected[127] = views[1]; CHECK(bind(127, 1, {views[1]}));
      CHECK(bind(D3D_SRV_SLOTS, 1, {}) && failed() && bind(127, 2, {}) && failed() && bind(1, D3D_SRV_SLOTS, {}) && failed());
      CHECK(bind(UINT_MAX, 2, {}) && failed() && bind(2, UINT_MAX, {}) && failed());
      set[i]({&dev}, 0, 1, nullptr); CHECK(failed() && bind(0, 0, {}));
      View other; other.dev = &dev; other.res = &image; other.type = ViewType::RTV; // No view for shaders: none of them is bound.
      CHECK(bind(5, 2, {views[0], &other}) && failed());
      table.pfnDestroyShaderResourceView({&dev}, {views[0]});
      std::replace(expected.begin(), expected.end(), views[0], (View *)nullptr); CHECK(std::equal(expected.begin(), expected.end(), slots));
      expected[127] = nullptr; CHECK(bind(100, 28, {}));
      table.pfnDestroyShaderResourceView({&dev}, {views[1]});
      CHECK(std::count(std::begin(slots), std::end(slots), nullptr) == D3D_SRV_SLOTS && dev.views.empty() && !setErrorCalls);
   }
   /* So it is with what is written. Only the end of what the open pass renders
    * to ends it, and what comes next learns which state it has to look at. */
   const auto create = [&](ViewType type) {
      View *view = new (storage[0]) View; view->dev = &dev; view->res = &image; view->type = type;
      dev.views.push_back(view); dev.dirty = 0; dev.rendering = true;
      return view;
   };
   View others[4]; View *&target = dev.rtv[7], *&graphics = dev.graphicsUav[63], *&compute = dev.computeUav[63];
   dev.rtv[0] = &others[0]; dev.dsv = &others[1]; dev.graphicsUav[0] = &others[2]; dev.computeUav[0] = &others[3];
   Chunk chunk; chunk.live = 3; dev.cmdHasWork = true;
   for (const bool bound : {false, true}) {
      View *view = create(ViewType::RTV); if (bound) target = view;
      table.pfnDestroyRenderTargetView({&dev}, {view});
      CHECK(!target && dev.rendering == !bound && dev.dirty == (bound ? uint32_t(DIRTY_BLEND) : 0));
      view = create(ViewType::UAV); view->counter = {&chunk, 0, 4}; if (bound) graphics = compute = view;
      table.pfnDestroyUnorderedAccessView({&dev}, {view});
      CHECK(!graphics && !compute && dev.rendering && dev.dirty == (bound ? uint32_t(DIRTY_GRAPHICS_UAVS) : 0));
      CHECK(chunk.live == 2u - bound && chunk.lastUse == dev.recordingSeq());
      view = create(ViewType::DSV); if (bound) dev.dsv = view;
      table.pfnDestroyDepthStencilView({&dev}, {view});
      CHECK(dev.dsv == (bound ? nullptr : &others[1]) && dev.rendering == !bound);
      CHECK(dev.dirty == (bound ? uint32_t(DIRTY_DEPTH_STENCIL | DIRTY_BLEND) : 0));
   }
   CHECK(dev.rtv[0] == &others[0] && dev.graphicsUav[0] == &others[2] && dev.computeUav[0] == &others[3] && dev.views.empty());
   /* The runtime destroys the views before their resource. Should one be left it is bound nowhere either. */
   alignas(Resource) BYTE bytes[sizeof(Resource)]; Resource *res = new (bytes) Resource;
   res->dev = &dev; res->kind = ResKind::Image; dev.resources = res;
   View *left = create(ViewType::RTV); left->res = res; res->views = target = left;
   table.pfnDestroyResource({&dev}, {res});
   CHECK(!target && !dev.rendering && !dev.resources && dev.rtv[0] == &others[0] && !setErrorCalls);
   dev.views.clear(); left->~View();
   std::puts("PASS: views can be bound to every slot of each stage, invalid calls bind nothing, and a destroyed view is bound nowhere (CPU control)");
}

static void graphics_storage_layout()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   constexpr VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
      VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
   adapter.vk.caps.tessellationShader = true;
   adapter.vk.caps.graphicsUavStages = stages;
   adapter.vk.caps.graphicsUavSlots = D3D_UAV_SLOTS;
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *info,
                                         const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      if (layouts == SET_GRAPHICS_UAV) {
         bool seen[(2 + GRAPHICS_STAGE_COUNT) * D3D_UAV_SLOTS]{};
         CHECK(info->bindingCount == std::size(seen));
         for (UINT i = 0; i < info->bindingCount; ++i) {
            const auto &b = info->pBindings[i];
            CHECK(b.binding < std::size(seen) && !seen[b.binding] && b.descriptorCount == 1);
            seen[b.binding] = true;
            const UINT range = b.binding / D3D_UAV_SLOTS;
            CHECK(b.stageFlags == (range < 2 ? stages : graphics_stage_flag(range - 2)));
            CHECK(b.descriptorType == (range == 0 ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER :
                                       range == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE));
         }
      }
      *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
   };
   CHECK(SUCCEEDED(device_layouts_create(&dev)) && layouts == SET_GRAPHICS_UAV + 1);
   Shader shaders[GRAPHICS_STAGE_COUNT];
   for (UINT s = 0; s < GRAPHICS_STAGE_COUNT; ++s) {
      dev.stage[s].shader = &shaders[s];
      for (auto type : {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}) {
         const UINT slot = type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? 5 : 63;
         shaders[s].bindings.push_back({graphics_uav_binding(s, slot, type), slot, type, 0});
      }
   }
   dev.framePools.push_back(handle<VkDescriptorPool>(200));
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(300); return VK_SUCCESS;
   };
   dev.vk.UpdateDescriptorSets = [](VkDevice, UINT count, const VkWriteDescriptorSet *w, UINT, const VkCopyDescriptorSet *) VKAPI_CALL {
      CHECK(count == 2 + GRAPHICS_STAGE_COUNT);
      unsigned used = 0;
      for (UINT i = 0; i < count; ++i) {
         const UINT range = w[i].dstBinding / D3D_UAV_SLOTS;
         CHECK(range < 2 + GRAPHICS_STAGE_COUNT && w[i].dstBinding % D3D_UAV_SLOTS == (range < 2 ? 63u : 5u) && !(used & (1u << range)));
         used |= 1u << range;
         if (range == 0) CHECK(!*w[i].pTexelBufferView);
         else if (range == 1) CHECK(!w[i].pBufferInfo->buffer);
         else CHECK(!w[i].pImageInfo->imageView);
      }
      CHECK(used == (1u << (2 + GRAPHICS_STAGE_COUNT)) - 1); ++updates;
   };
   CHECK(bind_graphics_uavs(&dev, handle<VkCommandBuffer>(4)));
   auto *scratch = dev.shaderDescriptorData.data();
   for (auto &entry : dev.shaderDescriptorData) {
      entry.texel = handle<VkBufferView>(5);
      entry.image.imageView = handle<VkImageView>(6);
      entry.buffer.buffer = handle<VkBuffer>(7);
   }
   CHECK(bind_graphics_uavs(&dev, handle<VkCommandBuffer>(4)) && updates == 2 && dev.shaderDescriptorData.data() == scratch);
   device_layouts_destroy(&dev);
   std::puts("PASS: 448 graphics UAV layout bindings, seven unique writes for fifteen declarations in five stages, reusable null descriptor scratch (CPU control)");
}

static void state_rebind_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D10DDI_DEVICEFUNCS table = {};
   state_fill_table(&table);
   BlendState blend{};
   DepthStencilState depth{};
   RasterizerState rasterizer{};
   ElementLayout layout;
   FLOAT factor[] = {0.25f, 0.5f, 0.75f, 1.0f};
   D3D10_DDI_VIEWPORT viewports[16] = {};
   D3D10_DDI_RECT scissors[16] = {};
   viewports[0].Width = viewports[0].Height = 32;
   scissors[0].right = scissors[0].bottom = 32;
   const D3D10DDI_HDEVICE h = {&dev};
   Resource stream; stream.dev = &dev; stream.size = 4096;
   D3D10DDI_HRESOURCE streams[] = {{&stream}, {}, {&stream}};
   UINT strides[] = {16, 0, 32}, offsets[] = {0, 0, 64};
   auto bind = [&]() {
      table.pfnIaSetVertexBuffers(h, 1, 3, streams, strides, offsets);
      table.pfnIaSetIndexBuffer(h, {&stream}, DXGI_FORMAT_R16_UINT, 128);
      table.pfnSetBlendState(h, {&blend}, factor, 0x7fu);
      table.pfnSetDepthStencilState(h, {&depth}, 3);
      table.pfnSetRasterizerState(h, {&rasterizer});
      table.pfnIaSetInputLayout(h, {&layout});
      table.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      table.pfnSetViewports(h, 1, 0, viewports);
      table.pfnSetScissorRects(h, 1, 0, scissors);
   };
   bind();
   /* Rebinding must leave both clean state and a pending command-buffer or
    * meta invalidation intact. Only an actual draw consumes dirty bits. */
   for (uint32_t pending : {0u, uint32_t(DIRTY_VERTEX_BUFFERS), uint32_t(DIRTY_ALL)}) {
      dev.dirty = pending;
      bind();
      CHECK(dev.dirty == pending);
   }
   dev.dirty = 0;
   factor[2] = 0.5f;
   table.pfnSetBlendState(h, {&blend}, factor, 0x7fu);
   CHECK(dev.dirty == DIRTY_BLEND && dev.blendFactor[2] == 0.5f);
   dev.dirty = 0;
   table.pfnSetBlendState(h, {&blend}, factor, 0x3fu);
   CHECK(dev.dirty == DIRTY_BLEND && dev.sampleMask == 0x3fu);
   dev.dirty = 0;
   table.pfnSetDepthStencilState(h, {&depth}, 7);
   CHECK(dev.dirty == DIRTY_DEPTH_STENCIL && dev.stencilRef == 7);
   dev.dirty = 0;
   table.pfnSetRasterizerState(h, {});
   CHECK(dev.dirty == DIRTY_RASTERIZER && !dev.rasterizer);
   RasterizerState clipping{}; clipping.desc.ScissorEnable = TRUE;
   for (auto *state : {&clipping, &rasterizer, &clipping, (RasterizerState *)nullptr}) {
      dev.dirty = 0;
      table.pfnSetRasterizerState(h, {state});
      CHECK(dev.dirty == (DIRTY_RASTERIZER | DIRTY_SCISSORS) && dev.rasterizer == state);
   }
   dev.dirty = 0;
   table.pfnIaSetInputLayout(h, {});
   CHECK(dev.dirty == DIRTY_VERTEX_INPUT && !dev.inputLayout);
   /* Each part of a stream counts, the stride without a new input layout. */
   for (unsigned part = 0; part < 3; ++part) {
      dev.dirty = 0;
      if (part == 0) strides[2] = 48; else if (part == 1) offsets[0] = 16; else streams[1] = {&stream};
      table.pfnIaSetVertexBuffers(h, 1, 3, streams, strides, offsets);
      CHECK(dev.dirty == DIRTY_VERTEX_BUFFERS);
   }
   CHECK(dev.vb[1] == (VertexBinding{&stream, 16, 16}) && dev.vb[2] == (VertexBinding{&stream, 0, 0}) &&
         dev.vb[3] == (VertexBinding{&stream, 48, 64}) && !dev.vb[0].buffer && !dev.vb[4].buffer);
   for (unsigned part = 0; part < 3; ++part) {
      dev.dirty = 0;
      table.pfnIaSetIndexBuffer(h, {part < 2 ? &stream : nullptr}, part ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, 132);
      CHECK(dev.dirty == DIRTY_INDEX_BUFFER);
   }
   CHECK(!dev.indexBuffer);
   dev.dirty = 0;
   table.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP);
   CHECK(dev.dirty == DIRTY_TOPOLOGY && dev.topology == D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP);
   dev.dirty = 0;
   viewports[0].Width = 64;
   table.pfnSetViewports(h, 1, 0, viewports);
   CHECK(dev.dirty == DIRTY_VIEWPORTS && dev.viewports[0].Width == 64);
   table.pfnSetViewports(h, 2, 0, viewports); // each viewport has a scissor
   CHECK(dev.dirty == (DIRTY_VIEWPORTS | DIRTY_SCISSORS) && dev.viewportCount == 2);
   dev.dirty = 0;
   scissors[0].right = 64;
   table.pfnSetScissorRects(h, 1, 0, scissors);
   CHECK(dev.dirty == DIRTY_SCISSORS && dev.scissors[0].right == 64);
   /* The existing count clamp and empty bindings are part of the DDI
    * behavior, including callers with no array for an empty range. */
   table.pfnSetViewports(h, 17, 0, viewports);
   table.pfnSetScissorRects(h, 17, 0, scissors);
   CHECK(dev.viewportCount == 16 && dev.scissorCount == 16);
   dev.dirty = 0;
   table.pfnSetViewports(h, 16, 1, viewports);
   table.pfnSetScissorRects(h, 16, 1, scissors);
   CHECK(!dev.dirty);
   table.pfnSetViewports(h, 0, 16, nullptr);
   table.pfnSetScissorRects(h, 0, 16, nullptr);
   CHECK(!dev.viewportCount && !dev.scissorCount &&
         dev.dirty == (DIRTY_VIEWPORTS | DIRTY_SCISSORS));
   dev.dirty = 0;
   table.pfnSetViewports(h, 0, 0, nullptr);
   table.pfnSetScissorRects(h, 0, 0, nullptr);
   CHECK(!dev.dirty);
   /* Targets change what depends on their formats, on there being any, or on
    * planes which are read only. */
   View color, sameKind, integer, noAlpha, depthView, readOnly;
   integer.formatFlags = FMT_UINT; noAlpha.formatFlags = FMT_ALPHA_ONE;
   readOnly.dsvFlags = D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH;
   auto target = [&](View *rtv, View *dsv) {
      dev.dirty = 0; const D3D10DDI_HRENDERTARGETVIEW v{rtv};
      table.pfnSetRenderTargets(h, &v, 1, 7, {dsv}); return dev.dirty;
   };
   CHECK(target(&color, nullptr) == DIRTY_BLEND && !target(&sameKind, nullptr) && dev.rtv[0] == &sameKind);
   CHECK(target(nullptr, nullptr) == DIRTY_BLEND && target(&color, nullptr) == DIRTY_BLEND);
   CHECK(target(&integer, nullptr) == DIRTY_BLEND && target(&noAlpha, nullptr) == DIRTY_BLEND && target(&color, nullptr) == DIRTY_BLEND);
   CHECK(target(&color, &depthView) == DIRTY_BLEND && target(&color, &readOnly) == DIRTY_DEPTH_STENCIL);
   CHECK(!target(&sameKind, &readOnly) && target(&sameKind, nullptr) == (DIRTY_BLEND | DIRTY_DEPTH_STENCIL) && !dev.dsv);
   std::puts("PASS: redundant state bindings preserve clean and pending state, changed values and empty ranges invalidate correctly, "
             "and nothing which does not depend on them");
}

static void msaa_srv_binding_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   adapter.vk.caps.compute = true;
   for (auto &limit : adapter.vk.caps.maxWorkgroups) limit = 65535;
   static VkImageView expectedView;
   static unsigned descriptorWrites, draws, dispatches, imageViews;
   descriptorWrites = draws = dispatches = imageViews = 0;
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *,
                                        const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
   };
   dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *,
                                   const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
      *out = handle<VkPipelineLayout>(200); return VK_SUCCESS;
   };
   dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                   const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
      *out = handle<VkDescriptorPool>(300); return VK_SUCCESS;
   };
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(400 + descriptorSets++); return VK_SUCCESS;
   };
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                              const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
      const uintptr_t index = (uintptr_t)info->image - 800;
      CHECK(index < 4 && (info->viewType == VK_IMAGE_VIEW_TYPE_2D || info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY));
      const bool arrayed = info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      CHECK(info->subresourceRange.layerCount == (arrayed ? 2u : 1u));
      *out = handle<VkImageView>(900 + index * 2 + arrayed); ++imageViews; return VK_SUCCESS;
   };
   dev.vk.UpdateDescriptorSets = [](VkDevice, UINT count, const VkWriteDescriptorSet *writes,
                                   UINT, const VkCopyDescriptorSet *) VKAPI_CALL {
      CHECK(count == 1 && writes[0].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
      CHECK(writes[0].pImageInfo && writes[0].pImageInfo->imageView == expectedView &&
            writes[0].pImageInfo->imageLayout == VK_IMAGE_LAYOUT_GENERAL);
      ++descriptorWrites;
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT n, UINT instances, UINT, UINT) VKAPI_CALL {
      CHECK(n == 3 && instances == 1); ++draws;
   };
   dev.vk.CmdDispatch = [](VkCommandBuffer, UINT x, UINT y, UINT z) VKAPI_CALL {
      CHECK(x == 1 && y == 1 && z == 1); ++dispatches;
   };
   CHECK(SUCCEEDED(device_layouts_create(&dev)));
   Shader vs, ps, cs;
   vs.dev = ps.dev = cs.dev = &dev;
   vs.stage = STAGE_VS; ps.stage = STAGE_PS; cs.stage = STAGE_CS;
   vs.variants.push_back({0, handle<VkShaderEXT>(600)});
   ps.variants.push_back({0, handle<VkShaderEXT>(601)});
   cs.variants.push_back({0, handle<VkShaderEXT>(602)});
   ps.srvMask[0] = 1;
   cs.computeSet = handle<VkDescriptorSetLayout>(700); cs.computeLayout = handle<VkPipelineLayout>(701);
   cs.bindings.push_back({0, 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 7});
   dev.stage[STAGE_VS].shader = &vs; dev.stage[STAGE_PS].shader = &ps; dev.stage[STAGE_CS].shader = &cs;
   Resource target; target.dev = &dev; target.kind = ResKind::Image;
   target.storage.image = handle<VkImage>(750); target.storage.layoutReady = true;
   View rtv; rtv.dev = &dev; rtv.res = &target; rtv.type = ViewType::RTV;
   rtv.width = rtv.height = 32; rtv.layers = 1;
   rtv.cache[0] = {target.storage.image, handle<VkImageView>(751), false};
   dev.rtv[0] = &rtv; dev.viewportCount = 1; dev.viewports[0].Width = dev.viewports[0].Height = 32;
   Resource images[4]; View views[4];
   D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
   for (UINT i = 0; i < 4; ++i) {
      Resource &image = images[i]; View &view = views[i];
      image.dev = &dev; image.kind = ResKind::Image; image.samples = VkSampleCountFlagBits(1u << i);
      image.storage.image = handle<VkImage>(800 + i); image.storage.layoutReady = true;
      view.dev = &dev; view.res = &image; view.type = ViewType::SRV;
      view.info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO}; view.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2};
      for (uint8_t kind : {5, 6, 7, 8}) {
         const bool match = i ? kind >= 7 : kind <= 6;
         expectedView = match ? handle<VkImageView>(900 + i * 2 + (kind == 6 || kind == 8)) : VK_NULL_HANDLE;
         ps.srvKind[0] = kind; cs.bindings[0].kind = kind;
         dev.stage[STAGE_PS].srv[0] = dev.stage[STAGE_CS].srv[0] = &view;
         dev.dirty = DIRTY_ALL;
         table.pfnDraw({&dev}, 3, 0);
         table.pfnDispatch({&dev}, 1, 1, 1);
         CHECK(!setErrorCalls && SUCCEEDED(dev.lost));
         if (match) CHECK(image.storage.lastUse == dev.recordingSeq());
      }
   }
   expectedView = VK_NULL_HANDLE;
   dev.stage[STAGE_PS].srv[0] = dev.stage[STAGE_CS].srv[0] = nullptr; dev.dirty = DIRTY_ALL;
   table.pfnDraw({&dev}, 3, 0); table.pfnDispatch({&dev}, 1, 1, 1);
   CHECK(draws == 17 && dispatches == 17 && descriptorWrites == 34 && imageViews == 8);
   CHECK(descriptorSets == 34 && !cpuWaits && !cpuSignals && !setErrorCalls);
   end_rendering(&dev); cmd_destroy(&dev); device_layouts_destroy(&dev);
   std::puts("PASS: graphics/compute 1/2/4/8-sample SRV snapshots, 2D/MS array shape, mismatched/null views and image lifetime references (CPU control)");
}

static void descriptor_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *info,
                                        const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      CHECK(!(info->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR));
      if (!layouts) CHECK(info->bindingCount == 42);
      *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
   };
   dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                   const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
      *out = handle<VkDescriptorPool>(200); return VK_SUCCESS;
   };
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(300 + descriptorSets++); return VK_SUCCESS;
   };
   dev.vk.UpdateDescriptorSets = [](VkDevice, uint32_t count, const VkWriteDescriptorSet *writes,
                                   uint32_t, const VkCopyDescriptorSet *) VKAPI_CALL {
      CHECK(count == 3); cbBindings.clear(); ++updates;
      for (unsigned i = 0; i < count; i++) {
         CHECK(writes[i].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
         cbBindings.push_back(writes[i].dstBinding); cbOffsets[i] = writes[i].pBufferInfo->offset;
         cbRanges[i] = writes[i].pBufferInfo->range; cbBuffers[i] = writes[i].pBufferInfo->buffer;
      }
   };
   CHECK(SUCCEEDED(device_layouts_create(&dev)) && layouts == 3);
   Shader shaders[3]; Chunk chunk; chunk.buffer = handle<VkBuffer>(500);
   Resource cb[3];
   for (unsigned i = 0; i < 3; i++) {
      shaders[i].dev = &dev; shaders[i].stage = (Stage)i;
      shaders[i].cbMask = 1 << 13; shaders[i].variants.push_back({0, handle<VkShaderEXT>(600 + i)});
      dev.stage[i].shader = &shaders[i];
      cb[i].dev = &dev; cb[i].kind = ResKind::Buffer;
      cb[i].slice = {&chunk, i * 256, 64}; cb[i].size = 64;
      const D3D10DDI_HRESOURCE binding = {&cb[i]};
      set_constant_buffers(&dev, (Stage)i, 13, 1, &binding);
   }
   Resource target; target.dev = &dev; target.kind = ResKind::Image;
   target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
   View view; view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
   view.width = view.height = 32; view.layers = 1;
   view.cache[0] = {target.storage.image, handle<VkImageView>(701), false};
   dev.rtv[0] = &view; dev.viewportCount = 1; dev.viewports[0].Width = dev.viewports[0].Height = 32;
   D3D10DDI_DEVICEFUNCS table = {}; draw_fill_table(&table);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 1 && cbBindings == std::vector<uint32_t>({13,27,41}));
   CHECK(cbOffsets[0] == 0 && cbOffsets[1] == 256 && cbOffsets[2] == 512);
   textureAllocations = 0; countTextureAllocations = true;
   table.pfnDraw({&dev}, 3, 0);
   countTextureAllocations = false;
   std::printf("Steady descriptor draw allocations: %u\n", textureAllocations);
   CHECK(updates == 1 && textureAllocations == 0);
   cb[0].slice.offset = 768; constants_changed(&dev, 0, 1 << 13);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 2 && cbOffsets[0] == 768 && cbOffsets[1] == 256 && cbOffsets[2] == 512);
   D3D11_1DDI_DEVICEFUNCS modern = {}; device_fill_table11(&modern);
   cb[0].size = cb[0].slice.size = 896;
   const D3D10DDI_HRESOURCE binding = {&cb[0]};
   UINT first = 48, constants = 16;
   modern.pfnVsSetConstantBuffers({&dev}, 13, 1, &binding, &first, &constants);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 3 && cbBuffers[0] == chunk.buffer && cbOffsets[0] == 1536 && cbRanges[0] == 128);
   first = UINT32_MAX & ~15u;
   modern.pfnVsSetConstantBuffers({&dev}, 13, 1, &binding, &first, &constants);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 4 && cbBuffers[0] == VK_NULL_HANDLE && cbRanges[0] == VK_WHOLE_SIZE);
   first = 0; constants = 0;
   modern.pfnVsSetConstantBuffers({&dev}, 13, 1, &binding, &first, &constants);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 5 && cbBuffers[0] == VK_NULL_HANDLE);
   state_fill_table(&table);
   table.pfnVsSetConstantBuffers({&dev}, 13, 1, &binding);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(updates == 6 && cbBuffers[0] == chunk.buffer && cbOffsets[0] == 768 && cbRanges[0] == 896);
   static unsigned vertexUpdates, streamUpdates;
   static std::vector<VkVertexInputBindingDescription2EXT> vertexBindings;
   static std::vector<VkVertexInputAttributeDescription2EXT> vertexAttributes;
   vertexUpdates = streamUpdates = 0;
   dev.vk.CmdSetVertexInputEXT = [](VkCommandBuffer, uint32_t count,
         const VkVertexInputBindingDescription2EXT *bindings, uint32_t attributes,
         const VkVertexInputAttributeDescription2EXT *inputs) VKAPI_CALL {
      ++vertexUpdates;
      vertexBindings.assign(bindings, bindings + count);
      vertexAttributes.assign(inputs, inputs + attributes);
   };
   dev.vk.CmdBindVertexBuffers2 = [](VkCommandBuffer, uint32_t first, uint32_t count,
         const VkBuffer *, const VkDeviceSize *, const VkDeviceSize *, const VkDeviceSize *) VKAPI_CALL {
      CHECK(first == 2 && count == 14); // the first and the last stream in use
      ++streamUpdates;
   };
   ElementLayout input = {};
   input.count = 4;
   const UINT slots[] = {7, 2, 7, 15};
   for (UINT i = 0; i < input.count; ++i) {
      auto &element = input.elements[i];
      element.InputRegister = i;
      element.InputSlot = slots[i];
      element.Format = DXGI_FORMAT_R32_FLOAT;
      element.AlignedByteOffset = i * 4;
      element.InputSlotClass = D3D10_DDI_INPUT_PER_VERTEX_DATA;
   }
   table.pfnIaSetInputLayout({&dev}, {&input});
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 1 && streamUpdates == 1 &&
         vertexBindings.size() == 3 && vertexAttributes.size() == 4);
   CHECK(vertexBindings[0].binding == 7 && vertexBindings[1].binding == 2 &&
         vertexBindings[2].binding == 15 && vertexAttributes[2].binding == 7);
   dev.dirty |= DIRTY_BLEND;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 1 && streamUpdates == 1);
   dev.dirty |= DIRTY_VERTEX_BUFFERS;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 1 && streamUpdates == 1);
   dev.dirty = DIRTY_ALL;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 2 && streamUpdates == 1);
   static unsigned indexBinds, indexedDraws;
   indexBinds = indexedDraws = 0;
   dev.vk.CmdBindIndexBuffer = [](VkCommandBuffer, VkBuffer, VkDeviceSize, VkIndexType) VKAPI_CALL { ++indexBinds; };
   dev.vk.CmdDrawIndexed = [](VkCommandBuffer, UINT, UINT, UINT, INT, UINT) VKAPI_CALL { ++indexedDraws; };
   table.pfnIaSetIndexBuffer({&dev}, {&cb[0]}, DXGI_FORMAT_R16_UINT, 0);
   table.pfnDrawIndexed({&dev}, 3, 0, 0);
   cb[0].sliceLastUse = 0; dev.dirty |= DIRTY_INDEX_BUFFER; // looked at again, but the same
   table.pfnDrawIndexed({&dev}, 3, 0, 0);
   CHECK(indexBinds == 1 && indexedDraws == 2 && cb[0].sliceLastUse == dev.recordingSeq());
   table.pfnIaSetIndexBuffer({&dev}, {&cb[0]}, DXGI_FORMAT_R32_UINT, 4);
   table.pfnDrawIndexed({&dev}, 3, 0, 0);
   CHECK(indexBinds == 2 && indexedDraws == 3);
   // A probe error in a clean shader must not be consulted as long as the
   // state selects the variants which are bound.
   shaders[0].error = E_OUTOFMEMORY;
   for (auto bit : {DIRTY_VERTEX_BUFFERS, DIRTY_RASTERIZER, DIRTY_VERTEX_INPUT, DIRTY_BLEND}) {
      const unsigned drawn = indexedDraws;
      dev.dirty |= bit;
      table.pfnDrawIndexed({&dev}, 3, 0, 0);
      CHECK(indexedDraws == drawn + 1 && !dev.dirty);
   }
   // Once it selects another one, failed evaluation keeps the dirty bit for retry.
   CHECK(!dev.vsKey && !dev.psKey);
   const unsigned drawn = indexedDraws;
   for (auto bit : {DIRTY_RASTERIZER, DIRTY_VERTEX_INPUT, DIRTY_BLEND, DIRTY_SHADERS, DIRTY_STATIC}) {
      if (bit != DIRTY_SHADERS && bit != DIRTY_STATIC) dev.vsKey = dev.psKey = 1;
      dev.dirty |= bit;
      table.pfnDrawIndexed({&dev}, 3, 0, 0);
      CHECK(indexedDraws == drawn && (dev.dirty & bit));
      dev.dirty = dev.vsKey = dev.psKey = 0;
   }
   dev.vsKey = 1; dev.dirty |= DIRTY_VERTEX_INPUT;
   shaders[0].error = S_OK;
   table.pfnDrawIndexed({&dev}, 3, 0, 0);
   CHECK(indexedDraws == drawn + 1 && !dev.dirty && !dev.vsKey);
   table.pfnIaSetInputLayout({&dev}, {});
   table.pfnDraw({&dev}, 3, 0);
   CHECK(vertexUpdates == 5 && streamUpdates == 1 &&
         vertexBindings.empty() && vertexAttributes.empty());
   static VkPrimitiveTopology emittedTopology;
   static VkBool32 emittedRestart;
   static UINT topologyWrites;
   topologyWrites=0;
   dev.vk.CmdSetPrimitiveTopology=[](VkCommandBuffer,VkPrimitiveTopology topology) VKAPI_CALL {
      emittedTopology=topology; ++topologyWrites;
   };
   dev.vk.CmdSetPrimitiveRestartEnable=[](VkCommandBuffer,VkBool32 enabled) VKAPI_CALL { emittedRestart=enabled; };
   for (auto topology : {legacy_triangle_fan,D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,legacy_triangle_fan,
                         D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST}) {
      const UINT writes=topologyWrites;
      table.pfnIaSetTopology({&dev},topology); table.pfnDraw({&dev},4,0);
      CHECK(topologyWrites==writes+1);
      CHECK(emittedTopology==(topology==legacy_triangle_fan ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN :
         topology==D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST));
      CHECK(emittedRestart==(topology==D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP));
      table.pfnIaSetTopology({&dev},topology); table.pfnDraw({&dev},4,0);
      CHECK(topologyWrites==writes+1 && vertexUpdates==5 && streamUpdates==1);
   }
   static VkLineRasterizationModeEXT lineMode;
   static UINT lineWrites,stippleWrites;
   lineWrites=stippleWrites=0;
   adapter.vk.caps.bresenhamLines=true;
   dev.vk.CmdSetLineRasterizationModeEXT=[](VkCommandBuffer,VkLineRasterizationModeEXT mode) VKAPI_CALL {
      lineMode=mode;++lineWrites;
   };
   dev.vk.CmdSetLineStippleEnableEXT=[](VkCommandBuffer,VkBool32 enabled) VKAPI_CALL {
      CHECK(!enabled);++stippleWrites;
   };
   dev.dirty|=DIRTY_STATIC;
   for(auto topology:{legacy_line_list,legacy_line_strip,D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP,
                     legacy_line_strip,legacy_triangle_fan,D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST}) {
      const UINT before=lineWrites;
      table.pfnIaSetTopology({&dev},topology);table.pfnDraw({&dev},4,0);
      const bool legacy=topology==legacy_line_list || topology==legacy_line_strip;
      CHECK(lineWrites==before+1 && stippleWrites==1);
      CHECK(lineMode==(legacy?VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT:VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT));
      CHECK(emittedRestart==(topology==D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP));
      CHECK(emittedTopology==(topology==legacy_triangle_fan?VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:
         topology==legacy_line_strip || topology==D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP?
         VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:VK_PRIMITIVE_TOPOLOGY_LINE_LIST));
      table.pfnIaSetTopology({&dev},topology);table.pfnDraw({&dev},4,0);
      CHECK(lineWrites==before+1);
   }
   adapter.vk.caps.smoothLines=true;
   RasterizerState smooth{};smooth.legacySmoothLine=true;
   table.pfnSetRasterizerState({&dev},{&smooth});table.pfnIaSetTopology({&dev},legacy_line_list);
   table.pfnDraw({&dev},4,0);
   CHECK(lineMode==VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT && !emittedRestart);
   const UINT smoothWrites=lineWrites;
   table.pfnSetRasterizerState({&dev},{&smooth});table.pfnDraw({&dev},4,0);
   CHECK(lineWrites==smoothWrites);
   smooth.legacySmoothLine=false;dev.dirty|=DIRTY_RASTERIZER;table.pfnDraw({&dev},4,0);
   CHECK(lineMode==VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT && lineWrites==smoothWrites+1);
   smooth.legacySmoothLine=true;dev.dirty|=DIRTY_RASTERIZER;
   table.pfnIaSetTopology({&dev},D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST);table.pfnDraw({&dev},4,0);
   CHECK(lineMode==VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT);
   table.pfnSetRasterizerState({&dev},{});
   adapter.vk.caps.bresenhamLines=false;
   const UINT before=lineWrites;
   table.pfnIaSetTopology({&dev},D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);table.pfnDraw({&dev},4,0);
   CHECK(lineWrites==before);
   std::puts("PASS: all 42 constant-buffer slots; immutable full snapshots after one-slot changes");
   std::puts("PASS: sparse and repeated vertex slots preserve order, clean and unrelated draws skip vertex updates, full invalidation rebuilds state");
}

static unsigned scratchImages, scratchBuffers, scratchCalls;
static void descriptor_scratch_contract()
{
   for (unsigned mode = 0; mode < 3; ++mode) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      adapter.vk.caps.tessellationShader = true;
      dev.topology = D3D11_DDI_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST;
      dev.defaultSampler = handle<VkSampler>(777);
      dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                      const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
         *out = handle<VkDescriptorPool>(200); return VK_SUCCESS;
      };
      dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
         *out = handle<VkDescriptorSet>(300 + descriptorSets++); return VK_SUCCESS;
      };
      dev.vk.UpdateDescriptorSets = [](VkDevice, uint32_t count, const VkWriteDescriptorSet *writes,
                                      uint32_t, const VkCopyDescriptorSet *) VKAPI_CALL {
         ++scratchCalls;
         const bool texel = writes[0].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
         CHECK(count == (texel ? scratchBuffers : scratchImages));
         bool seen[GRAPHICS_STAGE_COUNT * SET1_STRIDE] = {};
         for (unsigned i = 0; i < count; ++i) {
            const auto &w = writes[i];
            CHECK(w.descriptorCount == 1 && w.dstArrayElement == 0);
            CHECK(w.dstBinding < GRAPHICS_STAGE_COUNT * SET1_STRIDE && !seen[w.dstBinding]);
            seen[w.dstBinding] = true;
            if (texel) {
               CHECK(w.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER);
               CHECK(w.pTexelBufferView && *w.pTexelBufferView == VK_NULL_HANDLE);
            } else if (w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) {
               CHECK(w.pImageInfo && w.pImageInfo->sampler == handle<VkSampler>(777));
            } else {
               CHECK(w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && w.pImageInfo);
               CHECK(!w.pImageInfo->imageView && w.pImageInfo->imageLayout == VK_IMAGE_LAYOUT_GENERAL);
            }
         }
      };
      Shader shaders[GRAPHICS_STAGE_COUNT];
      shaders[STAGE_HS].inputControlPoints = 3;
      for (unsigned i = 0; i < GRAPHICS_STAGE_COUNT; ++i) {
         shaders[i].dev = &dev; shaders[i].stage = (Stage)i;
         shaders[i].variants.push_back({0, handle<VkShaderEXT>(600 + i)});
         shaders[i].samplerMask = mode == 1 ? 0 : 0xffffu;
         shaders[i].usesTexelBuffers = mode != 0;
         for (unsigned w = 0; w < 4; ++w) {
            shaders[i].srvMask[w] = UINT32_MAX;
            shaders[i].srvBufferMask[w] = mode == 0 ? 0 : mode == 1 ? UINT32_MAX : 0xaaaaaaaau;
         }
         dev.stage[i].shader = &shaders[i];
      }
      scratchImages = mode == 1 ? 0 : GRAPHICS_STAGE_COUNT * (D3D_SAMPLER_SLOTS + (mode == 0 ? 128 : 64));
      scratchBuffers = mode == 0 ? 0 : GRAPHICS_STAGE_COUNT * (mode == 1 ? 128 : 64);
      Resource target; target.dev = &dev; target.kind = ResKind::Image;
      target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
      View view; view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
      view.width = view.height = 32; view.layers = 1;
      view.cache[0] = {target.storage.image, handle<VkImageView>(701), false};
      dev.rtv[0] = &view; dev.viewportCount = 1; dev.viewports[0].Width = dev.viewports[0].Height = 32;
      D3D10DDI_DEVICEFUNCS table = {}; draw_fill_table(&table);
      scratchCalls = 0;
      table.pfnDraw({&dev}, 3, 0); CHECK(SUCCEEDED(dev.lost));
      const unsigned batches = mode == 2 ? 2 : 1;
      CHECK(scratchCalls == batches);
      textureAllocations = 0; countTextureAllocations = true;
      for (unsigned repeat = 0; repeat < 8; ++repeat) {
         dev.dirty |= DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS;
         table.pfnDraw({&dev}, 3, 0);
      }
      countTextureAllocations = false;
      std::printf("Repeated dirty descriptor mode %u: %u allocations\n", mode, textureAllocations);
      CHECK(!textureAllocations && scratchCalls == batches * 9 && SUCCEEDED(dev.lost));
      CHECK(descriptorSets == batches * 9); /* still fresh GPU sets per update */
      /* Failure before first scratch allocation must not escape the DDI or
       * issue a descriptor update/draw, and must report removal. */
      std::vector<VkWriteDescriptorSet>().swap(dev.descriptorWrites);
      dev.dirty |= DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS;
      const unsigned priorCalls = scratchCalls, priorSets = descriptorSets;
      failNextNew = true; bool escaped = false;
      try { table.pfnDraw({&dev}, 3, 0); }
      catch (const std::bad_alloc &) { escaped = true; }
      failNextNew = false;
      CHECK(!escaped && FAILED(dev.lost) && scratchCalls == priorCalls && descriptorSets == priorSets);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED);
      cmd_destroy(&dev);
   }
   std::puts("PASS: bounded scratch reuse for full image, texel and mixed descriptors; payloads and new set ownership preserved; allocation failure contained (CPU control)");
}

/* The paired NVK takes textures and samplers as handles in the command buffer
 * instead of descriptor sets. The numbering is written out again here. */
static std::vector<std::pair<uint32_t, std::vector<uint32_t>>> handleWrites;
static std::vector<std::pair<uint32_t, VkDescriptorType>> indirectWrites;
static uint32_t handleBindings;
static unsigned directDraws, directViews;
static bool directViewFails;
static void direct_binding_contract()
{
   for (const bool legacy : {false, true}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      adapter.vk.caps.tessellationShader = true;
      dev.interfaceVersion = legacy ? D3D9_RUNTIME_INTERFACE : D3D11_1_DDI_INTERFACE_VERSION;
      handleWrites.clear(); indirectWrites.clear(); handleBindings = 0; directDraws = 0; directViewFails = false;
      auto &binding = dev.vk.Binding;
      binding.owner = dev.vkdev;
      binding.set_handles = [](VkCommandBuffer cmd, uint32_t first, uint32_t count, const uint32_t *handles) VKAPI_CALL {
         CHECK(cmd && count && first + count <= NVK_TGD3D_MAX_HANDLES);
         handleWrites.push_back({first, {handles, handles + count}});
      };
      static std::vector<nvk_tgd3d_constant_buffer> constantWrites; constantWrites.clear();
      binding.set_constant_buffers = [](VkCommandBuffer cmd, uint32_t set, uint32_t count, const nvk_tgd3d_constant_buffer *buffers) VKAPI_CALL {
         CHECK(cmd && set == SET_CB && count && constantWrites.empty()); // one call for a draw
         constantWrites.assign(buffers, buffers + count);
      };
      binding.get_sampler_handle = [](VkSampler s) VKAPI_CALL { return uint32_t(uintptr_t(s)) << 20; };
      binding.get_image_handle = [](VkImageView v) VKAPI_CALL { return uint32_t(uintptr_t(v)); };
      binding.get_texel_buffer_handle = [](VkBufferView v) VKAPI_CALL { return uint32_t(uintptr_t(v)); };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
         *out = handle<VkSampler>(0x55); return VK_SUCCESS;
      };
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         *out = VK_NULL_HANDLE;
         if (directViewFails) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
         const bool arrayed = info->viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY; ++directViews;
         *out = handle<VkImageView>(uintptr_t(info->image) + (arrayed ? 0x1000 : 0)); return VK_SUCCESS;
      };
      dev.vk.CreateBufferView = [](VkDevice, const VkBufferViewCreateInfo *info, const VkAllocationCallbacks *, VkBufferView *out) VKAPI_CALL {
         *out = handle<VkBufferView>(0x2000 + info->offset); return VK_SUCCESS;
      };
      static unsigned layouts; layouts = 0;
      dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *info, const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
         const auto *next = static_cast<const VkBaseInStructure *>(info->pNext);
         std::vector<bool> seen;
         for (uint32_t i = 0; i < info->bindingCount; ++i) {
            const auto &b = info->pBindings[i];
            if (b.binding >= seen.size()) seen.resize(b.binding + 1);
            CHECK(!seen[b.binding] && b.descriptorCount == 1 && b.stageFlags);
            seen[b.binding] = true;
         }
         if (layouts == SET_CB) CHECK(info->flags == VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR && !next);
         if (layouts == SET_TEX) {
            CHECK(!info->flags && next && next->sType == VK_STRUCTURE_TYPE_NVK_TGD3D_HANDLE_SET_INFO_MESA && !next->pNext);
            handleBindings = info->bindingCount;
            CHECK(seen.size() == handleBindings); // no gaps
            const uint32_t stage = handleBindings == 256 ? 64 : 48;
            for (uint32_t i = 0; i < info->bindingCount; ++i)
               CHECK(info->pBindings[i].descriptorType == (info->pBindings[i].binding % stage < 16 ?
                     VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE));
         }
         if (layouts == SET_TBUF) {
            CHECK(!info->flags && !next);
            const uint32_t direct = handleBindings == 256 ? 48 : 32;
            for (uint32_t i = 0; i < info->bindingCount; ++i)
               CHECK(info->pBindings[i].binding % 128 >= direct &&
                     info->pBindings[i].descriptorType == (info->pBindings[i].binding % 256 < 128 ?
                     VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE));
         }
         *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
      };
      dev.framePools.push_back(handle<VkDescriptorPool>(200));
      dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *out) VKAPI_CALL {
         CHECK(*info->pSetLayouts == handle<VkDescriptorSetLayout>(100 + SET_TBUF)); // the only kind of set left
         ++descriptorSets; *out = handle<VkDescriptorSet>(300); return VK_SUCCESS;
      };
      dev.vk.UpdateDescriptorSets = [](VkDevice, uint32_t count, const VkWriteDescriptorSet *writes, uint32_t, const VkCopyDescriptorSet *) VKAPI_CALL {
         indirectWrites.clear();
         for (uint32_t i = 0; i < count; ++i) indirectWrites.push_back({writes[i].dstBinding, writes[i].descriptorType});
      };
      dev.vk.CmdDraw = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) VKAPI_CALL { ++directDraws; };
      CHECK(device_layouts_create(&dev) == S_OK && handleBindings == (legacy ? 256u : 240u));
      CHECK(dev.defaultSamplerHandle == 0x55u << 20);

      const uint32_t per_stage = legacy ? 64 : 48, first = STAGE_PS * per_stage; // samplers 15..0, then the SRVs
      D3D10DDI_DEVICEFUNCS table = {}; draw_fill_table(&table); state_fill_table(&table); shader_fill_table(&table);
      Shader vs, ps, arrays;
      for (Shader *s : {&vs, &ps, &arrays}) {
         s->dev = &dev; s->stage = s == &vs ? STAGE_VS : STAGE_PS;
         s->variants.push_back({0, handle<VkShaderEXT>(600 + (s == &vs) + 2 * (s == &ps))});
      }
      vs.cbMask = 1 << 1; ps.cbMask = 1 << 0 | 1 << 3;
      ps.samplerMask = 5; ps.srvMask[0] = 1u << 0 | 1u << 1 | 1u << 9;
      ps.srvKind[0] = ps.srvKind[1] = ps.srvKind[9] = 5; // Texture2D
      arrays.srvMask[0] = 1; arrays.srvKind[0] = 6; // Texture2DArray
      for (Shader *s : {&vs, &ps, &arrays}) {
         CHECK(s->srvWords == 4 && !s->srvFlat[0]); // Right for any shader, only slower.
         s->srvs_known();
         CHECK(s->srvWords == (s != &vs) && s->srvFlat[0] == (s == &ps ? ps.srvMask[0] : 0));
      }
      Resource target, images[4]; View rtv, views[4]; Sampler sampler{&dev, handle<VkSampler>(7), 7u << 20};
      auto image = [&](Resource &res, View &view, uint32_t id, ViewType type) {
         res.dev = &dev; res.kind = ResKind::Image; res.storage.image = handle<VkImage>(id); res.storage.layoutReady = true;
         res.samples = VK_SAMPLE_COUNT_1_BIT;
         view.dev = &dev; view.res = &res; view.type = type; view.width = view.height = 32; view.layers = 1;
         view.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      };
      image(target, rtv, 0x70, ViewType::RTV);
      for (unsigned i = 0; i < 4; ++i) image(images[i], views[i], 0x80 + i, ViewType::SRV);
      images[3].samples = VK_SAMPLE_COUNT_4_BIT;
      dev.rtv[0] = &rtv; dev.viewportCount = 1; dev.viewports[0].Width = dev.viewports[0].Height = 32;
      dev.stage[STAGE_VS].shader = &vs; dev.stage[STAGE_PS].shader = &ps;
      auto draw = [&] { handleWrites.clear(); constantWrites.clear(); directDraws = 0; table.pfnDraw({&dev}, 3, 0); return directDraws == 1; };
      auto only = [&](uint32_t dirty) { return (dev.dirty & ~DIRTY_INDEX_BUFFER) == dirty; };
      auto clean = [&] { return only(0); };
      auto srv = [&](UINT slot, View *view) { D3D10DDI_HSHADERRESOURCEVIEW h{view}; table.pfnPsSetShaderResources({&dev}, slot, 1, &h); };
      auto wrote = [&](std::initializer_list<std::pair<uint32_t, std::vector<uint32_t>>> want) {
         return handleWrites == std::vector<std::pair<uint32_t, std::vector<uint32_t>>>(want);
      };
      /* Samplers 2 and 0 and SRVs 0 and 1 are neighbours, SRV 9 is not. What
       * lies between them is not known and not used. */
      D3D10DDI_HSAMPLER bound{&sampler}; table.pfnPsSetSamplers({&dev}, 2, 1, &bound);
      srv(1, &views[1]);
      CHECK(draw() && wrote({{first + 13, {7u << 20, UINT32_MAX, 0x55u << 20, 0, 0x81}}, {first + 25, {0}}}));
      CHECK(draw() && wrote({}));                                       // nothing changed
      /* Moving a color quad on the same pass only updates its rectangles,
       * including a texture change on the same draw. Track the actual
       * viewport and clamped scissor, not just the number of calls. */
      {
         const auto oldViewport = dev.vk.CmdSetViewportWithCount;
         const auto oldScissor = dev.vk.CmdSetScissorWithCount;
         const auto oldDiscard = dev.vk.CmdSetRasterizerDiscardEnable;
         static unsigned viewportCalls, scissorCalls, discards;
         static VkViewport seen;
         static VkRect2D clip;
         viewportCalls = scissorCalls = discards = 0;
         dev.vk.CmdSetViewportWithCount = [](VkCommandBuffer, uint32_t n, const VkViewport *v) VKAPI_CALL {
            CHECK(n == 1); ++viewportCalls; seen = v[0];
         };
         dev.vk.CmdSetScissorWithCount = [](VkCommandBuffer, uint32_t n, const VkRect2D *r) VKAPI_CALL {
            CHECK(n == 1); ++scissorCalls; clip = r[0];
         };
         dev.vk.CmdSetRasterizerDiscardEnable = [](VkCommandBuffer, VkBool32 discard) VKAPI_CALL {
            CHECK(!discard); ++discards;
         };
         // This test uses the ordinary draw callback with a writer available.
         uint32_t *cursor = nullptr;
         dev.gmWriter.cursor = &cursor;
         D3D10_DDI_VIEWPORT moved{3, 5, 17, 11, 0, 1};
         table.pfnSetViewports({&dev}, 1, 0, &moved);
         srv(1, &views[0]);
         CHECK(draw() && wrote({{first + 17, {0x80}}}) && clean());
         CHECK(viewportCalls == 1 && !scissorCalls && !discards);
         CHECK(seen.x == 3 && seen.y == 16 && seen.width == 17 && seen.height == -11);
         CHECK(seen.minDepth == 0 && seen.maxDepth == 1);
         // No draw or binding changes while the viewport array is empty.
         table.pfnSetViewports({&dev}, 0, 1, nullptr);
         srv(1, &views[1]);
         CHECK(!draw() && wrote({}) && viewportCalls == 1 && !scissorCalls && !discards);
         table.pfnSetViewports({&dev}, 1, 0, &moved);
         CHECK(draw() && wrote({{first + 17, {0x81}}}) && clean());
         CHECK(viewportCalls == 2 && scissorCalls == 1 && !discards);
         CHECK(!clip.offset.x && !clip.offset.y && clip.extent.width == 32 && clip.extent.height == 32);
         RasterizerState raster{}; raster.desc.ScissorEnable = TRUE;
         table.pfnSetRasterizerState({&dev}, {&raster});
         CHECK(draw() && scissorCalls == 2);
         const D3D10_DDI_RECT bounds{-5, 3, 27, 42};
         table.pfnSetScissorRects({&dev}, 1, 0, &bounds);
         CHECK(draw() && scissorCalls == 3 && clip.offset.x == 0 && clip.offset.y == 3);
         CHECK(clip.extent.width == 27 && clip.extent.height == 29);
         table.pfnSetRasterizerState({&dev}, {});
         table.pfnSetScissorRects({&dev}, 0, 1, nullptr);
         CHECK(draw() && scissorCalls == 4 && !discards);
         dev.gmWriter.cursor = nullptr;
         const D3D10_DDI_VIEWPORT restored{0, 0, 32, 32, 0, 0};
         table.pfnSetViewports({&dev}, 1, 0, &restored);
         CHECK(draw() && viewportCalls == 3 && discards == 1 && clean());
         dev.vk.CmdSetViewportWithCount = oldViewport;
         dev.vk.CmdSetScissorWithCount = oldScissor;
         dev.vk.CmdSetRasterizerDiscardEnable = oldDiscard;
      }
      // No index storage must mean no SRV reads, including lazy view creation.
      CHECK(dev.passReady && (dev.dirty & DIRTY_INDEX_BUFFER) && !dev.indexBuffer);
      srv(9, &views[2]);
      directViewFails = true;
      Resource noStorage; noStorage.dev = &dev; noStorage.kind = ResKind::Buffer; noStorage.size = 256;
      for (Resource *r : std::array<Resource *, 2>{nullptr, &noStorage}) {
         table.pfnIaSetIndexBuffer({&dev}, {r}, DXGI_FORMAT_R16_UINT, 0);
         const auto dirty = dev.dirty;
         table.pfnDrawIndexed({&dev}, 3, 0, 0);
         CHECK(!setErrorCalls && SUCCEEDED(dev.lost) && !images[2].storage.lastUse && dev.dirty == dirty && wrote({}));
      }
      table.pfnIaSetIndexBuffer({&dev}, {}, DXGI_FORMAT_R16_UINT, 0);
      directViewFails = false;
      CHECK(draw() && wrote({{first + 25, {0x82}}}));
      srv(9, nullptr); CHECK(draw() && wrote({{first + 25, {0}}}));
      srv(3, &views[2]); CHECK(clean() && draw() && wrote({}));      // no shader reads it
      srv(1, &views[1]); CHECK(clean());                                // the same view
      srv(9, &views[2]); CHECK(draw() && wrote({{first + 25, {0x82}}}));
      srv(9, &views[1]); srv(9, &views[2]); CHECK(draw() && wrote({})); // back before the draw
      srv(0, &views[0]); CHECK(draw() && wrote({{first + 16, {0x80}}}));
      srv(1, &views[3]); CHECK(draw() && wrote({{first + 17, {0}}}));  // not what the shader declares
      srv(1, &views[1]); CHECK(only(dirty_textures(STAGE_PS) | DIRTY_TEXEL_BUFFERS) && draw() && wrote({{first + 17, {0x81}}}));
      /* The same view in the same slot, but the shader wants an array. */
      constexpr uint32_t another = dirty_shader(STAGE_PS) | DIRTY_GRAPHICS_UAVS;
      auto shader = [&](Shader *s) { table.pfnPsSetShader({&dev}, {s}); };
      shader(&arrays); CHECK(only(another | dirty_textures(STAGE_PS)) && draw() && wrote({{first + 16, {0x1080}}}) && clean());
      shader(&ps); CHECK(only(another | dirty_textures(STAGE_PS)) && draw() && wrote({{first + 16, {0x80}}}));
      /* Slots which both shaders read the same way keep their handles. The
       * others get them as soon as a shader reads them. */
      Shader more, texels; more.dev = texels.dev = &dev; more.stage = texels.stage = STAGE_PS;
      more.variants.push_back({0, handle<VkShaderEXT>(604)}); texels.variants.push_back({0, handle<VkShaderEXT>(605)});
      more.samplerMask = 3; more.srvMask[0] = 7; more.srvKind[0] = more.srvKind[1] = more.srvKind[2] = 5;
      more.srvs_known(); srv(2, &views[2]); CHECK(clean());
      shader(&more); CHECK(only(another | dirty_textures(STAGE_PS)) && draw());
      CHECK(wrote({{first + 14, {0x55u << 20}}, {first + 18, {0x82}}}) && images[2].storage.lastUse == dev.recordingSeq());
      shader(&ps); CHECK(only(another) && draw() && wrote({}) && clean());
      shader(&more); CHECK(only(another) && draw() && wrote({}));
      srv(9, &views[0]); table.pfnPsSetSamplers({&dev}, 1, 1, &bound); // The next shader does not read the sampler.
      CHECK(only(dirty_textures(STAGE_PS))); shader(&ps); CHECK(draw() && wrote({{first + 25, {0x80}}}));
      shader(&more); CHECK(only(another | dirty_textures(STAGE_PS)) && draw() && wrote({{first + 14, {7u << 20}}}));
      shader(nullptr); CHECK(only(another) && draw() && wrote({})); shader(&ps); CHECK(only(another) && draw() && wrote({}));
      srv(9, &views[2]); CHECK(draw() && wrote({{first + 25, {0x82}}}));
      /* Nothing is in the slot, whichever way it is read. */
      srv(0, nullptr); CHECK(draw() && wrote({{first + 16, {0}}}));
      shader(&arrays); CHECK(only(another) && draw() && wrote({}));
      srv(0, &views[0]); CHECK(draw() && wrote({{first + 16, {0x1080}}}));
      shader(&more); CHECK(draw() && wrote({{first + 16, {0x80}}})); shader(&ps); CHECK(only(another) && draw() && wrote({}));
      /* A buffer can get other storage while no shader reads it. */
      Chunk texelChunk; Resource texelBuffer; View texelView; texelBuffer.dev = texelView.dev = &dev; texelChunk.buffer = handle<VkBuffer>(0x77);
      texelBuffer.kind = ResKind::Buffer; texelBuffer.size = 256; texelBuffer.slice = {&texelChunk, 0x100, 256}; texelView.res = &texelBuffer;
      texels.srvMask[0] = 1 << 4 | 1 << 0; texels.srvBufferMask[0] = 1 << 4; texels.srvKind[0] = 5; texels.usesTexelBuffers = true;
      texels.srvs_known(); CHECK(texels.srvWords == 1 && texels.srvFlat[0] == 1);
      srv(4, &texelView); shader(&texels); CHECK(draw() && wrote({{first + 20, {0x2100}}}) && draw() && wrote({}));
      CHECK(texelBuffer.sliceLastUse == dev.recordingSeq());
      shader(&ps); CHECK(only(another) && draw() && wrote({})); texelBuffer.slice.offset = 0x200;
      shader(&texels); CHECK(only(another | dirty_textures(STAGE_PS)) && draw() && wrote({{first + 20, {0x2200}}}));
      shader(&ps); CHECK(draw() && wrote({})); srv(4, nullptr);
      /* A view remembers its last handle, but not longer than the Vulkan view exists. */
      directViews = 0; srv(0, nullptr); draw(); srv(0, &views[0]); CHECK(draw() && wrote({{first + 16, {0x80}}}) && !directViews);
      for (unsigned i = 0; i < std::size(views[0].cache); ++i) {
         images[0].storage.image = handle<VkImage>(0x90 + i); CHECK(view_get(&views[0]) == handle<VkImageView>(0x90 + i));
      }
      CHECK(directViews == std::size(views[0].cache)); images[0].storage.image = handle<VkImage>(0x80);
      srv(0, &views[2]); srv(0, &views[0]); CHECK(draw() && wrote({}) && directViews == std::size(views[0].cache) + 1);
      /* A shader may read a target in a slot which had its handle before the
       * pass began, and which the shaders since then did not read. */
      View second; image(images[2], second, 0x82, ViewType::RTV);
      auto retarget = [&](View *v) { end_rendering(&dev); dev.rtv[0] = v; dev.dirty |= DIRTY_BLEND; };
      shader(&arrays); retarget(&second); CHECK(draw() && dev.passReady && images[2].storage.writeSerial > dev.barrierSerial);
      const uint64_t passes = dev.stats.renderPasses;
      shader(&more); CHECK(draw() && wrote({{first + 16, {0x80}}}) && !dev.passReady && dev.stats.renderPasses == passes + 1);
      CHECK(draw() && dev.stats.renderPasses == passes + 2); // Each draw waits for the one before.
      shader(&arrays); CHECK(draw() && draw() && dev.passReady && dev.stats.renderPasses == passes + 2);
      retarget(&rtv); shader(&ps); CHECK(draw() && dev.passReady);
      CHECK(!descriptorSets && !setErrorCalls);

      if (!legacy) {
         /* Slots without handles are in one set, whatever they hold. */
         ps.srvMask[1] = 1u << 8 | 1u << 9; ps.srvMask[3] = 1u << 31; ps.srvBufferMask[1] = 1u << 9;
         ps.srvKind[40] = ps.srvKind[127] = 5; ps.usesTexelBuffers = true;
         ps.srvs_known(); CHECK(ps.srvWords == 4 && ps.srvFlat[1] == 1u << 8 && ps.srvFlat[3] == 1u << 31);
         srv(40, &views[0]); CHECK(draw() && wrote({}) && descriptorSets == 1);
         const uint32_t base = STAGE_PS * 256;
         CHECK((indirectWrites == std::vector<std::pair<uint32_t, VkDescriptorType>>{
            {base + 128 + 40, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE}, {base + 41, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER},
            {base + 128 + 127, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE}}));
         CHECK(draw() && descriptorSets == 1);
         srv(0, &views[2]); CHECK(draw() && wrote({{first + 16, {0x82}}}) && descriptorSets == 1);
         srv(0, &views[0]); CHECK(draw());
         /* It only has what the shaders read, so the next one needs its own,
          * even for an empty slot. */
         more.srvMask[1] = 1u << 10; more.srvKind[42] = 5; more.srvs_known(); CHECK(more.srvWords == 2);
         shader(&more); CHECK(draw() && wrote({}) && descriptorSets == 2 && indirectWrites.size() == 1 && draw() && descriptorSets == 2);
         shader(&ps); CHECK(draw() && wrote({}) && descriptorSets == 3 && indirectWrites.size() == 3);
         shader(&more); CHECK(draw() && wrote({}) && descriptorSets == 4 && indirectWrites.size() == 1); // Not the first draw with it.
         shader(&arrays); CHECK(draw() && descriptorSets == 4); shader(&ps); CHECK(draw() && descriptorSets == 5);
         more.srvMask[1] = 0;
         ps.srvMask[1] = ps.srvMask[3] = ps.srvBufferMask[1] = 0; ps.usesTexelBuffers = false;
         for (Shader *s : {&ps, &more}) { s->srvs_known(); CHECK(s->srvWords == 1 && !s->srvFlat[1] && !s->srvFlat[3]); }
      }
      /* A new command buffer knows no handles. */
      CHECK(SUCCEEDED(flush(&dev, false)) && !dev.cmd);
      CHECK(draw() && wrote({{first + 13, {7u << 20, UINT32_MAX, 0x55u << 20, 0x80, 0x81}}, {first + 25, {0x82}}}));
      /* Constant buffers: the changed slots which a shader reads, whether
       * something else changed as well or not. */
      Chunk chunk; chunk.address = 0x10000; chunk.buffer = handle<VkBuffer>(500);
      Resource buffers[3];
      for (unsigned i = 0; i < 3; ++i) {
         buffers[i].dev = &dev; buffers[i].kind = ResKind::Buffer; buffers[i].size = 256;
         buffers[i].slice = {&chunk, 256u * i, 256};
         buffers[i].bind = D3D10_DDI_BIND_CONSTANT_BUFFER | D3D10_DDI_BIND_INDEX_BUFFER;
      }
      auto constants = [&](Stage stage, UINT slot, int i) {
         const D3D10DDI_HRESOURCE b{i < 0 ? nullptr : &buffers[i]};
         (stage == STAGE_VS ? table.pfnVsSetConstantBuffers : table.pfnPsSetConstantBuffers)({&dev}, slot, 1, &b);
      };
      auto constant = [&](Stage stage, UINT slot, int i) { // -1 reads zero
         return nvk_tgd3d_constant_buffer{i < 0 ? 0 : 0x10000 + 256u * i, i < 0 ? 0 : 256u, stage * dev.caps->cbSlots + slot};
      };
      auto recorded = [&](std::initializer_list<nvk_tgd3d_constant_buffer> want) {
         return constantWrites.size() == want.size() &&
                std::equal(want.begin(), want.end(), constantWrites.begin(), [](const auto &x, const auto &y) {
                   return x.address == y.address && x.size == y.size && x.slot == y.slot; });
      };
      CHECK(draw() && wrote({}) && recorded({}) && dev.passReady);
      constants(STAGE_PS, 3, 0); CHECK(only(dirty_constants(STAGE_PS)));
      CHECK(draw() && wrote({}) && recorded({constant(STAGE_PS, 3, 0)}) && clean() && buffers[0].sliceLastUse == dev.recordingSeq());
      constants(STAGE_VS, 1, 1); CHECK(only(dirty_constants(STAGE_VS)));
      constants(STAGE_PS, 0, 2); constants(STAGE_PS, 2, 1); // Nobody reads slot 2.
      CHECK(draw() && recorded({constant(STAGE_VS, 1, 1), constant(STAGE_PS, 0, 2)}) && clean() && draw() && recorded({}));
      constants(STAGE_PS, 3, -1); CHECK(draw() && wrote({}) && recorded({constant(STAGE_PS, 3, -1)}));
      constants(STAGE_PS, 3, 1); srv(0, &views[1]);
      CHECK(draw() && wrote({{first + 16, {0x81}}}) && recorded({constant(STAGE_PS, 3, 1)}) && clean());
      srv(0, &views[0]); CHECK(draw() && wrote({{first + 16, {0x80}}}) && recorded({}));
      if (!legacy) {
         // Keep precise lengths across descriptor reuse. Populating these
         // while the current VS is regular lets a native VS inherit them.
         auto saved = dev.vk.GmShader.upload;
         dev.vk.GmShader.upload = [](VkDevice, const tgd3d_gm20b_program *, VkShaderEXT *) VKAPI_CALL -> VkResult {
            return VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT;
         };
         const UINT word = TGD3D_GM20B_VS_LENGTHS + 1;
         constants(STAGE_VS, 1, 0);
         CHECK(draw() && wrote({{word, {16}}}));
         constants(STAGE_VS, 1, 2);
         CHECK(draw() && recorded({constant(STAGE_VS, 1, 2)}) && wrote({}));
         dev.stage[STAGE_VS].cbBytes[1] = 48;
         constants_changed(&dev, STAGE_VS, 1u << 1);
         CHECK(draw() && wrote({{word, {3}}}));
         buffers[2].size = 16;
         constants_changed(&dev, STAGE_VS, 1u << 1);
         CHECK(draw() && wrote({{word, {1}}}));
         buffers[2].size = 256;
         constants(STAGE_VS, 1, -1);
         CHECK(draw() && wrote({{word, {0}}}));
         constants(STAGE_VS, 1, 1);
         CHECK(draw() && wrote({{word, {16}}}));
         dev.vk.GmShader.upload = saved;
      }
      /* An index buffer still waits for the first indexed draw. */
      table.pfnIaSetIndexBuffer({&dev}, {&buffers[0]}, DXGI_FORMAT_R16_UINT, 0); constants(STAGE_VS, 1, 2);
      CHECK(draw() && recorded({constant(STAGE_VS, 1, 2)}) && dev.dirty == DIRTY_INDEX_BUFFER);
      /* Slots keep what they hold while a shader is bound which reads others. */
      table.pfnPsSetShader({&dev}, {&arrays}); constants(STAGE_PS, 0, 1); CHECK(draw() && recorded({}));
      table.pfnPsSetShader({&dev}, {&ps}); CHECK(draw() && recorded({constant(STAGE_PS, 0, 1)}) && draw() && recorded({}));
      /* Every stage has a mark of its own. */
      for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; ++s) {
         const auto before = dev.stage[s]; const uint32_t dirty = dev.dirty;
         Shader any; any.cbMask = 1 << 4; dev.stage[s].shader = &any; dev.dirty = 0;
         constants_changed(&dev, s, 1 << 5); CHECK(!dev.dirty);
         constants_changed(&dev, s, 1 << 4); CHECK(dev.dirty == dirty_constants(s) && !(dev.dirty & ~DIRTY_CONSTANTS));
         CHECK(!(dirty_textures(s) & ~DIRTY_TEXTURES) && !(DIRTY_CONSTANTS & DIRTY_TEXTURES));
         dev.stage[s] = before; dev.dirty = dirty;
      }
      for (UINT slot : {0, 1, 2, 3}) { constants(STAGE_VS, slot, -1); constants(STAGE_PS, slot, -1); }
      table.pfnIaSetIndexBuffer({&dev}, {}, DXGI_FORMAT_R16_UINT, 0); CHECK(draw());
      /* A slot which lost its sampler reads through the default one. */
      bound = {}; table.pfnPsSetSamplers({&dev}, 2, 1, &bound);
      CHECK(draw() && wrote({{first + 13, {0x55u << 20}}}));
      /* So does one whose sampler was destroyed while it was bound. Views and
       * images which are gone leave null handles, those with another image
       * the handle of this one. */
      alignas(Sampler) BYTE shortLived[sizeof(Sampler)];
      bound = {new (shortLived) Sampler{&dev, handle<VkSampler>(9), 9u << 20}};
      table.pfnPsSetSamplers({&dev}, 0, 1, &bound); CHECK(draw() && wrote({{first + 15, {9u << 20}}}));
      table.pfnDestroySampler({&dev}, bound); CHECK(draw() && wrote({{first + 15, {0x55u << 20}}}));
      resource_fill_table(&table);
      alignas(View) BYTE viewStorage[sizeof(View)];
      auto *other = new (viewStorage) View; image(images[2], *other, 0x82, ViewType::SRV);
      srv(1, other); CHECK(draw() && wrote({{first + 17, {0x82}}}));
      table.pfnDestroyShaderResourceView({&dev}, {other});
      CHECK(!dev.stage[STAGE_PS].srv[1] && draw() && wrote({{first + 17, {0}}}));
      srv(1, &views[1]); CHECK(draw() && wrote({{first + 17, {0x81}}}));
      DXGI1_1_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_table(&dxgi, true);
      DXGI_DDI_HRESOURCE resources[] = {(DXGI_DDI_HRESOURCE)&images[1], (DXGI_DDI_HRESOURCE)&images[2]};
      DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES rotate = {};
      rotate.hDevice = (DXGI_DDI_HDEVICE)&dev; rotate.Resources = 2; rotate.pResources = resources;
      CHECK(SUCCEEDED(dxgi.pfnRotateResourceIdentities(&rotate)));
      CHECK(draw() && wrote({{first + 17, {0x82}}, {first + 25, {0x81}}}));
      resource_unbind(&dev, &images[1]);
      CHECK(!dev.stage[STAGE_PS].srv[1] && draw() && wrote({{first + 17, {0}}}));
      /* All of this in any order. A draw finds for each slot that its shader
       * reads the handle of what is there now as the shader declares it, and
       * waits if that is also the target of the pass before. */
      {
         CHECK(SUCCEEDED(flush(&dev, false)));
         uint32_t seed = legacy ? 7 : 5, seen[NVK_TGD3D_MAX_HANDLES], reads = 0, feedback = 0, switches = 0, direct = 0;
         auto pick = [&](uint32_t n) { seed = seed * 1103515245 + 12345; return (seed >> 16) % n; };
         Shader both; both.dev = &dev; both.stage = STAGE_PS; both.variants.push_back({0, handle<VkShaderEXT>(606)});
         both.samplerMask = 0xf; both.srvMask[0] = 0x3ff; // Every slot, half of them as arrays.
         for (unsigned i = 0; i < 10; ++i) both.srvKind[i] = i & 1 ? 6 : 5;
         both.srvs_known(); CHECK(both.srvFlat[0] == 0x155);
         Shader *const shaders[]{&ps, &arrays, &more, &both, nullptr};
         Sampler samplers[2]{{&dev, handle<VkSampler>(11), 11u << 20}, {&dev, handle<VkSampler>(12), 12u << 20}};
         View *const targets[]{&rtv, &second};
         auto &stage = dev.stage[STAGE_PS];
         auto listen = [&] {
            for (const auto &[n, values] : handleWrites) std::copy(values.begin(), values.end(), seen + n);
            handleWrites.clear(); constantWrites.clear();
         };
         listen();
         for (unsigned step = 0; step < 20000; ++step) {
            const VkCommandBuffer previous = dev.cmd;
            switch (pick(12)) {
            case 0: case 1: case 2: shader(shaders[pick(5)]); ++switches; break;
            case 3: case 4: case 5: srv(pick(10), pick(5) ? &views[pick(4)] : nullptr); break;
            case 6: { D3D10DDI_HSAMPLER s{pick(3) ? &samplers[pick(2)] : nullptr}; table.pfnPsSetSamplers({&dev}, pick(4), 1, &s); break; }
            case 7: if (!pick(6)) retarget(targets[pick(2)]); break;
            case 8: if (!pick(30)) CHECK(SUCCEEDED(flush(&dev, false))); break;
            case 9: case 10: {
               const UINT slot = pick(10), n = pick(4); View *view = pick(5) ? &views[pick(4)] : nullptr;
               const size_t before = handleWrites.size();
               texture_replace(&dev, STAGE_PS, slot, view, n, pick(3) ? &samplers[pick(2)] : nullptr);
               direct += handleWrites.size() != before;
               break;
            }
            default: break;
            }
            if (!pick(3)) continue;
            if (!dev.cmd || dev.cmd != previous) std::fill(std::begin(seen), std::end(seen), UINT32_MAX);
            const Resource *target = dev.rtv[0]->res; const bool open = dev.rendering;
            bool samplesTarget = false;
            const uint64_t before = dev.stats.renderPasses;
            CHECK((table.pfnDraw({&dev}, 3, 0), true)); listen();
            for (unsigned slot = 0; stage.shader && slot < 10; ++slot) {
               if (!stage.shader->reads_srv(slot)) continue;
               const View *view = stage.srv[slot];
               const uint32_t kind = stage.shader->srvKind[slot];
               uint32_t want = 0;
               if (view && view->res->samples == VK_SAMPLE_COUNT_1_BIT)
                  want = uint32_t(uintptr_t(view->res->storage.image)) + (kind == 6 ? 0x1000 : 0);
               CHECK(seen[first + 16 + slot] == want && dev.handles[first + 16 + slot] == want); ++reads;
               if (!view) continue;
               CHECK(view->res->storage.lastUse == dev.recordingSeq());
               samplesTarget |= view->res == target;
               CHECK(view->res == target || view->res->storage.writeSerial <= dev.barrierSerial);
            }
            for (unsigned slot = 0; stage.shader && slot < 4; ++slot)
               if (stage.shader->samplerMask >> slot & 1)
                  CHECK(seen[first + 15 - slot] == (stage.sampler[slot] ? stage.sampler[slot]->handle : 0x55u << 20));
            CHECK(dev.stats.renderPasses == before + (samplesTarget || !open)); feedback += samplesTarget && open;
            CHECK(dev.passReady == !samplesTarget && FAILED(dev.lost) == false);
         }
         CHECK(reads > 20000 && feedback > 300 && switches > 2000 && direct > 500);
         for (UINT i = 0; i < 4; ++i) { D3D10DDI_HSAMPLER none{}; table.pfnPsSetSamplers({&dev}, i, 1, &none); }
         for (UINT i = 0; i < 10; ++i) srv(i, nullptr);
         retarget(&rtv);
         /* Clear the extra sampler and SRV in the command buffer too. The
          * next check expects a write when 'more' reads them again. */
         shader(&more); CHECK(draw() && dev.handles[first + 14] == (0x55u << 20) && dev.handles[first + 18] == 0);
         shader(&ps); CHECK(draw() && draw() && wrote({}));
      }
      /* Direct3D 9 binds a texture and its sampler for a shader which is bound
       * already. In a ready pass both handles are in the command buffer at
       * once and leave nothing to the draw. */
      {
         Sampler wrap{&dev, handle<VkSampler>(13), 13u << 20};
         auto id = [](const View &v) { return uint32_t(uintptr_t(v.res->storage.image)); };
         auto quiet = [&] { return clean() && draw() && wrote({}) && dev.passReady; };
         auto known = [&](UINT slot, View *v) { srv(slot, v); CHECK(draw()); srv(slot, nullptr); CHECK(draw()); };
         auto replace = [&](UINT slot, View *v, UINT n, Sampler *wanted) {
            handleWrites.clear();
            if (v) v->res->storage.lastUse = 0;
            texture_replace(&dev, STAGE_PS, slot, v, n, wanted);
            CHECK(dev.stage[STAGE_PS].srv[slot] == v && dev.stage[STAGE_PS].sampler[n] == wanted);
         };
         const uint32_t later = dirty_textures(STAGE_PS) | DIRTY_TEXEL_BUFFERS;
         known(1, &views[0]); CHECK(quiet());
         replace(1, &views[0], 2, &wrap);
         CHECK(wrote({{first + 17, {id(views[0])}}, {first + 13, {13u << 20}}}) && images[0].storage.lastUse == dev.recordingSeq() && quiet());
         replace(1, &views[0], 2, &wrap); CHECK(wrote({}) && quiet()); // Nothing is new.
         replace(1, nullptr, 2, nullptr); CHECK(wrote({{first + 17, {0}}, {first + 13, {0x55u << 20}}}) && quiet());
         replace(1, &views[0], 2, nullptr); CHECK(wrote({{first + 17, {id(views[0])}}}) && quiet());
         replace(1, &views[0], 2, &wrap); CHECK(wrote({{first + 13, {13u << 20}}}) && quiet());
         /* Slots that the shader does not read are for the next one that does. */
         replace(2, &views[1], 1, &wrap); CHECK(wrote({}) && quiet());
         shader(&more); CHECK(draw() && wrote({{first + 14, {13u << 20}}, {first + 18, {id(views[1])}}}));
         shader(&ps); CHECK(draw() && wrote({}) && clean());
         /* The command buffer has the texture as the shader declares it. */
         replace(1, nullptr, 2, &wrap); shader(&arrays); CHECK(draw());
         replace(0, &views[0], 2, &wrap); CHECK(wrote({}) && only(later) && draw() && wrote({{first + 16, {id(views[0]) + 0x1000}}}));
         replace(0, nullptr, 2, &wrap); CHECK(wrote({{first + 16, {0}}}) && quiet());
         replace(0, &views[0], 2, &wrap); CHECK(wrote({{first + 16, {id(views[0]) + 0x1000}}}) && quiet());
         shader(&ps); CHECK(draw() && wrote({{first + 16, {id(views[0])}}}));
         replace(0, nullptr, 2, &wrap); replace(0, &views[0], 2, &wrap); CHECK(wrote({{first + 16, {id(views[0])}}}) && quiet());
         shader(&arrays); CHECK(draw() && wrote({{first + 16, {id(views[0]) + 0x1000}}})); shader(&ps); known(0, &views[0]);
         /* What takes more than the handle is left to the draw. */
         replace(1, &views[3], 2, &wrap); CHECK(wrote({}) && only(later) && draw() && wrote({}) && clean()); // Never fits.
         auto &storage = images[0].storage;
         auto left = [&](auto set, auto restore) {
            set(); replace(1, &views[0], 2, nullptr);
            CHECK(only(later) && wrote({{first + 13, {0x55u << 20}}})); restore();
            CHECK(draw() && wrote({{first + 17, {id(views[0])}}}) && storage.lastUse == dev.recordingSeq());
            replace(1, nullptr, 2, &wrap); CHECK(wrote({{first + 17, {0}}, {first + 13, {13u << 20}}}) && draw());
         };
         left([&] { views[0].handle = 0; }, [] {});
         left([&] { storage.image = handle<VkImage>(0x99); }, [&] { storage.image = handle<VkImage>(0x80); });
         left([&] { storage.layoutReady = false; }, [&] { storage.layoutReady = true; });
         left([&] { storage.externalShared = true; }, [&] { storage.externalShared = false; });
         left([&] { dev.residencyChanged = true; }, [&] { dev.residencyChanged = false; });
         View depth; image(images[0], depth, id(views[0]), ViewType::DSV);
         left([&] { dev.dsv = &depth; }, [&] { dev.dsv = nullptr; });
         const uint64_t begun = dev.stats.renderPasses;
         left([&] { storage.writeSerial = dev.barrierSerial + 1; dev.writeSerial = storage.writeSerial; }, [] {});
         CHECK(dev.stats.renderPasses == begun + 1 && storage.writeSerial <= dev.barrierSerial);
         /* So is everything without a ready pass, a shader or a device. */
         auto both = [&] {
            CHECK(wrote({}) && draw() && wrote({{first + 13, {0x55u << 20}}, {first + 17, {id(views[0])}}}));
            replace(1, nullptr, 2, &wrap); CHECK(draw());
         };
         end_rendering(&dev); replace(1, &views[0], 2, nullptr); CHECK(only(later | DIRTY_BLEND) || only(later)); both();
         shader(nullptr); CHECK(draw()); replace(1, &views[0], 2, nullptr); CHECK(clean()); shader(&ps); both();
         dev.lost = DXGI_ERROR_DEVICE_REMOVED; replace(1, &views[0], 2, nullptr); CHECK(only(later) && wrote({})); dev.lost = S_OK; both();
         CHECK(SUCCEEDED(flush(&dev, false))); replace(1, &views[0], 2, nullptr); CHECK(wrote({}) && !storage.lastUse && draw());
         CHECK(dev.handles[first + 17] == id(views[0]) && dev.handles[first + 13] == 0x55u << 20 && storage.lastUse == dev.recordingSeq());
         if (!legacy) { // This slot has no handle.
            replace(40, &views[0], 2, nullptr); CHECK(wrote({}) && clean() && (dev.stage[STAGE_PS].srvDirty[1] & 1u << 8));
            srv(40, nullptr); const int sets = descriptorSets;
            ps.srvMask[1] = 1u << 8; ps.srvKind[40] = 5; ps.srvs_known(); shader(nullptr); shader(&ps); CHECK(draw() && descriptorSets == sets + 1 && quiet());
            replace(40, &views[0], 2, nullptr); CHECK(wrote({}) && only(later) && draw() && wrote({}) && descriptorSets == sets + 2 && quiet());
            CHECK(indirectWrites.size() == 1 && storage.lastUse == dev.recordingSeq());
            srv(40, nullptr); CHECK(draw()); ps.srvMask[1] = 0; ps.srvs_known(); shader(nullptr); shader(&ps); CHECK(draw());
         }
         for (UINT i = 0; i < 3; ++i) replace(i, nullptr, i, nullptr);
         CHECK(draw() && draw() && wrote({}));
      }
      /* A draw without its textures must not happen. It reports that once,
       * and the only way a draw may: the device is gone. */
      for (auto &entry : views[0].cache) entry = {};
      views[0].handle = 0; srv(9, &views[0]); directViewFails = true; CHECK(dev.passReady && !setErrorCalls);
      CHECK(!draw() && wrote({}) && setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost));
      constantWrites.clear(); directDraws = 0; dev.dirty = dirty_constants(STAGE_PS); // Nor does one follow.
      table.pfnDraw({&dev}, 3, 0); CHECK(!directDraws && constantWrites.empty());
      cmd_destroy(&dev);
   }
   std::puts("PASS: handles of 5 x (16 + 32) or 4 x (16 + 48) slots; only changed slots that shaders read are written, in ascending ranges; "
             "arrays, mismatches, empty slots, slots without handles, new command buffers, destroyed and rotated objects and failures; "
             "2 x 20000 random steps with targets that are read (CPU control)");
}

/* Every command by name, in the order of recording. */
static std::vector<std::string> commands;
template<typename F, typename Name> struct Recorded;
template<typename R, typename... A, typename Name> struct Recorded<R(VKAPI_PTR *)(A...), Name> {
   static R VKAPI_CALL call(A...) { commands.push_back(Name::name); if constexpr (!std::is_void_v<R>) return R{}; }
};
/* D3DCompile retains signature inputs the shader does not read. The
 * register numbers in the UAM program still follow the complete DDI. */
static void gm20b_signature_contract()
{
   Shader s;
   s.stage = STAGE_PS;
   tgd3d_gm20b_program p = {};
   auto entry = [](UINT r, BYTE mask) {
      D3D11_1DDIARG_SIGNATURE_ENTRY2 e = {};
      e.Register = r;
      e.Mask = mask;
      e.SystemValue = D3D10_SB_NAME_UNDEFINED;
      e.RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_FLOAT32;
      return e;
   };
   auto pos = entry(0, 15);
   pos.SystemValue = D3D10_SB_NAME_POSITION;
   s.inputs = {pos, entry(1, 3)};
   s.outputs = {entry(0, 15)};
   p.outputs = 1;
   p.output_mask[0] = 15;
   CHECK(gm_signature(s, p));   // constant PS, both signature inputs unused
   s.stage = STAGE_GS;
   CHECK(!gm_signature(s, p));
   s.stage = STAGE_PS;
   p.input_mask[1] = 3;
   CHECK(!gm_signature(s, p));  // missing declaration bit
   p.inputs = 2;
   CHECK(gm_signature(s, p));   // TEXCOORD only, ignore SV_Position
   s.inputs[0].Mask = 3;
   CHECK(!gm_signature(s, p));  // unrecognized unused system signature
   s.inputs[0] = pos;
   s.inputs.push_back(pos);
   s.inputs.back().Register = 2;
   CHECK(!gm_signature(s, p));  // a second position
   s.inputs.pop_back();
   s.inputs[1].Mask = 1;
   CHECK(!gm_signature(s, p));  // missing a live lane
   s.inputs[1] = entry(2, 3);
   CHECK(!gm_signature(s, p));  // live uv register shifted
   s.inputs[1] = entry(1, 3);
   s.inputs[0].SystemValue = D3D10_SB_NAME_IS_FRONT_FACE;
   CHECK(!gm_signature(s, p));
   s.inputs[0] = pos;
   p.inputs |= 1;
   CHECK(!gm_signature(s, p));  // declared register without mask
   p.inputs = 1;
   p.position = 1;
   p.input_mask[1] = 0;
   p.input_mask[0] = 3;
   CHECK(gm_signature(s, p));   // SV_Position.xy only, ignore TEXCOORD
   s.inputs.push_back(pos);
   s.inputs.back().Register = 2;
   CHECK(!gm_signature(s, p));  // duplicate of live position
   s.inputs.pop_back();
   s.inputs[1].RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_UINT32;
   CHECK(!gm_signature(s, p));
   s.inputs[1] = entry(1, 3);
   s.inputs.push_back(entry(1, 2));
   CHECK(!gm_signature(s, p));  // overlapping extra lanes
   s.inputs.pop_back();
   s.outputs[0].Mask = 3;
   CHECK(!gm_signature(s, p));  // output still exact
   s.outputs[0] = pos;
   s.stage = STAGE_VS;
   p.vertex = 1;
   s.inputs[0] = entry(0, 3);
   CHECK(!gm_signature(s, p));  // no exception for VS input
   s.inputs.pop_back();
   CHECK(gm_signature(s, p));
   CHECK(!gm_signature(s, p, 1)); // An explicitly floating-point input.
   s.inputs[0].RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_UINT32;
   CHECK(!gm_signature(s, p) && gm_signature(s, p, 1));
   CHECK(!gm_signature(s, p, 2) && !gm_signature(s, p, 3));
   s.inputs[0].RegisterComponentType = D3D10_SB_REGISTER_COMPONENT_SINT32;
   CHECK(gm_signature(s, p, 2) && !gm_signature(s, p, 1));
   s.inputs[0].RegisterComponentType = {};
   CHECK(gm_signature(s, p) && gm_signature(s, p, 1) && gm_signature(s, p, 2));
   CHECK(!gm_signature(s, p, 3) && !gm_signature(s, p, 4));
   CHECK(!gm_signature(s, p, UINT64_C(1) << 32));
}

/* A live writer may refer to a different allocation at each draw.
 * A rejected draw must not consume space or change an earlier packet. */
static void gm20b_draw_contract()
{
   gm20b_signature_contract();
   FrameStats spans;
   spans.draws = 2; // both stages ordinary
   spans.gm20bBound(true, false);
   spans.draws += 5;
   spans.gm20bBound(true, true);
   spans.draws += 7;
   spans.gm20bBound(false, true);
   spans.draws += 3;
   CHECK(spans.gm20bUsage() == (uint64_t(12) << 32 | 10u));
   spans.gm20bBound(false, false);
   ++spans.draws;
   CHECK(spans.gm20bUsage() == (uint64_t(12) << 32 | 10u));

   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D10DDI_DEVICEFUNCS table = {};
   draw_fill_table(&table);
   const D3D10DDI_HDEVICE h = {&dev};
   static unsigned normal, indexed;
   normal = indexed = 0;
   dev.cmd = handle<VkCommandBuffer>(0x186);
   dev.passReady = true;
   dev.dirty = DIRTY_INDEX_BUFFER;
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT, UINT, UINT, UINT) VKAPI_CALL { ++normal; };
   dev.vk.CmdDrawIndexed = [](VkCommandBuffer, UINT, UINT, UINT, INT, UINT) VKAPI_CALL { ++indexed; };
   table.pfnDraw(h, 3, 0);
   CHECK(normal == 1 && dev.stats.draws == 1 && !dev.stats.gm20bFallbacks);

   auto &api = dev.vk.Gm20bDraw;
   api.owner = dev.vkdev;
   api.draw = 0xa0050e16u;
   api.draw_indexed = 0xa0060e18u;
   api.bind = [](VkDevice, VkCommandBuffer, nvk_tgd3d_gm20b_writer *) VKAPI_CALL {};
   const auto savedDraw = table.pfnDraw;
   select_gm_draws(&dev, &table);
   CHECK(table.pfnDraw == savedDraw); // incomplete private interface
   api.prepare = [](VkCommandBuffer) VKAPI_CALL {};
   select_gm_draws(&dev, &table);
   CHECK(table.pfnDraw != savedDraw);
   uint32_t dynamic[NVK_TGD3D_GM20B_DYNAMIC_WORDS] = {};
   VkShaderStageFlags shaders = 0;
   uint32_t descriptors = 0;
   VkResult result = VK_SUCCESS;
   uint32_t a[14], b[16];
   memset(a, 0xff, sizeof(a));
   memset(b, 0xff, sizeof(b));
   uint32_t *cursor = a + 1, *bound = a + 13, *limit = cursor, *last = a;
   dev.gmWriter = {&cursor, &bound, dynamic, &shaders, &descriptors, &result, &limit, &last};
   table.pfnDraw(h, 6, 17);
   CHECK(cursor == a + 7 && limit == cursor && !last && a[0] == UINT_MAX && a[7] == UINT_MAX);
   CHECK(a[1] == api.draw && !a[2] && a[3] == 6 && a[4] == 1 && a[5] == 17 && !a[6]);
   CHECK(dev.dirty == DIRTY_INDEX_BUFFER && normal == 1 && !indexed);
   table.pfnDrawIndexed(h, 3, 1, -2); /* No index buffer. */
   CHECK(cursor == a + 7 && !indexed && dev.stats.draws == 2);
   table.pfnDrawInstanced(h, 5, 9, 4, 7);
   CHECK(a[7] == api.draw && !a[8] && a[9] == 5 && a[10] == 9);
   CHECK(a[11] == 4 && a[12] == 7 && a[13] == UINT_MAX);
   CHECK(cursor == bound && limit == bound);

   dev.dirty = 0; /* Simulate a successfully bound index buffer. */
   table.pfnDrawIndexed(h, 3, 0, 0);
   CHECK(indexed == 1 && cursor == bound && a[13] == UINT_MAX);
   /* Simulate the split in CmdDraw. Nothing in gmWriter is rebound. */
   cursor = limit = b + 1;
   bound = b + 15;
   last = b;
   table.pfnDrawIndexed(h, 9, 31, -3);
   CHECK(b[1] == api.draw_indexed && !b[2] && b[3] == 9 && b[4] == 1);
   CHECK(b[5] == 31 && b[6] == uint32_t(-3) && !b[7] && b[8] == UINT_MAX);
   CHECK(b[0] == UINT_MAX && cursor == b + 8 && cursor == limit && !last);
   table.pfnDrawIndexedInstanced(h, 12, 2, 37, -5, 19);
   CHECK(b[8] == api.draw_indexed && !b[9] && b[10] == 12 && b[11] == 2);
   CHECK(b[12] == 37 && b[13] == uint32_t(-5) && b[14] == 19 && b[15] == UINT_MAX);
   CHECK(cursor == bound && limit == cursor && dev.stats.gm20bDraws == 4);

   cursor = limit = b + 1;
   last = b;
   auto rejected = [&] {
      const unsigned before = normal;
      table.pfnDraw(h, 3, 0);
      CHECK(normal == before + 1 && cursor == b + 1 && limit == cursor && last == b);
      CHECK(b[1] == api.draw_indexed && b[14] == 19 && b[15] == UINT_MAX);
   };
   for (uint32_t &word : dynamic) {
      word = 1; rejected(); word = 0;
   }
   shaders = VK_SHADER_STAGE_VERTEX_BIT; rejected(); shaders = 0;
   descriptors = 1; rejected(); descriptors = 0;
   result = VK_ERROR_OUT_OF_HOST_MEMORY; rejected(); result = VK_SUCCESS;
   bound = cursor + 5; rejected(); bound = b + 15;
   dev.gmWriter = {};
   rejected();
   const unsigned before = dev.stats.gm20bFallbacks;
   CHECK(before == NVK_TGD3D_GM20B_DYNAMIC_WORDS + 6);
   table.pfnDraw(h, 0, 0);
   table.pfnDrawIndexedInstanced(h, 3, 0, 1, 0, 0);
   CHECK(indexed == 2 && dev.stats.gm20bFallbacks == before && dev.stats.gm20bDraws == 4);

   // A descriptor update can end the push segment. Write only into the new one.
   static uint32_t next[8], flushed;
   static uint32_t **pc, **pb, **pl, **ph, *mask;
   pc = &cursor; pb = &bound; pl = &limit; ph = &last; mask = &descriptors;
   flushed = 0;
   memset(next, 0xff, sizeof(next));
   api.prepare = [](VkCommandBuffer) VKAPI_CALL {
      ++flushed;
      *pc = *pl = next + 1;
      *pb = next + 7;
      *ph = next;
      *mask = 0;
   };
   dev.gmWriter = {&cursor, &bound, dynamic, &shaders, &descriptors, &result, &limit, &last};
   descriptors = 1;
   table.pfnDraw(h, 9, 23);
   CHECK(!descriptors && flushed == 1 && next[0] == UINT_MAX && next[7] == UINT_MAX);
   CHECK(cursor == next + 7 && limit == cursor && !last && b[1] == api.draw_indexed);
   CHECK(next[1] == api.draw && next[3] == 9 && next[5] == 23);
   CHECK(dev.stats.gm20bPrepared == 1 && dev.stats.gm20bDraws == 5);

   // Failed state emission, leftover dirty bits and insufficient space
   // after a segment change must all preserve the new buffer.
   static decltype(&result) error;
   static unsigned outcome;
   error = &result;
   api.prepare = [](VkCommandBuffer) VKAPI_CALL {
      ++flushed;
      *pc = *pl = next + 1;
      *pb = next + (outcome == 2 ? 6 : 7);
      *ph = next;
      *mask = outcome == 1;
      *error = outcome == 0 ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS;
   };
   for (outcome = 0; outcome < 3; ++outcome) {
      result = VK_SUCCESS;
      const auto calls = normal;
      const auto priorFlushes = flushed;
      cursor = limit = b + 1;
      bound = b + 15;
      last = b;
      uint32_t previous[sizeof(b) / sizeof(*b)];
      memcpy(previous, b, sizeof(b));
      memset(next, 0xff, sizeof(next));
      descriptors = 1;
      table.pfnDraw(h, 9, 23);
      CHECK(flushed == priorFlushes + 1 && bound == next + (outcome == 2 ? 6 : 7));
      CHECK(descriptors == (outcome == 1) && !memcmp(previous, b, sizeof(b)));
      CHECK(result == (outcome == 0 ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS));
      CHECK(normal == calls + 1 && cursor == next + 1 && limit == cursor && last == next);
      for (uint32_t word : next) CHECK(word == UINT32_MAX);
      CHECK(dev.stats.gm20bPrepared == 1 && dev.stats.gm20bDraws == 5);
   }
   error = nullptr;
   dev.gmWriter = {};
   pc = pb = pl = ph = nullptr;
   mask = nullptr;
   const unsigned draws = dev.stats.draws;
   dev.lost = DXGI_ERROR_DEVICE_REMOVED;
   table.pfnDraw(h, 3, 1);
   CHECK(dev.stats.draws == draws);
   dev.cmd = VK_NULL_HANDLE;
}

/* Any process asks NVK for the direct draws, for its own shaders, and for what
 * its own render passes take, and puts draws in these together, unless the
 * environment leaves one of them out. What NVK does not grant for this very
 * device is not used. */
namespace gm20b_request {
static bool asked[3], granted;
static int missing = -1; // which function NVK leaves out
static const VkDevice device = handle<VkDevice>(0x20b);

static VkResult VKAPI_CALL create(VkPhysicalDevice, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *, VkDevice *out)
{
   const VkDevice owner = granted ? device : handle<VkDevice>(0x20c);
   asked[0] = asked[1] = asked[2] = false;
   for (auto *next = static_cast<const VkBaseInStructure *>(info->pNext); next; next = next->pNext) {
      switch (int(next->sType)) {
      case int(VK_STRUCTURE_TYPE_NVK_TGD3D_GM20B_DRAW_QUERY_MESA): {
         auto *api = reinterpret_cast<const nvk_tgd3d_gm20b_draw_query *>(next)->api;
         CHECK(!asked[0] && api->version == NVK_TGD3D_GM20B_DRAW_VERSION && api->size == sizeof(*api) && !api->owner);
         asked[0] = true;
         api->owner = owner;
         api->draw = 1;
         api->draw_indexed = 2;
         api->bind = [](VkDevice, VkCommandBuffer, nvk_tgd3d_gm20b_writer *) VKAPI_CALL {};
         api->prepare = [](VkCommandBuffer) VKAPI_CALL {};
         break;
      }
      case int(VK_STRUCTURE_TYPE_NVK_TGD3D_GM20B_SHADER_QUERY_MESA): {
         auto *api = reinterpret_cast<const nvk_tgd3d_gm20b_shader_query *>(next)->api;
         CHECK(!asked[1] && api->version == NVK_TGD3D_GM20B_SHADER_VERSION && api->size == sizeof(*api) && !api->owner);
         CHECK(api->program_size == sizeof(tgd3d_gm20b_program));
         asked[1] = true;
         api->owner = owner;
         api->upload = [](VkDevice, const tgd3d_gm20b_program *, VkShaderEXT *) VKAPI_CALL -> VkResult { return VK_ERROR_UNKNOWN; };
         break;
      }
      case int(VK_STRUCTURE_TYPE_NVK_TGD3D_NATIVE_QUERY_MESA): {
         auto *api = reinterpret_cast<const nvk_tgd3d_native_query *>(next)->api;
         CHECK(!asked[2] && api->version == NVK_TGD3D_NATIVE_VERSION && api->size == sizeof(*api) && !api->owner);
         CHECK(api->macros == NVK_MME_COUNT && api->scratches == NVK_MME_NUM_SCRATCH);
         asked[2] = true;
         api->owner = missing == 7 ? handle<VkDevice>(0x20c) : owner; // of another device
         if (missing != 0) api->get_shader = [](VkShaderEXT) VKAPI_CALL -> const nvk_tgd3d_native_shader * { return nullptr; };
         if (missing != 1) api->get_target = [](VkImageView) VKAPI_CALL -> const uint32_t * { return nullptr; };
         if (missing != 2) api->get_vertex_format = [](VkDevice, VkFormat) VKAPI_CALL { return 0u; };
         if (missing != 3) api->take = [](VkCommandBuffer) VKAPI_CALL -> VkBool32 { return VK_FALSE; };
         if (missing != 4) api->reserve = [](VkCommandBuffer, uint32_t) VKAPI_CALL {};
         if (missing != 5) api->append = [](VkCommandBuffer, uint32_t *, uint32_t, uint32_t) VKAPI_CALL {};
         if (missing != 6) api->get_level = [](VkImage, uint32_t, nvk_tgd3d_native_level *) VKAPI_CALL -> VkBool32 { return VK_FALSE; };
         if (missing != 8) api->get_memory = [](VkImage, nvk_tgd3d_native_memory *) VKAPI_CALL -> VkBool32 { return VK_FALSE; };
         if (missing != 9) api->place_image = [](VkImage, uint64_t) VKAPI_CALL {};
         if (missing != 10) api->place_buffer = [](VkBuffer, uint64_t) VKAPI_CALL { return VK_ERROR_UNKNOWN; };
         if (missing != 11) api->end_address = uint64_t(1) << 38; // or there is no room for anything
         if (missing != 12) api->get_queue = [](VkQueue, nvk_tgd3d_native_queue *) VKAPI_CALL -> VkBool32 { return VK_FALSE; };
         if (missing != 13) api->prepare = [](VkQueue) VKAPI_CALL { return VK_ERROR_UNKNOWN; };
         if (missing != 14) api->get_image_target = [](VkImage, VkFormat, uint32_t, uint32_t, uint32_t *) VKAPI_CALL -> VkBool32 { return VK_FALSE; };
         break;
      }
      case int(VK_STRUCTURE_TYPE_NVK_TGD3D_BINDING_QUERY_MESA): { // The other two depend on it.
         auto *api = reinterpret_cast<const nvk_tgd3d_binding_query *>(next)->api;
         api->owner = device;
         api->set_constant_buffers = [](VkCommandBuffer, uint32_t, uint32_t, const nvk_tgd3d_constant_buffer *) VKAPI_CALL {};
         break;
      }
      default: break;
      }
   }
   *out = device;
   return VK_SUCCESS;
}

/* What a variable of the environment contains, if there is one. */
using Variable = std::optional<std::wstring>;
static Variable variable(const wchar_t *name)
{
   std::wstring value;
   for (;;) {
      SetLastError(ERROR_SUCCESS);
      const DWORD length = GetEnvironmentVariableW(name, value.data(), DWORD(value.size()) + 1);
      if (!length && GetLastError() == ERROR_ENVVAR_NOT_FOUND) return {};
      const bool complete = length <= value.size();
      value.resize(length); // If it is not, this is what it takes.
      if (complete) return value;
   }
}

/* A variable which is as it was in the end. */
class Setting {
   const wchar_t *const name;
   const Variable before;
public:
   explicit Setting(const wchar_t *n) : name(n), before(variable(n)) {}
   ~Setting() { set(before ? before->c_str() : nullptr); }
   Setting(const Setting &) = delete;
   void set(const wchar_t *value) const { CHECK(SetEnvironmentVariableW(name, value) || !value); }
};

/* What can be left out, and last what most of it depends on. */
static constexpr const wchar_t *names[] = {L"TGD3D_GM20B_DRAW", L"TGD3D_GM20B_UAM", L"TGD3D_GM20B_STATE", L"TGD3D_GM20B_BATCH",
                                           L"TGD3D_GM20B_COMMANDS", L"TGD3D_GM20B_COPIES", L"TGD3D_GM20B_MEMORY",
                                           L"TGD3D_GM20B_SUBMIT", L"TGD3D_GM20B_BLITS", L"TGD3D_DIRECT_BINDINGS"};
constexpr int NAMES = int(std::size(names)), PATHS = NAMES - 1;
struct Settings {
   const Setting all[NAMES] = {Setting(names[0]), Setting(names[1]), Setting(names[2]), Setting(names[3]), Setting(names[4]),
                               Setting(names[5]), Setting(names[6]), Setting(names[7]), Setting(names[8]), Setting(names[9])};
};

static void switches()
{
   const Settings settings;
   VulkanAdapter adapter;
   adapter.nvk = true;
   adapter.vk.GetPhysicalDeviceFeatures2 = [](VkPhysicalDevice, VkPhysicalDeviceFeatures2 *) VKAPI_CALL {};
   adapter.vk.CreateDevice = create;
   adapter.vk.GetDeviceProcAddr = [](VkDevice, const char *name) VKAPI_CALL -> PFN_vkVoidFunction {
      if (!strcmp(name, "vkGetDeviceQueue"))
         return reinterpret_cast<PFN_vkVoidFunction>(static_cast<PFN_vkGetDeviceQueue>(
            [](VkDevice, uint32_t, uint32_t, VkQueue *queue) VKAPI_CALL { *queue = VK_NULL_HANDLE; }));
      return []() VKAPI_CALL {}; // Only has to be there.
   };
   auto open = [&](VkDeviceApi &api) {
      VkDevice made = VK_NULL_HANDLE;
      VkQueue queue;
      CHECK(adapter.createDevice(&made, &api, &queue) == VK_SUCCESS && made == device);
   };
   const auto set = [&](const wchar_t *const (&value)[PATHS], const wchar_t *bindings) {
      for (int i = 0; i < PATHS; i++) settings.all[i].set(value[i]);
      settings.all[PATHS].set(bindings);
   };
   // Only of what tgd3d records itself, and NVK need not know: draws of one word, memory for the commands, copies, memory for
   // anything else, submissions, and clears in passes of their own.
   constexpr int PARTS = PATHS - 3;
   const auto parts = [](const VkDeviceApi &api) {
      return std::array<bool, PARTS>{api.NativeBatch, api.NativeCommands, api.NativeCopies, api.NativeMemory, api.NativeSubmit,
                                     api.NativeBlits};
   };
   static constexpr const wchar_t *off[] = {L"0", L"2", L"yes", L"11"};
   for (const wchar_t *on : {static_cast<const wchar_t *>(nullptr), L"", L"1"}) { // Nothing in it is like none.
      for (int without = 0; without < 1 + PATHS * 4; without++) { // Nothing, or one of them in each way.
         const wchar_t *value[PATHS] = {on, on, on, on, on, on, on, on, on};
         if (without) value[(without - 1) / 4] = off[(without - 1) % 4];
         set(value, nullptr);
         for (int match = 0; match < 2; match++) {
            granted = match != 0;
            VkDeviceApi api;
            open(api);
            for (int i = 0; i < 3; i++) CHECK(asked[i] == (value[i] == on));
            CHECK((api.Gm20bDraw.bind != nullptr) == (granted && asked[0]));
            CHECK((api.GmShader.upload != nullptr) == (granted && asked[1]));
            CHECK((api.Native.owner != nullptr) == (granted && asked[2] && asked[0])); // It writes where the draws do.
            for (int i = 0; i < PARTS; i++) CHECK(parts(api)[i] == (api.Native.owner && value[3 + i] == on));
         }
      }
   }
   granted = true;
   constexpr std::array<bool, PARTS> nothing{};
   set({}, L"0"); // No buffers for the shaders.
   VkDeviceApi unbound;
   open(unbound);
   CHECK(asked[0] && asked[1] && asked[2] && unbound.Gm20bDraw.bind && !unbound.GmShader.upload && !unbound.Native.owner && parts(unbound) == nothing);
   set({}, nullptr);
   for (missing = 0; missing < 15; missing++) {
      VkDeviceApi incomplete;
      open(incomplete);
      CHECK(asked[2] && incomplete.Gm20bDraw.bind && !incomplete.Native.owner && parts(incomplete) == nothing);
   }
   missing = -1;
   adapter.nvk = false; // Another driver is not asked.
   VkDeviceApi other;
   open(other);
   CHECK(!asked[0] && !asked[1] && !asked[2] && !other.Gm20bDraw.bind && !other.GmShader.upload && !other.Native.owner && parts(other) == nothing);
}

/* The runtime's context is also for what compute shaders do, if NVK's queue may
 * have it. That is up to another variable. */
static void contexts()
{
   const Setting setting(L"TGD3D_GM20B_CONTEXT");
   static UINT types;
   static bool destroyed;
   for (const wchar_t *value : {static_cast<const wchar_t *>(nullptr), L"", L"1", L"0", L"2", L"yes", L"11"}) {
      for (const bool nvk : {true, false}) for (const bool runtime_queue : {true, false}) {
         setting.set(value);
         Adapter adapter;
         adapter.vk.vk.GetPhysicalDeviceFeatures2 = [](VkPhysicalDevice, VkPhysicalDeviceFeatures2 *) VKAPI_CALL {};
         adapter.vk.vk.CreateDevice = [](VkPhysicalDevice, const VkDeviceCreateInfo *, const VkAllocationCallbacks *, VkDevice *) VKAPI_CALL {
            return VK_ERROR_INITIALIZATION_FAILED; };
         Device dev;
         dev.adapter = &adapter;
         dev.nvk = nvk;
         dev.interfaceVersion = D3DWDDM2_0_DDI_INTERFACE_VERSION;
         dev.createContextVirtual = [](D3D10DDI_HRTCORELAYER, D3DWDDM2_0DDICB_CREATECONTEXTVIRTUAL *args) APIENTRY -> HRESULT {
            types = args->ContextTypeFlags;
            args->hContext = handle<HANDLE>(0x400);
            return S_OK;
         };
         auto &kt = dev.kt;
         kt.pfnDestroyContextCb = [](HANDLE, const D3DDDICB_DESTROYCONTEXT *args) APIENTRY -> HRESULT {
            CHECK(args->hContext == handle<HANDLE>(0x400) && !destroyed);
            destroyed = true;
            return S_OK;
         };
         kt.pfnCreatePagingQueueCb = [](HANDLE, D3DDDICB_CREATEPAGINGQUEUE *args) APIENTRY -> HRESULT {
            static UINT64 paged;
            args->hPagingQueue = 1; args->hSyncObject = 2; args->FenceValueCPUVirtualAddress = &paged;
            return S_OK;
         };
         kt.pfnDestroyPagingQueueCb = [](HANDLE, const D3DDDI_DESTROYPAGINGQUEUE *) APIENTRY -> HRESULT { return S_OK; };
         kt.pfnAllocateCb = [](HANDLE, D3DDDICB_ALLOCATE *) APIENTRY -> HRESULT { return E_FAIL; };
         kt.pfnDeallocateCb = [](HANDLE, const D3DDDICB_DEALLOCATE *) APIENTRY -> HRESULT { return E_FAIL; };
         kt.pfnMakeResidentCb = [](HANDLE, D3DDDI_MAKERESIDENT *) APIENTRY -> HRESULT { return E_FAIL; };
         kt.pfnMapGpuVirtualAddressCb = [](HANDLE, D3DDDI_MAPGPUVIRTUALADDRESS *) APIENTRY -> HRESULT { return E_FAIL; };
         kt.pfnFreeGpuVirtualAddressCb = [](HANDLE, const D3DDDICB_FREEGPUVIRTUALADDRESS *) APIENTRY -> HRESULT { return E_FAIL; };
         kt.pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *) APIENTRY -> HRESULT { return E_FAIL; };
         kt.pfnLock2Cb = [](HANDLE, D3DDDICB_LOCK2 *) APIENTRY -> HRESULT { return E_FAIL; };
         kt.pfnUnlock2Cb = [](HANDLE, const D3DDDICB_UNLOCK2 *) APIENTRY -> HRESULT { return E_FAIL; };
         types = 0;
         destroyed = false;
         CHECK(FAILED(initialize_graphics_device(&dev, runtime_queue, true)) && !dev.vkdev);
         const std::wstring chosen = value ? value : L"";
         const bool wanted = nvk && runtime_queue && (chosen.empty() || chosen == L"1");
         CHECK(dev.shareContext == wanted && !dev.oneContext);
         CHECK(types == (D3DWDDM2_0DDI_CONTEXTTYPE_3D | D3DWDDM2_0DDI_CONTEXTTYPE_COPY | (wanted ? D3DWDDM2_0DDI_CONTEXTTYPE_COMPUTE : 0)));
         CHECK(runtime_queue_finish(&dev) == S_OK);
         runtime_device_destroy(&dev);
         CHECK(destroyed);
      }
   }
}

/* The same whatever was set for this run, and that is still there after it. */
static void contract()
{
   contexts();
   Variable outside[NAMES];
   for (int i = 0; i < NAMES; i++) outside[i] = variable(names[i]);
   {
      const Settings settings;
      const std::wstring much(1000, L'1');
      const wchar_t *const presets[] = {nullptr, L"", L"0", L"1", L"something else", much.c_str()};
      for (int first = 0; first < 6; first++) for (int step = 0; step < 3; step++) { // All alike or all different.
         const auto preset = [&](int i) { return presets[(first + i * step) % 6]; };
         for (int i = 0; i < NAMES; i++) settings.all[i].set(preset(i));
         switches();
         for (int i = 0; i < NAMES; i++) CHECK(variable(names[i]) == (preset(i) ? Variable(preset(i)) : Variable()));
      }
   }
   for (int i = 0; i < NAMES; i++) CHECK(variable(names[i]) == outside[i]);
   std::puts("PASS: direct draws, native shaders and passes are asked for unless one is switched off, and packed draws, memory of their own "
             "and copies in these, and memory for what they use; one context for the queue and the runtime; bindings, other drivers, "
             "refusals, incomplete interfaces and presets (CPU control)");
}
}

namespace command_names {
#define X(n) struct n { static constexpr const char *name = #n; };
TGD3D_VK_DEVICE_FUNCS(X)
TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
}

/* A draw with the state of the one before is a single command. After a
 * change there is as much as the change needs, and passes stay open unless
 * something has to be waited for. */
static void repeated_draw_contract()
{
   using Commands = std::vector<std::string>;
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   auto &caps = adapter.vk.caps;
   caps.geometryShader = caps.transformFeedback = true; caps.maxFeedbackBuffer = UINT_MAX;
   caps.maxFramebufferWidth = caps.maxFramebufferHeight = 1024;
#define X(n) if (!std::strncmp(#n, "Cmd", 3)) dev.vk.n = Recorded<PFN_vk##n, command_names::n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *,
                                        const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
   };
   dev.framePools.push_back(handle<VkDescriptorPool>(200));
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(300 + descriptorSets++); return VK_SUCCESS;
   };
   CHECK(device_layouts_create(&dev) == S_OK);
   D3D10DDI_DEVICEFUNCS table = {};
   draw_fill_table(&table); state_fill_table(&table); shader_fill_table(&table);
   const D3D10DDI_HDEVICE h = {&dev};
   Shader vs, gs, ps, reader;
   for (Shader *s : {&vs, &gs, &ps, &reader}) {
      s->dev = &dev; s->stage = s == &vs ? STAGE_VS : s == &gs ? STAGE_GS : STAGE_PS;
      s->variants.push_back({0, handle<VkShaderEXT>(600 + (s == &gs) + 2 * (s == &ps) + 3 * (s == &reader))});
   }
   ps.cbMask = 1 << 3; ps.srvMask[0] = 1 << 2; ps.srvKind[2] = 5; ps.srvKind[4] = 5;
   reader.cbMask = 1 << 5; reader.srvMask[0] = 1 << 4; reader.srvKind[4] = 5;
   gs.so = std::make_shared<StreamOutput>(StreamOutput{{}, 16, false});
   Chunk chunk; chunk.buffer = handle<VkBuffer>(500);
   Resource target, textures[2], buffers[3]; View rtv, srvs[3];
   auto view = [&](View &v, Resource &res, ViewType type) {
      res.dev = &dev; res.kind = ResKind::Image; res.samples = VK_SAMPLE_COUNT_1_BIT;
      res.storage.image = handle<VkImage>(uintptr_t(&res)); res.storage.layoutReady = true;
      v.dev = &dev; v.res = &res; v.type = type; v.width = v.height = 32; v.layers = 1;
      v.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      v.cache[0] = {res.storage.image, handle<VkImageView>(uintptr_t(&v)), false};
   };
   view(rtv, target, ViewType::RTV); view(srvs[0], textures[0], ViewType::SRV);
   view(srvs[1], textures[1], ViewType::SRV); view(srvs[2], target, ViewType::SRV);
   for (unsigned i = 0; i < 3; ++i) {
      buffers[i].dev = &dev; buffers[i].kind = ResKind::Buffer; buffers[i].size = 256;
      buffers[i].slice = {&chunk, 256u * i, 256};
      buffers[i].bind = D3D10_DDI_BIND_CONSTANT_BUFFER | D3D10_DDI_BIND_INDEX_BUFFER | D3D10_DDI_BIND_STREAM_OUTPUT;
   }
   buffers[2].soCounter = {&chunk, 1024, 4};
   D3D10DDI_HRENDERTARGETVIEW rtvs{&rtv}; table.pfnSetRenderTargets(h, &rtvs, 1, 7, {});
   D3D10_DDI_VIEWPORT viewport{0, 0, 32, 32, 0, 1}; table.pfnSetViewports(h, 1, 15, &viewport);
   table.pfnVsSetShader(h, {&vs}); table.pfnPsSetShader(h, {&ps});
   auto draw = [&] { commands.clear(); table.pfnDraw(h, 3, 0); return commands; };
   auto indexed = [&] { commands.clear(); table.pfnDrawIndexed(h, 3, 0, 0); return commands; };
   auto constants = [&](UINT slot, unsigned i) { D3D10DDI_HRESOURCE b{&buffers[i]}; table.pfnPsSetConstantBuffers(h, slot, 1, &b); };
   auto srv = [&](UINT slot, unsigned i) { D3D10DDI_HSHADERRESOURCEVIEW v{&srvs[i]}; table.pfnPsSetShaderResources(h, slot, 1, &v); };
   auto has = [](const Commands &list, const char *name) { return std::count(list.begin(), list.end(), name) == 1; };
   const Commands one{"CmdDraw"}, bound{"CmdBindDescriptorSets", "CmdDraw"};
   const Commands restarted{"CmdPipelineBarrier2", "CmdBeginRendering", "CmdDraw"};
   Commands first = draw();
   CHECK(first.size() > 20 && first.back() == "CmdDraw" && has(first, "CmdBeginRendering") && has(first, "CmdBindShadersEXT"));
   CHECK(draw() == one && draw() == one && dev.passReady && dev.stats.draws == 3 && dev.stats.renderPasses == 1);
   commands.clear(); table.pfnDrawInstanced(h, 3, 2, 0, 1); CHECK(commands == one);
   /* An index buffer waits for the first indexed draw. */
   CHECK(indexed().empty()); // Without one there is nothing to draw.
   table.pfnIaSetIndexBuffer(h, {&buffers[0]}, DXGI_FORMAT_R16_UINT, 0);
   CHECK(draw() == one && draw() == one);
   CHECK(indexed() == Commands({"CmdBindIndexBuffer", "CmdDrawIndexed"}) && indexed() == Commands{"CmdDrawIndexed"});
   CHECK(buffers[0].sliceLastUse == dev.recordingSeq());
   table.pfnIaSetIndexBuffer(h, {&buffers[0]}, DXGI_FORMAT_R16_UINT, 0); CHECK(indexed() == Commands{"CmdDrawIndexed"});
   table.pfnIaSetIndexBuffer(h, {&buffers[0]}, DXGI_FORMAT_R16_UINT, 64);
   CHECK(draw() == one && indexed() == Commands({"CmdBindIndexBuffer", "CmdDrawIndexed"}));
   /* Constant buffers count for the slots the shader reads. */
   constants(5, 0); CHECK(!(dev.dirty & DIRTY_CONSTANTS) && draw() == one);
   constants(3, 1); CHECK(draw() == bound && draw() == one && buffers[1].sliceLastUse == dev.recordingSeq());
   constants(3, 1); CHECK(draw() == one);
   resource_unbind(&dev, &buffers[1]); CHECK(draw() == bound && draw() == one);
   /* So do textures. The next shader reads the other ones. */
   srv(4, 1); CHECK(draw() == one);
   srv(2, 0); CHECK(draw() == bound && draw() == one && textures[0].storage.lastUse == dev.recordingSeq());
   table.pfnPsSetShader(h, {&reader});
   CHECK(draw() == Commands({"CmdBindShadersEXT", "CmdBindDescriptorSets", "CmdBindDescriptorSets", "CmdDraw"}) && draw() == one);
   CHECK(buffers[0].sliceLastUse == dev.recordingSeq() && textures[1].storage.lastUse == dev.recordingSeq());
   Shader texels; texels.dev = &dev; texels.stage = STAGE_PS; texels.variants.push_back({0, handle<VkShaderEXT>(604)});
   texels.srvMask[0] = texels.srvBufferMask[0] = 1 << 6; texels.usesTexelBuffers = true;
   Resource formatted; formatted.dev = &dev; formatted.kind = ResKind::Buffer; formatted.size = 256; formatted.slice = {&chunk, 768, 256};
   View formattedView; formattedView.dev = &dev; formattedView.res = &formatted;
   dev.vk.CreateBufferView = [](VkDevice, const VkBufferViewCreateInfo *, const VkAllocationCallbacks *, VkBufferView *out) VKAPI_CALL {
      *out = handle<VkBufferView>(700); return VK_SUCCESS;
   };
   const D3D10DDI_HSHADERRESOURCEVIEW formattedSrv{&formattedView}; table.pfnPsSetShaderResources(h, 6, 1, &formattedSrv);
   table.pfnPsSetShader(h, {&texels});
   CHECK(draw() == Commands({"CmdBindShadersEXT", "CmdBindDescriptorSets", "CmdDraw"}) && draw() == one);
   /* The storage it gets by a rename is in use as well. */
   formatted.slice.offset = 1024; formatted.sliceLastUse = 0; dev.dirty |= DIRTY_TEXEL_BUFFERS;
   CHECK(draw() == bound && formatted.sliceLastUse == dev.recordingSeq() && draw() == one);
   /* The last descriptor sets lack what this shader reads. */
   table.pfnPsSetShader(h, {&ps});
   CHECK(draw() == Commands({"CmdBindShadersEXT", "CmdBindDescriptorSets", "CmdBindDescriptorSets", "CmdDraw"}) && draw() == one);
   CHECK(dev.stats.renderPasses == 1);
   /* A pass which ended begins again, with all state still in place. */
   end_rendering(&dev); CHECK(!dev.passReady && draw() == restarted && draw() == one);
   /* A texture which was written has to be waited for, once. */
   textures[1].storage.writeSerial = ++dev.writeSerial;
   srv(2, 1); CHECK(draw() == Commands({"CmdEndRendering", "CmdPipelineBarrier2", "CmdBeginRendering", "CmdBindDescriptorSets",
                                        "CmdDraw"}) && draw() == one);
   /* The target read as a texture: every draw waits for the one before. */
   const Commands feedback{"CmdEndRendering", "CmdPipelineBarrier2", "CmdBeginRendering", "CmdDraw"};
   srv(2, 2); draw(); CHECK(!dev.passReady && draw() == feedback && draw() == feedback);
   srv(2, 0); CHECK(draw() == bound && draw() == one);
   /* Streaming out begins with the target, not with the shader. */
   table.pfnGsSetShader(h, {&gs}); draw(); CHECK(draw() == one && dev.passReady);
   D3D10DDI_HRESOURCE so{&buffers[2]}; UINT offset = UINT_MAX;
   table.pfnSoSetTargets(h, 1, 3, &so, &offset);
   for (unsigned i = 0; i < 3; ++i) {
      const Commands captured = draw();
      CHECK(has(captured, "CmdBeginRendering") && has(captured, "CmdPipelineBarrier2") && has(captured, "CmdBeginTransformFeedbackEXT") &&
            has(captured, "CmdEndTransformFeedbackEXT") && !dev.passReady);
   }
   table.pfnSoSetTargets(h, 0, 4, nullptr, nullptr);
   CHECK(has(draw(), "CmdBeginRendering") && draw() == one);
   /* Or with the shader when there already is a target. */
   table.pfnGsSetShader(h, {}); table.pfnSoSetTargets(h, 1, 3, &so, &offset);
   draw(); CHECK(draw() == one && dev.passReady);
   table.pfnGsSetShader(h, {&gs});
   const Commands captured = draw();
   CHECK(has(captured, "CmdEndRendering") && has(captured, "CmdPipelineBarrier2") && has(captured, "CmdBeginRendering") &&
         has(captured, "CmdBeginTransformFeedbackEXT") && !dev.passReady);
   table.pfnGsSetShader(h, {}); table.pfnSoSetTargets(h, 0, 4, nullptr, nullptr);
   draw(); CHECK(draw() == one);
   /* The stage decides whether anything reaches the target. */
   static VkBool32 discards;
   dev.vk.CmdSetRasterizerDiscardEnable = [](VkCommandBuffer, VkBool32 enable) VKAPI_CALL {
      commands.push_back("CmdSetRasterizerDiscardEnable"); discards = enable;
   };
   static VkShaderEXT stages[6]; // As bound, by the bits of VkShaderStageFlagBits.
   dev.vk.CmdBindShadersEXT = [](VkCommandBuffer, uint32_t count, const VkShaderStageFlagBits *flags, const VkShaderEXT *shaders) VKAPI_CALL {
      commands.push_back("CmdBindShadersEXT");
      for (uint32_t i = 0; i < count; ++i) stages[__builtin_ctz(flags[i])] = shaders[i];
   };
   Shader bare[3], silent, broken[2]; // These read nothing: vertex and pixel shaders, one which streams out, ones without a program.
   silent.dev = &dev; silent.stage = STAGE_GS; silent.variants.push_back({0, handle<VkShaderEXT>(620)});
   silent.so = std::make_shared<StreamOutput>(StreamOutput{{}, 16, true});
   for (unsigned i = 0; i < 3; ++i) {
      bare[i].dev = &dev; bare[i].stage = i ? STAGE_PS : STAGE_VS;
      bare[i].variants.push_back({0, handle<VkShaderEXT>(621 + i)});
   }
   for (Shader *v : {&vs, &bare[0]}) v->variants.push_back({0, handle<VkShaderEXT>(v == &vs ? 625 : 626), silent.so});
   for (unsigned i = 0; i < 2; ++i) { broken[i].dev = &dev; broken[i].stage = i ? STAGE_PS : STAGE_VS; broken[i].error = E_NOTIMPL; }
   auto vertex_shader = [&](Shader &s) { table.pfnVsSetShader(h, {&s}); };
   auto pixel_shader = [&](Shader &s) { table.pfnPsSetShader(h, {&s}); };
   auto are_bound = [&](unsigned v, unsigned g, unsigned p) {
      return stages[0] == handle<VkShaderEXT>(v) && stages[3] == handle<VkShaderEXT>(g) && stages[4] == handle<VkShaderEXT>(p);
   };
   const Commands rebound{"CmdBindShadersEXT", "CmdDraw"}, discarding{"CmdBindShadersEXT", "CmdSetRasterizerDiscardEnable", "CmdDraw"};
   vertex_shader(bare[0]); pixel_shader(bare[1]); CHECK(draw() == rebound && draw() == one);
   table.pfnGsSetShader(h, {&silent}); CHECK(draw() == discarding && discards && draw() == one && are_bound(621, 620, 622));
   /* It leaves other shaders beside it alone. */
   vertex_shader(vs); pixel_shader(bare[2]); CHECK(draw() == rebound && draw() == one && are_bound(600, 620, 623));
   /* Unless it only captures what the vertex shader writes: that does it then. */
   table.pfnGsSetShader(h, {}); CHECK(draw() == discarding && !discards && are_bound(600, 0, 623));
   silent.soPassthrough = true; table.pfnGsSetShader(h, {&silent});
   CHECK(draw() == discarding && discards && draw() == one && are_bound(625, 0, 623));
   vertex_shader(bare[0]); CHECK(draw() == rebound && draw() == one && are_bound(626, 0, 623));
   pixel_shader(bare[1]); CHECK(draw() == rebound && draw() == one && are_bound(626, 0, 622));
   table.pfnGsSetShader(h, {}); CHECK(draw() == discarding && !discards && are_bound(621, 0, 622));
   /* A shader which cannot be used draws nothing, and hides no other one. */
   pixel_shader(broken[1]); CHECK(draw().empty() && draw().empty()); pixel_shader(bare[1]); CHECK(draw() == one);
   vertex_shader(broken[0]); CHECK(draw().empty() && draw().empty()); vertex_shader(bare[0]); CHECK(draw() == one);
   vertex_shader(vs); pixel_shader(broken[1]); CHECK(draw().empty());
   pixel_shader(bare[1]); CHECK(draw() == rebound && draw() == one && are_bound(600, 0, 622));
   vertex_shader(broken[0]); pixel_shader(bare[2]); CHECK(draw().empty());
   vertex_shader(vs); CHECK(draw() == rebound && draw() == one && are_bound(600, 0, 623));
   vertex_shader(bare[0]); pixel_shader(ps); draw(); vertex_shader(vs); draw();
   CHECK(draw() == one && are_bound(600, 0, 602) && !setErrorCalls);
   /* Nothing is drawn while there is no vertex shader. */
   table.pfnVsSetShader(h, {}); CHECK(draw().empty() && draw().empty());
   table.pfnVsSetShader(h, {&vs}); draw(); CHECK(draw() == one);
   /* Other state records itself, but no shaders unless it selects others. */
   vs.inputRegisters = 1; vs.variants.push_back({1, handle<VkShaderEXT>(610)}); // an integer in the first register
   ps.outputRegisters = 1; ps.variants.push_back({1, handle<VkShaderEXT>(611)}); // an integer target
   ps.variants.push_back({1u << 31, handle<VkShaderEXT>(612)});                 // a second colour to blend with
   ElementLayout layouts[3] = {};
   for (unsigned i = 0; i < 3; ++i) {
      layouts[i].count = 1; layouts[i].numericClasses = i == 2; // of a register nothing reads otherwise
      layouts[i].elements[0].Format = i == 2 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R32_FLOAT;
      layouts[i].elements[0].AlignedByteOffset = 4 * i; layouts[i].elements[0].InputSlot = 3;
   }
   const Commands input{"CmdSetVertexInputEXT", "CmdDraw"}, streams{"CmdBindVertexBuffers2", "CmdDraw"};
   const Commands inputVariant{"CmdBindShadersEXT", "CmdSetVertexInputEXT", "CmdDraw"};
   table.pfnIaSetInputLayout(h, {&layouts[0]});
   CHECK(draw() == Commands({"CmdSetVertexInputEXT", "CmdBindVertexBuffers2", "CmdDraw"}) && draw() == one);
   table.pfnIaSetInputLayout(h, {&layouts[1]}); CHECK(draw() == input && draw() == one);
   table.pfnIaSetInputLayout(h, {&layouts[2]}); CHECK(draw() == inputVariant && dev.vsKey == 1 && draw() == one);
   table.pfnIaSetInputLayout(h, {&layouts[1]}); CHECK(draw() == inputVariant && !dev.vsKey);
   auto stream = [&](UINT slot, UINT stride, UINT start) {
      const D3D10DDI_HRESOURCE b{&buffers[1]}; table.pfnIaSetVertexBuffers(h, slot, 1, &b, &stride, &start);
   };
   stream(3, 8, 0); CHECK(draw() == streams && draw() == one && buffers[1].sliceLastUse == dev.recordingSeq());
   stream(3, 8, 0); CHECK(draw() == one);
   stream(3, 12, 0); CHECK(draw() == streams && dev.emittedVB.strides[3] == 12);
   stream(3, 12, 16); CHECK(draw() == streams && dev.emittedVB.offsets[3] == 256 + 16 && dev.emittedVB.sizes[3] == 240);
   stream(2, 12, 16); CHECK(draw() == one && !dev.emittedVB.buffers[2]); // the layout does not read it
   stream(3, 12, 256); CHECK(draw() == streams && !dev.emittedVB.buffers[3] && dev.emittedVB.sizes[3] == VK_WHOLE_SIZE);
   BlendState blends[2]{}; FLOAT factor[4] = {}; blends[1].dualSourceEncoded = blends[1].dualSource = true;
   Commands blending{"CmdSetLogicOpEnableEXT", "CmdSetColorBlendEnableEXT", "CmdSetColorBlendEquationEXT",
                     "CmdSetColorWriteMaskEXT", "CmdSetBlendConstants", "CmdSetAlphaToCoverageEnableEXT", "CmdDraw"};
   table.pfnSetBlendState(h, {&blends[0]}, factor, ~0u); CHECK(draw() == blending && draw() == one);
   table.pfnSetBlendState(h, {&blends[0]}, factor, 1); Commands masked = blending;
   masked.insert(masked.begin(), {"CmdSetRasterizationSamplesEXT", "CmdSetSampleMaskEXT"}); CHECK(draw() == masked);
   table.pfnSetBlendState(h, {&blends[1]}, factor, 1); Commands dual = blending;
   dual.insert(dual.begin(), "CmdBindShadersEXT"); CHECK(draw() == dual && dev.psKey == 1u << 31);
   table.pfnSetBlendState(h, {&blends[0]}, factor, 1); CHECK(draw() == dual && !dev.psKey);
   RasterizerState rasters[2]{}; rasters[1].desc.ScissorEnable = TRUE;
   Commands raster{"CmdSetCullMode", "CmdSetFrontFace", "CmdSetPolygonModeEXT", "CmdSetDepthBiasEnable", "CmdSetDepthBias",
                   "CmdSetDepthClampEnableEXT", "CmdSetDepthClipEnableEXT", "CmdDraw"};
   table.pfnSetRasterizerState(h, {&rasters[0]}); CHECK(draw() == raster && draw() == one);
   raster.insert(raster.end() - 1, "CmdSetScissorWithCount");
   table.pfnSetRasterizerState(h, {&rasters[1]}); CHECK(draw() == raster && draw() == one);
   const D3D10_DDI_RECT scissor{0, 0, 8, 8}; table.pfnSetScissorRects(h, 1, 15, &scissor);
   CHECK(draw() == Commands({"CmdSetScissorWithCount", "CmdDraw"}) && draw() == one);
   viewport.Width = 16; table.pfnSetViewports(h, 1, 15, &viewport);
   CHECK(draw() == Commands({"CmdSetRasterizerDiscardEnable", "CmdSetViewportWithCount", "CmdDraw"}) && draw() == one);
   table.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   CHECK(draw() == Commands({"CmdSetPrimitiveTopology", "CmdSetPrimitiveRestartEnable", "CmdDraw"}) && draw() == one);
   /* A target of the same kind needs a pass and nothing else. */
   Resource others[2]; View otherViews[2];
   for (unsigned i = 0; i < 2; ++i) view(otherViews[i], others[i], ViewType::RTV);
   otherViews[1].formatFlags = FMT_UINT;
   auto retarget = [&](View *v) { D3D10DDI_HRENDERTARGETVIEW t{v}; table.pfnSetRenderTargets(h, &t, 1, 7, {}); return draw(); };
   CHECK(retarget(&otherViews[0]) == restarted && draw() == one);
   dual.insert(dual.begin(), {"CmdPipelineBarrier2", "CmdBeginRendering"});
   CHECK(retarget(&otherViews[1]) == dual && dev.psKey == 1 && draw() == one);
   CHECK(retarget(&rtv) == dual && !dev.psKey && draw() == one);
   /* Nothing is drawn without a viewport, whatever was ready. */
   table.pfnSetViewports(h, 0, 16, nullptr); CHECK(draw().empty() && draw().empty());
   table.pfnSetViewports(h, 1, 15, &viewport); CHECK(draw().back() == "CmdDraw" && draw() == one);
   table.pfnVsSetShader(h, {}); CHECK(draw().empty()); table.pfnVsSetShader(h, {&vs}); draw(); CHECK(draw() == one);
   /* The next recording starts from nothing. */
   CHECK(SUCCEEDED(flush(&dev, false)) && !dev.passReady);
   Commands again = draw(); CHECK(again.size() > 20 && has(again, "CmdBeginRendering") && draw() == one);
   /* Without anything to draw into nothing is recorded. So nothing is in use,
    * and a clear of something else keeps waiting. */
   CHECK(SUCCEEDED(flush(&dev, false)) && !dev.cmdHasWork);
   FLOAT color[4] = {}; table.pfnClearRenderTargetView(h, {&rtv}, color);
   CHECK(retarget(nullptr).empty() && indexed().empty() && !dev.cmdHasWork && dev.pendingClears.size() == 1);
   for (const Resource &r : textures) CHECK(r.storage.lastUse <= dev.submitted);
   for (const Resource &r : buffers) CHECK(r.sliceLastUse <= dev.submitted && r.sliceLastWrite <= dev.submitted);
   /* A wait for this recording submits what it has, if it has anything. */
   const uint64_t next = dev.recordingSeq();
   CHECK(wait_sequence(&dev, next, TGD3D_WAIT_DESTROY) == S_OK && dev.submitted == next && completedValue == next && cpuWaits == 1);
   CHECK(retarget(nullptr).empty() && wait_sequence(&dev, next + 1, TGD3D_WAIT_DESTROY) == S_OK);
   CHECK(dev.submitted == next && completedValue == next && cpuWaits == 1);
   CHECK(retarget(&rtv).size() > 20 && draw() == one && textures[0].storage.lastUse == next + 1);
   CHECK(!setErrorCalls);
   dev.lost = DXGI_ERROR_DEVICE_REMOVED; CHECK(draw().empty() && indexed().empty());
   cmd_destroy(&dev);
   std::puts("PASS: a repeated draw is one command and a changed state costs what depends on it; index, constant and texture bindings, "
             "ended passes, dependencies, feedback, stream output, no-ops, nothing to draw into, new recordings and device loss (CPU control)");
}

/* Nearly every mesh has vertex and index buffers of its own. A draw reads from
 * those which are bound when it comes, wherever their contents are by then, and
 * keeps their storage. It takes the commands for what is different and no
 * more: with the paired NVK, where such a draw has a way of its own, and
 * without. */
static void input_buffers_contract()
{
   struct Stream {
      VkBuffer buffer; VkDeviceSize offset, size, stride;
      bool operator==(const Stream &o) const { return buffer == o.buffer && offset == o.offset && size == o.size && stride == o.stride; }
   };
   struct Indices {
      VkBuffer buffer; VkDeviceSize offset; VkIndexType type;
      bool operator==(const Indices &o) const { return buffer == o.buffer && offset == o.offset && type == o.type; }
   };
   static Stream streams[16]; static Indices indices; // What the command buffer has.
   const auto nothing = [] {
      for (Stream &stream : streams) stream = {handle<VkBuffer>(0xbad), 1, 1, 1};
      indices = {handle<VkBuffer>(0xbad), 1, VK_INDEX_TYPE_MAX_ENUM};
   };
   unsigned plain = 0, own = 0, refused = 0;
   for (const bool direct : {true, false}) {
      reset(); nothing(); Adapter adapter; Device dev; init_device(dev, &adapter);
#define X(n) if (!std::strncmp(#n, "Cmd", 3)) dev.vk.n = Recorded<PFN_vk##n, command_names::n>::call;
      TGD3D_VK_DEVICE_FUNCS(X)
      TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
      dev.vk.CmdBindVertexBuffers2 = [](VkCommandBuffer, uint32_t first, uint32_t count, const VkBuffer *b, const VkDeviceSize *offsets,
                                       const VkDeviceSize *sizes, const VkDeviceSize *strides) VKAPI_CALL {
         CHECK(count && first + count <= std::size(streams));
         for (uint32_t i = 0; i < count; ++i) streams[first + i] = {b[i], offsets[i], sizes[i], strides[i]};
         commands.push_back("CmdBindVertexBuffers2");
      };
      dev.vk.CmdBindIndexBuffer = [](VkCommandBuffer, VkBuffer b, VkDeviceSize offset, VkIndexType type) VKAPI_CALL {
         indices = {b, offset, type}; commands.push_back("CmdBindIndexBuffer");
      };
      dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *,
                                           const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
         *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
      };
      dev.framePools.push_back(handle<VkDescriptorPool>(200));
      dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
         *out = handle<VkDescriptorSet>(300 + descriptorSets++); return VK_SUCCESS;
      };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
         *out = handle<VkSampler>(0x55); return VK_SUCCESS;
      };
      if (direct) {
         auto &binding = dev.vk.Binding;
         binding.owner = dev.vkdev;
         binding.set_handles = [](VkCommandBuffer, uint32_t, uint32_t, const uint32_t *) VKAPI_CALL { commands.push_back("set_handles"); };
         binding.set_constant_buffers = [](VkCommandBuffer, uint32_t, uint32_t, const nvk_tgd3d_constant_buffer *) VKAPI_CALL {
            commands.push_back("set_constant_buffers");
         };
         binding.get_sampler_handle = [](VkSampler) VKAPI_CALL { return 1u << 20; };
         binding.get_image_handle = [](VkImageView v) VKAPI_CALL { return uint32_t(uintptr_t(v)); };
         binding.get_texel_buffer_handle = [](VkBufferView) VKAPI_CALL { return 2u; };
      }
      CHECK(device_layouts_create(&dev) == S_OK && bool(dev.directSrvs) == direct);
      D3D10DDI_DEVICEFUNCS table = {};
      draw_fill_table(&table); state_fill_table(&table); shader_fill_table(&table);
      const D3D10DDI_HDEVICE h = {&dev};
      Shader vs; Resource target; View rtv;
      vs.dev = &dev; vs.stage = STAGE_VS; vs.cbMask = 1; vs.variants.push_back({0, handle<VkShaderEXT>(600)}); vs.srvs_known();
      target.dev = &dev; target.kind = ResKind::Image; target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
      rtv.dev = &dev; rtv.res = &target; rtv.type = ViewType::RTV; rtv.width = rtv.height = 32; rtv.layers = 1;
      rtv.cache[0] = {target.storage.image, handle<VkImageView>(701), false};
      D3D10DDI_HRENDERTARGETVIEW targets{&rtv}; table.pfnSetRenderTargets(h, &targets, 1, 7, {});
      const D3D10_DDI_VIEWPORT viewport{0, 0, 32, 32, 0, 1}; table.pfnSetViewports(h, 1, 15, &viewport);
      table.pfnVsSetShader(h, {&vs});

      Chunk chunks[2]; chunks[0].buffer = handle<VkBuffer>(500); chunks[1].buffer = handle<VkBuffer>(501);
      Resource buffers[6], constants[2]; // The last one of these buffers has no storage.
      for (unsigned i = 0; i < 6; ++i) {
         buffers[i].dev = &dev; buffers[i].kind = ResKind::Buffer; buffers[i].size = 256;
         if (i < 5) buffers[i].slice = {&chunks[i & 1], 4096u * i, 256};
         buffers[i].bind = D3D10_DDI_BIND_VERTEX_BUFFER | D3D10_DDI_BIND_INDEX_BUFFER;
      }
      for (unsigned i = 0; i < 2; ++i) {
         constants[i].dev = &dev; constants[i].kind = ResKind::Buffer; constants[i].size = 256;
         constants[i].slice = {&chunks[0], 65536 + 256u * i, 256}; constants[i].bind = D3D10_DDI_BIND_CONSTANT_BUFFER;
      }
      // Which streams a layout reads, no layout at all last.
      constexpr uint32_t read[]{1, 3, 10, 0, 0};
      ElementLayout inputs[4] = {};
      for (unsigned i = 0; i < 4; ++i)
         for (uint32_t mask = read[i]; mask; mask &= mask - 1) {
            auto &element = inputs[i].elements[inputs[i].count++];
            element.Format = DXGI_FORMAT_R32_FLOAT; element.InputSlot = __builtin_ctz(mask); element.InputRegister = inputs[i].count;
         }

      // What the application has bound.
      struct { Resource *buffer; UINT stride, offset; } bound[4] = {};
      struct { Resource *buffer; UINT offset; bool wide; } index = {};
      unsigned layout = 4;
      std::mt19937 random(direct ? 7 : 8);
      const auto pick = [&](unsigned n) { return unsigned(random() % n); };
      bool buffersOnly = false; // Since the last draw nothing else has changed.
      for (unsigned step = 0; step < 20000; ++step) {
         for (unsigned changes = pick(4); changes; --changes) {
            Resource *any = pick(8) ? &buffers[pick(6)] : nullptr;
            switch (pick(pick(3) ? 6 : 12)) {
            case 0: case 1: case 2: {
               const UINT first = pick(4), count = 1 + pick(4 - first);
               D3D10DDI_HRESOURCE set[4]; UINT strides[4], offsets[4];
               for (UINT i = 0; i < count; ++i) {
                  if (i || !pick(3)) any = pick(8) ? &buffers[pick(6)] : nullptr;
                  constexpr UINT places[]{0, 0, 16, 64, 255, 256, 300};
                  bound[first + i] = {any, 4 * pick(4), places[pick(7)]};
                  set[i] = {any}; strides[i] = bound[first + i].stride; offsets[i] = bound[first + i].offset;
               }
               table.pfnIaSetVertexBuffers(h, first, count, set, strides, offsets);
               break;
            }
            case 3: case 4:
               index = {any, 2 * pick(4), pick(2) != 0};
               table.pfnIaSetIndexBuffer(h, {any}, index.wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, index.offset);
               break;
            case 5: { // Other storage, as after a discard.
               Resource &renamed = buffers[pick(5)];
               renamed.slice.chunk = &chunks[pick(2)]; renamed.slice.offset ^= 2048; renamed.sliceLastUse = 0;
               dev.dirty |= DIRTY_VERTEX_BUFFERS | DIRTY_INDEX_BUFFER;
               break;
            }
            case 6: case 7: {
               const unsigned next = pick(5);
               buffersOnly &= layout == next; layout = next;
               table.pfnIaSetInputLayout(h, {next < 4 ? &inputs[next] : nullptr});
               break;
            }
            case 8: {
               D3D10DDI_HRESOURCE b{&constants[pick(2)]}; table.pfnVsSetConstantBuffers(h, 0, 1, &b); buffersOnly = false;
               break;
            }
            case 9:
               table.pfnIaSetTopology(h, pick(2) ? D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST : D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
               buffersOnly = false;
               break;
            case 10:
               if (pick(4)) { end_rendering(&dev); } else { CHECK(SUCCEEDED(flush(&dev, false))); nothing(); }
               buffersOnly = false;
               break;
            case 11: // As if it was destroyed.
               if (!any) break;
               resource_unbind(&dev, any);
               for (auto &stream : bound) if (stream.buffer == any) stream.buffer = nullptr;
               if (index.buffer == any) index.buffer = nullptr;
               break;
            }
         }
         const auto stream = [&](UINT slot) -> Stream {
            const auto &b = bound[slot];
            if (!b.buffer || !b.buffer->slice || b.offset >= 256) return {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE, b.stride};
            return {slice_buffer(&dev, b.buffer->slice), b.buffer->slice.offset + b.offset, 256 - b.offset, b.stride};
         };
         const bool indexed = pick(2), ready = dev.passReady && buffersOnly;
         bool changed = false;
         for (uint32_t mask = read[layout]; mask; mask &= mask - 1) changed |= !(streams[__builtin_ctz(mask)] == stream(__builtin_ctz(mask)));
         const bool possible = !indexed || (index.buffer && index.buffer->slice);
         const Indices wanted = indexed && possible ? Indices{slice_buffer(&dev, index.buffer->slice), index.buffer->slice.offset + index.offset,
            index.wide ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16} : indices;
         const bool otherIndices = !(indices == wanted);
         commands.clear();
         const bool instanced = pick(2);
         if (indexed) { if (instanced) table.pfnDrawIndexedInstanced(h, 3, 2, 0, 0, 0); else table.pfnDrawIndexed(h, 3, 0, 0); }
         else if (instanced) table.pfnDrawInstanced(h, 3, 2, 0, 0); else table.pfnDraw(h, 3, 0);
         const auto times = [&](const char *name) { return unsigned(std::count(commands.begin(), commands.end(), name)); };
         const char *name = indexed ? "CmdDrawIndexed" : "CmdDraw";
         if (!possible) {
            CHECK(!times(name) && !setErrorCalls); ++refused;
            continue; // What has changed waits for the next one.
         }
         CHECK(times(name) == 1 && commands.back() == name && !setErrorCalls);
         CHECK(times("CmdBindVertexBuffers2") == changed && times("CmdBindIndexBuffer") == otherIndices && indices == wanted);
         if (ready) CHECK(commands.size() == 1u + changed + otherIndices);
         ++(ready && (changed || otherIndices) ? own : plain);
         for (uint32_t mask = read[layout]; mask; mask &= mask - 1) {
            const UINT slot = __builtin_ctz(mask);
            CHECK(streams[slot] == stream(slot));
            if (stream(slot).buffer) CHECK(bound[slot].buffer->sliceLastUse == dev.recordingSeq());
         }
         if (indexed) CHECK(index.buffer->sliceLastUse == dev.recordingSeq());
         CHECK(!(dev.dirty & ~(indexed ? 0u : uint32_t(DIRTY_INDEX_BUFFER))) && dev.passReady);
         buffersOnly = true;
      }
      cmd_destroy(&dev);
   }
   CHECK(own > 5000 && plain > 5000 && refused > 1000);
   std::printf("PASS: %u draws where only vertex and index buffers have changed take just their binding, %u others and %u without indices to read "
               "leave none behind (CPU control)\n", own, plain, refused);
}

static VkResult drawFailure;
static unsigned drawFailureAt, poolCreates, setAllocates, imageViews, drawCalls;

static void draw_error_contract()
{
   D3D10DDI_DEVICEFUNCS table = {}; draw_fill_table(&table);
   D3D11_1DDI_DEVICEFUNCS modern = {}; device_fill_table11(&modern);
   for (unsigned entry = 0; entry < 6; entry++)
   for (unsigned where = 0; where < 3; where++)
   for (VkResult failure : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                            VK_ERROR_DEVICE_LOST}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      drawFailure = failure; drawFailureAt = where;
      poolCreates = setAllocates = imageViews = drawCalls = 0;
      dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                      const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
         ++poolCreates; *out = VK_NULL_HANDLE;
         CHECK(drawFailureAt == 0); return drawFailure;
      };
      dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
         ++setAllocates; *out = VK_NULL_HANDLE;
         CHECK(drawFailureAt == 1); return drawFailure;
      };
      dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *,
                                 const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
         ++imageViews; *out = VK_NULL_HANDLE;
         CHECK(drawFailureAt == 2); return drawFailure;
      };
      dev.vk.CmdDraw = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) VKAPI_CALL { ++drawCalls; };
      dev.vk.CmdDrawIndexed = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) VKAPI_CALL { ++drawCalls; };
      dev.vk.CmdDrawIndirect = dev.vk.CmdDrawIndexedIndirect =
         [](VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t) VKAPI_CALL { ++drawCalls; };
      if (where == 1) dev.framePools.push_back(handle<VkDescriptorPool>(200));
      Shader vs; vs.dev = &dev; vs.stage = STAGE_VS; vs.cbMask = 1;
      vs.variants.push_back({0, handle<VkShaderEXT>(600)}); dev.stage[STAGE_VS].shader = &vs;
      Chunk chunk; chunk.buffer = handle<VkBuffer>(500);
      Resource buffer; buffer.dev = &dev; buffer.slice = {&chunk, 0, 64}; buffer.size = 64;
      buffer.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
      dev.stage[STAGE_VS].cb[0] = dev.indexBuffer = &buffer;
      Resource target; target.dev = &dev; target.kind = ResKind::Image;
      target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
      View view; view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
      view.width = view.height = 32;
      if (where != 2) view.cache[0] = {target.storage.image, handle<VkImageView>(701), false};
      dev.rtv[0] = &view; dev.viewportCount = 1; dev.viewports[0].Width = dev.viewports[0].Height = 32;
      auto draw = [&] {
         switch (entry) {
         case 0: table.pfnDraw({&dev}, 3, 0); break;
         case 1: table.pfnDrawIndexed({&dev}, 3, 0, 0); break;
         case 2: table.pfnDrawInstanced({&dev}, 3, 2, 0, 0); break;
         case 3: table.pfnDrawIndexedInstanced({&dev}, 3, 2, 0, 0, 0); break;
         case 4: modern.pfnDrawInstancedIndirect({&dev}, {&buffer}, 0); break;
         case 5: modern.pfnDrawIndexedInstancedIndirect({&dev}, {&buffer}, 0); break;
         }
      };
      draw();
      CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED);
      CHECK(dev.lost == D3DDDIERR_DEVICEREMOVED && !drawCalls);
      CHECK(poolCreates + setAllocates + imageViews == 1);
      draw();
      CHECK(setErrorCalls == 1 && !drawCalls && poolCreates + setAllocates + imageViews == 1);
   }
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   /* A no-op Draw must leave the ordinary allocation error contract intact. */
   table.pfnDraw({&dev}, 0, 0);
   dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                   const VkAllocationCallbacks *, VkDescriptorPool *) VKAPI_CALL {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   };
   CHECK(!descriptor_set_alloc(&dev, 0) && lastError == E_OUTOFMEMORY && SUCCEEDED(dev.lost));
   setErrorCalls = 0;
   table.pfnDrawAuto({&dev});
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED && dev.lost == D3DDDIERR_DEVICEREMOVED);
   table.pfnDrawAuto({&dev}); CHECK(setErrorCalls == 1);
   for (VkResult full : {VK_ERROR_OUT_OF_POOL_MEMORY, VK_ERROR_FRAGMENTED_POOL}) {
      reset(); Adapter a; Device d; init_device(d, &a);
      drawFailure = full; poolCreates = setAllocates = 0;
      d.framePools.push_back(handle<VkDescriptorPool>(200));
      d.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
         if (++setAllocates == 1) { *out = VK_NULL_HANDLE; return drawFailure; }
         *out = handle<VkDescriptorSet>(300); return VK_SUCCESS;
      };
      d.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                    const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
         ++poolCreates; *out = handle<VkDescriptorPool>(201); return VK_SUCCESS;
      };
      CHECK(descriptor_set_alloc(&d, 0) == handle<VkDescriptorSet>(300));
      CHECK(setAllocates == 2 && poolCreates == 1 && !setErrorCalls && SUCCEEDED(d.lost));
   }
   std::puts("PASS: all Draw DDIs report only removal on allocation/view failure and stop further work; non-Draw OOM remains recoverable (CPU control)");
}

static void draw_fixture(Device &dev, Shader &vs, Resource &target, View &view)
{
   vs.dev = &dev; vs.stage = STAGE_VS;
   vs.variants.push_back({0, handle<VkShaderEXT>(600)});
   dev.stage[STAGE_VS].shader = &vs;
   target.dev = &dev; target.kind = ResKind::Image;
   target.storage.image = handle<VkImage>(700); target.storage.layoutReady = true;
   view.dev = &dev; view.res = &target; view.type = ViewType::RTV;
   view.width = view.height = 32;
   view.cache[0] = {target.storage.image, handle<VkImageView>(701), false};
   dev.rtv[0] = &view; dev.viewportCount = 1;
   dev.viewports[0].Width = dev.viewports[0].Height = 32;
}

static void packed_raster_contract()
{
   static unsigned oldCalls, packedCalls;
   static bool accept;
   static nvk_tgd3d_raster_state observed;
   for (unsigned mode = 0; mode < 3; mode++) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      D3D10DDI_DEVICEFUNCS table; draw_fill_table(&table);
      oldCalls = packedCalls = 0; accept = mode == 2;
      dev.vk.CmdSetCullMode = [](VkCommandBuffer, VkCullModeFlags) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetFrontFace = [](VkCommandBuffer, VkFrontFace) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetPolygonModeEXT = [](VkCommandBuffer, VkPolygonMode) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetDepthBiasEnable = [](VkCommandBuffer, VkBool32) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetDepthBias = [](VkCommandBuffer, float, float, float) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetDepthClampEnableEXT = [](VkCommandBuffer, VkBool32) VKAPI_CALL { ++oldCalls; };
      dev.vk.CmdSetDepthClipEnableEXT = [](VkCommandBuffer, VkBool32) VKAPI_CALL { ++oldCalls; };
      if (mode) dev.vk.SetRasterState = [](VkDevice device, VkCommandBuffer cmd, uint32_t size, const void *p) VKAPI_CALL -> VkBool32 {
         CHECK(device == handle<VkDevice>(1) && cmd && size == sizeof(observed));
         memcpy(&observed, p, sizeof(observed)); ++packedCalls;
         CHECK(observed.version == NVK_TGD3D_STATE_VERSION && observed.size == sizeof(observed) &&
               observed.groups == NVK_TGD3D_STATE_RASTER_BIT);
         return accept;
      };
      table.pfnDraw({&dev}, 3, 0);
      CHECK(!setErrorCalls && oldCalls == (accept ? 0u : 7u) && packedCalls == (mode ? 1u : 0u));
      if (mode) CHECK(observed.cull_mode == VK_CULL_MODE_BACK_BIT && observed.front_face == VK_FRONT_FACE_CLOCKWISE &&
                      !observed.depth_bias_enable && !observed.depth_clamp_enable && observed.depth_clip_enable);
      table.pfnDraw({&dev}, 3, 0);
      CHECK(oldCalls == (accept ? 0u : 7u) && packedCalls == (mode ? 1u : 0u));
      RasterizerState raster{}; raster.desc.CullMode = D3D10_DDI_CULL_NONE;
      raster.desc.FillMode = D3D10_DDI_FILL_WIREFRAME; raster.desc.DepthClipEnable = FALSE;
      raster.desc.DepthBias = 3; raster.desc.SlopeScaledDepthBias = 0.5f;
      dev.rasterizer = &raster; dev.dirty = DIRTY_RASTERIZER; adapter.vk.caps.depthClamp = true;
      table.pfnDraw({&dev}, 3, 0);
      CHECK(oldCalls == (accept ? 0u : 14u) && packedCalls == (mode ? 2u : 0u));
      if (mode) CHECK(observed.cull_mode == VK_CULL_MODE_NONE && observed.polygon_mode == VK_POLYGON_MODE_LINE &&
                      observed.depth_bias_enable && observed.depth_bias == 3.0f && observed.slope_bias == 0.5f &&
                      observed.depth_clamp_enable && !observed.depth_clip_enable);
      adapter.vk.caps.depthClamp = false; dev.dirty = DIRTY_ALL;
      table.pfnDraw({&dev}, 3, 0);
      CHECK(oldCalls == (accept ? 0u : 21u) && packedCalls == (mode ? 3u : 0u));
      if (mode) CHECK(!observed.depth_clamp_enable);
      dev.rasterizer = nullptr;
   }
   std::puts("PASS: raster dispatch 7 to 1, clean draws, legacy fallback, rejection fallback, full invalidation and caps");
}

static void color_tir_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
   D3D10DDI_DEVICEFUNCS table{}; state_fill_table(&table); draw_fill_table(&table);
   static UINT expected, begins, ends, draws, mask;
   expected = begins = ends = draws = 0; mask = ~0u;
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
      CHECK(info->colorAttachmentCount == 1 && !info->pDepthAttachment && !info->pStencilAttachment);
      const auto *tir = static_cast<const nvk_tir_rendering_info *>(info->pNext);
      if (expected == 1) CHECK(!tir);
      else CHECK(tir && tir->sType == VK_STRUCTURE_TYPE_NVK_TIR_RENDERING_INFO_MESA &&
                 UINT(tir->rasterSamples) == expected);
      ++begins;
   };
   dev.vk.CmdEndRendering = [](VkCommandBuffer) VKAPI_CALL { ++ends; };
   dev.vk.CmdSetRasterizationSamplesEXT = [](VkCommandBuffer, VkSampleCountFlagBits samples) VKAPI_CALL {
      CHECK(samples == VK_SAMPLE_COUNT_1_BIT);
   };
   dev.vk.CmdSetSampleMaskEXT = [](VkCommandBuffer, VkSampleCountFlagBits samples, const VkSampleMask *value) VKAPI_CALL {
      CHECK(samples == VK_SAMPLE_COUNT_1_BIT && *value == mask);
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT, UINT, UINT, UINT) VKAPI_CALL { ++draws; };
   RasterizerState raster[5]{};
   const UINT samples[] = {16, 4, 8, 1, 16};
   // Old backend: absent color query keeps the prior safe rejection.
   raster[0].samples = VK_SAMPLE_COUNT_16_BIT;
   table.pfnSetRasterizerState({&dev}, {&raster[0]});
   table.pfnDraw({&dev}, 3, 0);
   CHECK(!draws && !begins && !setErrorCalls);
   adapter.vk.caps.tirColorSamples = VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT | VK_SAMPLE_COUNT_16_BIT;
   for (unsigned i = 0; i < std::size(samples); ++i) {
      expected = samples[i]; raster[i].samples = VkSampleCountFlagBits(expected);
      table.pfnSetRasterizerState({&dev}, {&raster[i]});
      table.pfnDraw({&dev}, 3, 0);
      CHECK(begins == i + 1 && ends == i && draws == 2 * i + 1);
      table.pfnSetRasterizerState({&dev}, {&raster[i]});
      table.pfnDraw({&dev}, 3, 0);
      CHECK(begins == i + 1 && ends == i && draws == 2 * i + 2);
   }
   for (UINT value : {0u, 2u, 1u, ~0u}) {
      mask = value; dev.sampleMask = value; dev.dirty |= DIRTY_BLEND;
      table.pfnDraw({&dev}, 3, 0);
      CHECK(begins == 5 && ends == 4);
   }
   end_rendering(&dev);
   const UINT before = draws;
   View depth; dev.dsv = &depth; depth.res = &target;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(draws == before && begins == 5 && !dev.rendering);
   dev.dsv = nullptr; dev.rtv[0] = nullptr; dev.rasterizer = nullptr;
   std::puts("PASS: private color TIR capability, 16/4/8/1 transitions, output mask forwarding and depth rejection (CPU only)");
}

static void immutable_raster_contract()
{
   static nvk_tgd3d_raster_state observed;
   static const void *packet, *ownedPacket;
   static unsigned oldCalls, packedCalls, directUses;
   static bool accept;
   const D3D10_DDI_RASTERIZER_DESC descriptions[] = {
      {D3D10_DDI_FILL_WIREFRAME, D3D10_DDI_CULL_FRONT, TRUE, -17, 0.25f, -0.5f, FALSE, FALSE, FALSE, FALSE},
      {D3D10_DDI_FILL_SOLID, D3D10_DDI_CULL_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, FALSE},
      {D3D10_DDI_FILL_SOLID, D3D10_DDI_CULL_NONE, 2, 7, -0.25f, 0.0f, 2, FALSE, FALSE, FALSE},
   };
   const nvk_tgd3d_raster_state expected[] = {
      {1, 48, 1, VK_CULL_MODE_FRONT_BIT, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_POLYGON_MODE_LINE, 1, 1, 0, -17, 0.25f, -0.5f},
      {1, 48, 1, VK_CULL_MODE_BACK_BIT, VK_FRONT_FACE_CLOCKWISE, VK_POLYGON_MODE_FILL, 0, 0, 1, 0, 0, 0},
      {1, 48, 1, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_POLYGON_MODE_FILL, 1, 0, 1, 7, -0.25f, 0},
   };
   static_assert(sizeof(observed) == 48, "raster v1 packet size");
   directUses = 0;
   for (unsigned mode = 0; mode < 3; mode++) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      D3D10DDI_DEVICEFUNCS table{}; state_fill_table(&table); draw_fill_table(&table);
      accept = mode == 2;
      dev.vk.CmdSetCullMode = [](VkCommandBuffer, VkCullModeFlags v) VKAPI_CALL { observed.cull_mode = v; ++oldCalls; };
      dev.vk.CmdSetFrontFace = [](VkCommandBuffer, VkFrontFace v) VKAPI_CALL { observed.front_face = v; ++oldCalls; };
      dev.vk.CmdSetPolygonModeEXT = [](VkCommandBuffer, VkPolygonMode v) VKAPI_CALL { observed.polygon_mode = v; ++oldCalls; };
      dev.vk.CmdSetDepthBiasEnable = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_bias_enable = v; ++oldCalls; };
      dev.vk.CmdSetDepthBias = [](VkCommandBuffer, float bias, float clamp, float slope) VKAPI_CALL {
         observed.depth_bias = bias; observed.depth_bias_clamp = clamp; observed.slope_bias = slope; ++oldCalls;
      };
      dev.vk.CmdSetDepthClampEnableEXT = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_clamp_enable = v; ++oldCalls; };
      dev.vk.CmdSetDepthClipEnableEXT = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_clip_enable = v; ++oldCalls; };
      if (mode) dev.vk.SetRasterState = [](VkDevice, VkCommandBuffer, uint32_t size, const void *p) VKAPI_CALL -> VkBool32 {
         CHECK(size == sizeof(observed)); memcpy(&observed, p, size); packet = p; ++packedCalls;
         if (p == ownedPacket) ++directUses;
         return accept;
      };
      auto draw = [&](nvk_tgd3d_raster_state want, uint32_t dirty, bool direct) {
         want.depth_clamp_enable &= adapter.vk.caps.depthClamp;
         observed = {1, 48, 1}; packet = nullptr; oldCalls = packedCalls = 0;
         dev.dirty |= dirty; table.pfnDraw({&dev}, 3, 0);
         CHECK(!setErrorCalls && !memcmp(&observed, &want, sizeof(want)));
         CHECK(oldCalls == (accept ? 0u : 7u) && packedCalls == (mode ? 1u : 0u));
         if (mode && ownedPacket) CHECK((packet == ownedPacket) == direct);
      };
      for (unsigned i = 0; i < 3; i++) {
         alignas(RasterizerState) BYTE memory[sizeof(RasterizerState)];
         CHECK(table.pfnCalcPrivateRasterizerStateSize({&dev}, &descriptions[i]) == sizeof(memory));
         table.pfnCreateRasterizerState({&dev}, &descriptions[i], {memory}, {});
         auto *state = reinterpret_cast<RasterizerState *>(memory);
         CHECK(state->encoded.version && !memcmp(&state->encoded, &expected[i], sizeof(observed)));
         ownedPacket = &state->encoded;
         table.pfnSetRasterizerState({&dev}, {memory});
         // Poison only fields owned by this immutable translation. A repeated
         // draw must consume the original packet, not re-translate desc.
         state->desc.CullMode = D3D10_DDI_CULL_NONE;
         state->desc.FillMode = D3D10_DDI_FILL_SOLID;
         state->desc.FrontCounterClockwise = FALSE;
         state->desc.DepthBias = 1234; state->desc.DepthClipEnable = TRUE;
         for (bool cap : {true, false, true}) {
            adapter.vk.caps.depthClamp = cap;
            draw(expected[i], DIRTY_ALL, cap || !expected[i].depth_clamp_enable);
            CHECK(!memcmp(&state->encoded, &expected[i], sizeof(observed)));
         }
         for (unsigned replay = 0; replay < 32; replay++) draw(expected[i], DIRTY_RASTERIZER, true);
         table.pfnDestroyRasterizerState({&dev}, {memory});
         CHECK(!dev.rasterizer && (dev.dirty & DIRTY_RASTERIZER));
         ownedPacket = nullptr; draw(expected[1], DIRTY_ALL, false);
      }
      RasterizerState mutableState{};
      mutableState.desc = descriptions[0]; CHECK(!mutableState.encoded.version);
      dev.rasterizer = &mutableState; ownedPacket = &mutableState.encoded;
      draw(expected[0], DIRTY_ALL, false);
      mutableState.desc = descriptions[2];
      draw(expected[2], DIRTY_RASTERIZER, false);
      static unsigned exactCalls;
      exactCalls = 0;
      adapter.vk.caps.exactUnormDepthBias = true;
      dev.vk.CmdSetDepthBias2EXT = [](VkCommandBuffer, const VkDepthBiasInfoEXT *bias) VKAPI_CALL {
         CHECK(bias && bias->sType == VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT);
         auto *representation = static_cast<const VkDepthBiasRepresentationInfoEXT *>(bias->pNext);
         CHECK(representation && representation->sType == VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT);
         CHECK(representation->depthBiasRepresentation == VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT);
         CHECK(representation->depthBiasExact && !representation->pNext);
         CHECK(bias->depthBiasConstantFactor == observed.depth_bias && bias->depthBiasClamp == observed.depth_bias_clamp &&
               bias->depthBiasSlopeFactor == observed.slope_bias);
         ++exactCalls;
      };
      mutableState.desc = descriptions[1];
      mutableState.exactUnormBias = true;
      for (float factor : {-8192.0f, 2097152.0f, -2097152.0f}) {
         mutableState.depthBiasUnorm = factor;
         auto biased = expected[1]; biased.depth_bias = factor; biased.depth_bias_enable = true;
         draw(biased, DIRTY_RASTERIZER, false);
      }
      CHECK(exactCalls == 3);
      dev.dirty = 0; table.pfnDraw({&dev}, 3, 0);
      CHECK(exactCalls == 3); // Warm draw needs no representation command.
      mutableState.exactUnormBias = false;
      draw(expected[1], DIRTY_RASTERIZER, false);
      CHECK(exactCalls == 3); // Zero/default restores the ordinary packet path.
      mutableState.desc = descriptions[0];
      draw(expected[0], DIRTY_RASTERIZER, false);
      CHECK(exactCalls == 3); // D3D10 integer units still use the original path.
      dev.rasterizer = nullptr; ownedPacket = nullptr;
   }
   CHECK(directUses > 192);
   std::printf("PASS: immutable raster templates %u direct packet reuses; descriptor poison, caps patch, legacy/rejected fallback, DIRTY_ALL and mutable descriptors (CPU substitutes)\n", directUses);
}

static void immutable_depth_contract()
{
   static nvk_tgd3d_depth_stencil_state observed;
   static const void *packet, *ownedPacket;
   static unsigned oldCalls, packedCalls, directUses, patchedUses;
   static bool accept;
   D3D10_DDI_DEPTH_STENCIL_DESC descriptions[3]{};
   auto &a = descriptions[0];
   a.DepthEnable = TRUE; a.DepthWriteMask = D3D10_DDI_DEPTH_WRITE_MASK_ALL;
   a.DepthFunc = D3D10_DDI_COMPARISON_LESS;
   auto &b = descriptions[1]; b = a;
   b.DepthFunc = D3D10_DDI_COMPARISON_GREATER;
   b.StencilEnable = b.FrontEnable = b.BackEnable = TRUE;
   b.StencilReadMask = 0xa5; b.StencilWriteMask = 0x5a;
   b.FrontFace.StencilFailOp = D3D10_DDI_STENCIL_OP_REPLACE;
   b.FrontFace.StencilPassOp = D3D10_DDI_STENCIL_OP_INCR;
   b.FrontFace.StencilDepthFailOp = D3D10_DDI_STENCIL_OP_DECR;
   b.FrontFace.StencilFunc = D3D10_DDI_COMPARISON_EQUAL;
   b.BackFace.StencilFailOp = D3D10_DDI_STENCIL_OP_ZERO;
   b.BackFace.StencilPassOp = D3D10_DDI_STENCIL_OP_INVERT;
   b.BackFace.StencilDepthFailOp = D3D10_DDI_STENCIL_OP_KEEP;
   b.BackFace.StencilFunc = D3D10_DDI_COMPARISON_NOT_EQUAL;
   auto &c = descriptions[2]; c = b;
   c.DepthEnable = c.FrontEnable = FALSE; c.DepthFunc = D3D10_DDI_COMPARISON_FUNC(0);
   c.BackFace.StencilFailOp = D3D10_DDI_STENCIL_OP(0);
   c.BackFace.StencilPassOp = D3D10_DDI_STENCIL_OP(9);
   c.BackFace.StencilDepthFailOp = D3D10_DDI_STENCIL_OP(0);
   c.BackFace.StencilFunc = D3D10_DDI_COMPARISON_FUNC(9);
   c.StencilReadMask = c.StencilWriteMask = 0xff;
   const nvk_tgd3d_depth_stencil_state expected[] = {
      {1, 72, 2, 1, 1, VK_COMPARE_OP_LESS, 0,
       {0, 0, 0, VK_COMPARE_OP_ALWAYS}, {0, 0, 0, VK_COMPARE_OP_ALWAYS}, 0, 0, 0},
      {1, 72, 2, 1, 1, VK_COMPARE_OP_GREATER, 1,
       {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP, VK_COMPARE_OP_EQUAL},
       {VK_STENCIL_OP_ZERO, VK_STENCIL_OP_INVERT, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_NOT_EQUAL}, 0xa5, 0x5a, 0},
      {1, 72, 2, 0, 0, VK_COMPARE_OP_ALWAYS, 1,
       {0, 0, 0, VK_COMPARE_OP_ALWAYS}, {0, 0, 0, VK_COMPARE_OP_ALWAYS}, 0xff, 0xff, 0},
   };
   static_assert(sizeof(observed) == 72);
   directUses = patchedUses = 0;
   for (unsigned mode = 0; mode < 3; ++mode) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      D3D10DDI_DEVICEFUNCS table{}; state_fill_table(&table); draw_fill_table(&table);
      Resource depth; depth.dev = &dev; depth.kind = ResKind::Image;
      depth.storage.image = handle<VkImage>(800); depth.storage.layoutReady = true;
      View dsv; dsv.dev = &dev; dsv.res = &depth; dsv.type = ViewType::DSV;
      dsv.formatFlags = FMT_DEPTH | FMT_STENCIL; dsv.width = dsv.height = 32;
      dsv.cache[0] = {depth.storage.image, handle<VkImageView>(801), false};
      dev.dsv = &dsv; accept = mode == 2;
      dev.vk.CmdSetDepthTestEnable = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_test = v; ++oldCalls; };
      dev.vk.CmdSetDepthWriteEnable = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.depth_write = v; ++oldCalls; };
      dev.vk.CmdSetDepthCompareOp = [](VkCommandBuffer, VkCompareOp v) VKAPI_CALL { observed.depth_compare = v; ++oldCalls; };
      dev.vk.CmdSetStencilTestEnable = [](VkCommandBuffer, VkBool32 v) VKAPI_CALL { observed.stencil_test = v; ++oldCalls; };
      dev.vk.CmdSetStencilOp = [](VkCommandBuffer, VkStencilFaceFlags face, VkStencilOp fail, VkStencilOp pass, VkStencilOp depthFail, VkCompareOp compare) VKAPI_CALL {
         auto *values = face == VK_STENCIL_FACE_FRONT_BIT ? observed.front : observed.back;
         values[0] = fail; values[1] = pass; values[2] = depthFail; values[3] = compare; ++oldCalls;
      };
      dev.vk.CmdSetStencilCompareMask = [](VkCommandBuffer, VkStencilFaceFlags, uint32_t v) VKAPI_CALL { observed.read_mask = v; ++oldCalls; };
      dev.vk.CmdSetStencilWriteMask = [](VkCommandBuffer, VkStencilFaceFlags, uint32_t v) VKAPI_CALL { observed.write_mask = v; ++oldCalls; };
      dev.vk.CmdSetStencilReference = [](VkCommandBuffer, VkStencilFaceFlags, uint32_t v) VKAPI_CALL { observed.reference = v; ++oldCalls; };
      if (mode) dev.vk.SetDepthStencilState = [](VkDevice, VkCommandBuffer, uint32_t size, const void *p) VKAPI_CALL -> VkBool32 {
         CHECK(size == sizeof(observed)); memcpy(&observed, p, size); packet = p; ++packedCalls;
         if (ownedPacket) { if (p == ownedPacket) ++directUses; else ++patchedUses; }
         return accept;
      };
      auto draw = [&](nvk_tgd3d_depth_stencil_state want, UINT flags, UINT reference, uint32_t dirty, bool direct) {
         dsv.dsvFlags = flags; dev.stencilRef = reference;
         if (flags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH) want.depth_write = 0;
         if (flags & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL) want.write_mask = 0;
         want.reference = reference;
         observed = {1, 72, 2}; packet = nullptr; oldCalls = packedCalls = 0;
         dev.dirty |= dirty; table.pfnDraw({&dev}, 3, 0);
         CHECK(!setErrorCalls && !memcmp(&observed, &want, sizeof(want)));
         CHECK(oldCalls == (accept ? 0u : 9u) && packedCalls == (mode ? 1u : 0u));
         if (mode && ownedPacket) CHECK((packet == ownedPacket) == direct);
      };
      for (unsigned i = 0; i < 3; ++i) {
         alignas(DepthStencilState) BYTE memory[sizeof(DepthStencilState)];
         CHECK(table.pfnCalcPrivateDepthStencilStateSize({&dev}, &descriptions[i]) == sizeof(memory));
         table.pfnCreateDepthStencilState({&dev}, &descriptions[i], {memory}, {});
         auto *state = reinterpret_cast<DepthStencilState *>(memory);
         CHECK(!memcmp(&state->encoded, &expected[i], sizeof(observed)));
         table.pfnSetDepthStencilState({&dev}, {memory}, 0); ownedPacket = &state->encoded;
         memset(&state->desc, 0xa5, sizeof(state->desc));
         for (UINT flags : {0u, 1u, 2u, 3u, 0u}) {
            for (UINT reference : {0u, 0x1234u, 0xffffffffu, 0u})
               draw(expected[i], flags, reference, DIRTY_ALL, !flags && !reference);
            CHECK(!memcmp(&state->encoded, &expected[i], sizeof(observed)));
         }
         for (unsigned repeat = 0; repeat < 32; ++repeat)
            draw(expected[i], 0, 0, DIRTY_DEPTH_STENCIL, true);
         table.pfnDestroyDepthStencilState({&dev}, {memory});
         CHECK(!dev.depthStencil && (dev.dirty & DIRTY_DEPTH_STENCIL));
         ownedPacket = nullptr; draw(expected[0], 0, 0x1234, DIRTY_ALL, false);
      }
      DepthStencilState mutableState{}; mutableState.desc = descriptions[1];
      dev.depthStencil = &mutableState; ownedPacket = nullptr;
      draw(expected[1], 3, 1, DIRTY_ALL, false);
      mutableState.desc = descriptions[2]; draw(expected[2], 0, 0, DIRTY_DEPTH_STENCIL, false);
      dev.depthStencil = nullptr; dev.dsv = nullptr;
   }
   CHECK(directUses == 216 && patchedUses == 96);
   std::printf("PASS: immutable depth templates %u direct/%u dynamically patched packets, golden enums, descriptor poison, readonly/ref changes, absent/rejected fallback, DIRTY_ALL and mutable descriptors (CPU substitutes)\n", directUses, patchedUses);
}

static void immutable_blend_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D10DDI_DEVICEFUNCS table{}; state_fill_table(&table);
   const D3D10_DDI_BLEND factors[] = {
      D3D10_DDI_BLEND_ZERO, D3D10_DDI_BLEND_ONE, D3D10_DDI_BLEND_SRC_ALPHA,
      D3D10_DDI_BLEND_SRC1_COLOR, D3D10_DDI_BLEND_INV_SRC1_COLOR,
      D3D10_DDI_BLEND_SRC1_ALPHA, D3D10_DDI_BLEND_INV_SRC1_ALPHA,
   };
   unsigned checks = 0;
   for (unsigned mask = 0; mask < 256; ++mask) {
      for (unsigned slot = 0; slot < 4; ++slot) {
         for (unsigned choice = 0; choice < std::size(factors); ++choice) {
            D3D10_DDI_BLEND_DESC desc{};
            desc.SrcBlend = desc.SrcBlendAlpha = D3D10_DDI_BLEND_ONE;
            desc.DestBlend = desc.DestBlendAlpha = D3D10_DDI_BLEND_ZERO;
            desc.BlendOp = desc.BlendOpAlpha = D3D10_DDI_BLEND_OP_ADD;
            for (unsigned i = 0; i < 8; ++i) desc.BlendEnable[i] = (mask >> i) & 1;
            D3D10_DDI_BLEND *fields[] = {&desc.SrcBlend, &desc.DestBlend, &desc.SrcBlendAlpha, &desc.DestBlendAlpha};
            *fields[slot] = factors[choice];
            alignas(BlendState) BYTE memory[sizeof(BlendState)];
            CHECK(table.pfnCalcPrivateBlendStateSize({&dev}, &desc) == sizeof(memory));
            table.pfnCreateBlendState({&dev}, &desc, {memory}, {});
            auto *state = reinterpret_cast<BlendState *>(memory);
            const bool expected = mask && choice >= 3;
            CHECK(state->dualSourceEncoded && blend_uses_dual_source(state) == expected);
            // Force the opposite descriptor result after immutable creation.
            // Both cached true and cached false must remain independent of it.
            memset(&state->desc, 0, sizeof(state->desc));
            if (!expected) {
               state->desc.BlendEnable[7] = TRUE;
               state->desc.SrcBlend = D3D10_DDI_BLEND_SRC1_COLOR;
            }
            CHECK(blend_uses_dual_source(state) == expected); ++checks;
            table.pfnDestroyBlendState({&dev}, {memory});
         }
      }
   }
   CHECK(!blend_uses_dual_source(nullptr));
   BlendState mutableState{};
   mutableState.desc.SrcBlend = D3D10_DDI_BLEND_SRC1_ALPHA;
   CHECK(!blend_uses_dual_source(&mutableState));
   mutableState.desc.BlendEnable[4] = TRUE;
   CHECK(blend_uses_dual_source(&mutableState));
   mutableState.desc.SrcBlend = D3D10_DDI_BLEND_ONE;
   CHECK(!blend_uses_dual_source(&mutableState));
   CHECK(!setErrorCalls);
   std::printf("PASS: immutable blend dual-source %u cached descriptor-independent checks, all enable masks/factor positions, null/recreation and mutable fallback (CPU substitutes)\n", checks);
}

static void packed_additional_contract()
{
   static unsigned oldDepth, oldBlend, packedDepth, packedBlend;
   static bool accept;
   static nvk_tgd3d_depth_stencil_state ds;
   static nvk_tgd3d_single_blend_state bs;
   for (unsigned mode=0;mode<3;mode++) {
      reset(); Adapter adapter; Device dev; init_device(dev,&adapter);
      Shader vs; Resource target; View view; draw_fixture(dev,vs,target,view);
      D3D10DDI_DEVICEFUNCS t;draw_fill_table(&t);
      oldDepth=oldBlend=packedDepth=packedBlend=0;accept=mode==2;
      dev.vk.CmdSetDepthTestEnable=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetDepthWriteEnable=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetDepthCompareOp=[](VkCommandBuffer,VkCompareOp) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilTestEnable=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilOp=[](VkCommandBuffer,VkStencilFaceFlags,VkStencilOp,VkStencilOp,VkStencilOp,VkCompareOp) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilCompareMask=[](VkCommandBuffer,VkStencilFaceFlags,uint32_t) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilWriteMask=[](VkCommandBuffer,VkStencilFaceFlags,uint32_t) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetStencilReference=[](VkCommandBuffer,VkStencilFaceFlags,uint32_t) VKAPI_CALL {oldDepth++;};
      dev.vk.CmdSetLogicOpEnableEXT=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetLogicOpEXT=[](VkCommandBuffer,VkLogicOp) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetColorBlendEnableEXT=[](VkCommandBuffer,uint32_t,uint32_t,const VkBool32 *) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetColorBlendEquationEXT=[](VkCommandBuffer,uint32_t,uint32_t,const VkColorBlendEquationEXT *) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetColorWriteMaskEXT=[](VkCommandBuffer,uint32_t,uint32_t,const VkColorComponentFlags *) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetBlendConstants=[](VkCommandBuffer,const float *) VKAPI_CALL {oldBlend++;};
      dev.vk.CmdSetAlphaToCoverageEnableEXT=[](VkCommandBuffer,VkBool32) VKAPI_CALL {oldBlend++;};
      if (mode) {
         dev.vk.SetDepthStencilState=[](VkDevice d,VkCommandBuffer c,uint32_t size,const void *p) VKAPI_CALL -> VkBool32 {
            CHECK(d==handle<VkDevice>(1)&&c&&size==sizeof(ds));memcpy(&ds,p,size);packedDepth++;
            CHECK(ds.version==1&&ds.size==sizeof(ds)&&ds.groups==2);return accept;
         };
         dev.vk.SetSingleBlendState=[](VkDevice d,VkCommandBuffer c,uint32_t size,const void *p) VKAPI_CALL -> VkBool32 {
            CHECK(d==handle<VkDevice>(1)&&c&&size==sizeof(bs));memcpy(&bs,p,size);packedBlend++;
            CHECK(bs.version==1&&bs.size==sizeof(bs)&&bs.groups==4);return accept;
         };
      }
      t.pfnDraw({&dev},3,0);
      CHECK(!setErrorCalls&&oldDepth==(accept?0u:9u)&&oldBlend==(accept?0u:6u));
      CHECK(packedDepth==(mode?1u:0u)&&packedBlend==(mode?1u:0u));
      if(mode) CHECK(ds.depth_test&&ds.depth_write&&ds.depth_compare==VK_COMPARE_OP_LESS&&!ds.stencil_test&&
                     !bs.logic_enable&&!bs.blend_enable&&!bs.coverage_enable&&bs.write_mask==15);
      t.pfnDraw({&dev},3,0);
      CHECK(oldDepth==(accept?0u:9u)&&oldBlend==(accept?0u:6u)&&packedDepth==(mode?1u:0u)&&packedBlend==(mode?1u:0u));
      DepthStencilState depth={};depth.desc.DepthEnable=depth.desc.StencilEnable=TRUE;
      depth.desc.DepthWriteMask=D3D10_DDI_DEPTH_WRITE_MASK_ALL;depth.desc.DepthFunc=D3D10_DDI_COMPARISON_GREATER;
      depth.desc.FrontEnable=depth.desc.BackEnable=TRUE;
      depth.desc.FrontFace={D3D10_DDI_STENCIL_OP_REPLACE,D3D10_DDI_STENCIL_OP_INCR,D3D10_DDI_STENCIL_OP_DECR,D3D10_DDI_COMPARISON_EQUAL};
      depth.desc.BackFace={D3D10_DDI_STENCIL_OP_ZERO,D3D10_DDI_STENCIL_OP_INVERT,D3D10_DDI_STENCIL_OP_KEEP,D3D10_DDI_COMPARISON_NOT_EQUAL};
      depth.desc.StencilReadMask=0xa5;depth.desc.StencilWriteMask=0x5a;
      dev.depthStencil=&depth;dev.stencilRef=0x1234;dev.dirty=DIRTY_DEPTH_STENCIL;
      t.pfnDraw({&dev},3,0);CHECK(oldDepth==(accept?0u:18u)&&packedDepth==(mode?2u:0u));
      if(mode) CHECK(ds.depth_compare==VK_COMPARE_OP_GREATER&&ds.stencil_test&&ds.reference==0x1234&&ds.read_mask==0xa5&&ds.write_mask==0x5a&&ds.front[0]==VK_STENCIL_OP_REPLACE&&ds.back[0]==VK_STENCIL_OP_ZERO);
      BlendState blend={};blend.logicOpEnabled=true;blend.logicOp=VK_LOGIC_OP_XOR;
      blend.desc.BlendEnable[0]=TRUE;blend.desc.RenderTargetWriteMask[0]=0xd;blend.desc.AlphaToCoverageEnable=TRUE;
      blend.equations[0]={VK_BLEND_FACTOR_SRC_ALPHA,VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,VK_BLEND_OP_ADD,VK_BLEND_FACTOR_ONE,VK_BLEND_FACTOR_ZERO,VK_BLEND_OP_MAX};
      dev.blend=&blend;dev.blendFactor[0]=0.25f;view.formatFlags=FMT_UINT|FMT_ALPHA_ONE;dev.dirty=DIRTY_BLEND;
      t.pfnDraw({&dev},3,0);CHECK(oldBlend==(accept?0u:13u)&&packedBlend==(mode?2u:0u));
      if(mode) CHECK(bs.logic_enable&&bs.logic_op==VK_LOGIC_OP_XOR&&!bs.blend_enable&&bs.write_mask==5&&bs.coverage_enable&&bs.constants[0]==0.25f&&bs.equation[0]==VK_BLEND_FACTOR_SRC_ALPHA);
      dev.rtv[1]=&view;dev.boundColorCount=2;dev.dirty=DIRTY_BLEND;
      const unsigned beforeMrt=oldBlend;t.pfnDraw({&dev},3,0);
      CHECK(oldBlend==beforeMrt+7&&packedBlend==(mode?2u:0u));
      dev.boundColorCount=0;dev.dirty=DIRTY_BLEND;
      const unsigned beforeZero=oldBlend;t.pfnDraw({&dev},3,0);
      CHECK(oldBlend==beforeZero+4&&packedBlend==(mode?2u:0u));
      dev.rtv[1]=nullptr;dev.boundColorCount=1;dev.dirty=DIRTY_ALL;
      t.pfnDraw({&dev},3,0);
      CHECK(!setErrorCalls&&packedDepth==(mode?3u:0u)&&packedBlend==(mode?3u:0u));
      dev.depthStencil=nullptr;dev.blend=nullptr;
   }
   std::puts("PASS: depth 9 to 1 and single-blend 6/7 to 1, defaults/changes/clean/rejection, integer/X8 masks, MRT/zero fallback and full invalidation");
}

static void independent_blend_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
   D3D11_1DDI_DEVICEFUNCS table; device_fill_table11(&table);
   static VkColorBlendEquationEXT emitted[8];
   static VkBool32 enables[8];
   static VkColorComponentFlags masks[8];
   static unsigned calls, count;
   calls = count = 0;
   dev.vk.CmdSetColorBlendEquationEXT = [](VkCommandBuffer, UINT first, UINT n, const VkColorBlendEquationEXT *p) VKAPI_CALL {
      CHECK(!first && n <= 8); count = n; ++calls; memcpy(emitted, p, n * sizeof(*p));
   };
   dev.vk.CmdSetColorBlendEnableEXT = [](VkCommandBuffer, UINT first, UINT n, const VkBool32 *p) VKAPI_CALL {
      CHECK(!first && n <= 8); memcpy(enables, p, n * sizeof(*p));
   };
   dev.vk.CmdSetColorWriteMaskEXT = [](VkCommandBuffer, UINT first, UINT n, const VkColorComponentFlags *p) VKAPI_CALL {
      CHECK(!first && n <= 8); memcpy(masks, p, n * sizeof(*p));
   };
   D3D11_1_DDI_BLEND_DESC desc = {};
   desc.IndependentBlendEnable = TRUE;
   for (UINT i = 0; i < 8; ++i) {
      auto &t = desc.RenderTarget[i];
      t.BlendEnable = i != 3;
      t.SrcBlend = i & 1 ? D3D10_DDI_BLEND_SRC_ALPHA : D3D10_DDI_BLEND_BLEND_FACTOR;
      t.DestBlend = D3D10_DDI_BLEND_ONE;
      t.BlendOp = i & 1 ? D3D10_DDI_BLEND_OP_ADD : D3D10_DDI_BLEND_OP_SUBTRACT;
      t.SrcBlendAlpha = D3D10_DDI_BLEND_ONE;
      t.DestBlendAlpha = D3D10_DDI_BLEND_ZERO;
      t.BlendOpAlpha = D3D10_DDI_BLEND_OP_MAX;
      t.RenderTargetWriteMask = i + 1;
      dev.rtv[i] = &view;
   }
   dev.boundColorCount = 8;
   alignas(BlendState) unsigned char memory[sizeof(BlendState)];
   table.pfnCreateBlendState({&dev}, &desc, {memory}, {});
   const FLOAT factors[4] = {.25f, .5f, .75f, 1.f};
   table.pfnSetBlendState({&dev}, {memory}, factors, ~0u);
   table.pfnDraw({&dev}, 3, 0);
   CHECK(!setErrorCalls && count == 8 && calls == 1);
   for (UINT i = 0; i < 8; ++i) {
      CHECK(enables[i] == (i != 3) && masks[i] == i + 1);
      CHECK(emitted[i].srcColorBlendFactor == (i & 1 ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_CONSTANT_COLOR));
      CHECK(emitted[i].colorBlendOp == (i & 1 ? VK_BLEND_OP_ADD : VK_BLEND_OP_SUBTRACT));
      CHECK(emitted[i].alphaBlendOp == VK_BLEND_OP_MAX);
   }
   // Same immutable state retains the clean-draw fast path. Changing the
   // target count must emit that target's own equation again.
   table.pfnDraw({&dev}, 3, 0); CHECK(calls == 1);
   dev.boundColorCount = 1; dev.dirty |= DIRTY_BLEND;
   table.pfnDraw({&dev}, 3, 0);
   CHECK(calls == 2 && count == 1 && emitted[0].srcColorBlendFactor == VK_BLEND_FACTOR_CONSTANT_COLOR);
   table.pfnDestroyBlendState({&dev}, {memory});
   CHECK(!dev.blend && (dev.dirty & DIRTY_BLEND));
   table.pfnDraw({&dev}, 3, 0);
   CHECK(calls == 3 && !enables[0] && masks[0] == 15 && emitted[0].srcColorBlendFactor == VK_BLEND_FACTOR_ONE);
   CHECK(!setErrorCalls);
   std::puts("PASS: independent MRT DDI creation/bind/draw, eight equations/enables/masks, clean reuse, count change and destroyed-state defaults (CPU substitutes)");
}

static void msaa_resolve_write_batches()
{
   for (bool failSplit : {false, true}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      D3D11_1DDI_DEVICEFUNCS table; device_fill_table11(&table);
      Resource src, dst[17];
      src.dev = &dev; src.kind = ResKind::Image;
      src.width = src.height = 16; src.samples = VK_SAMPLE_COUNT_4_BIT;
      src.format = DXGI_FORMAT_R8G8B8A8_UNORM; src.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
      src.storage.image = handle<VkImage>(0x900); src.storage.layoutReady = true;
      for (UINT i = 0; i < 17; ++i) {
         dst[i].dev = &dev; dst[i].kind = ResKind::Image; dst[i].width = dst[i].height = 16;
         dst[i].format = src.format; dst[i].vkFormat = src.vkFormat;
         dst[i].storage.image = handle<VkImage>(0x1000 + i); dst[i].storage.layoutReady = true;
         dst[i].storage.writtenAllocation = 200 + i;
      }
      static UINT resolves;
      resolves = 0;
      dev.vk.CmdResolveImage2 = [](VkCommandBuffer, const VkResolveImageInfo2 *r) VKAPI_CALL {
         CHECK(r->srcImage == handle<VkImage>(0x900) && r->regionCount == 1 && !r->pNext);
         CHECK(r->pRegions[0].extent.width == 16 && r->pRegions[0].extent.height == 16);
         ++resolves;
      };
      auto resolve = [&](UINT i) {
         table.pfnResourceResolveSubresource({&dev}, {&dst[i]}, 0, {&src}, 0, src.format);
      };
      for (UINT i = 0; i < 16; ++i) resolve(i);
      CHECK(resolves == 16 && !submissions && dev.writtenCount == 16 && !setErrorCalls);
      failAt = failSplit ? 2 : 0;
      resolve(16);
      CHECK(submissions == 1 && writtenBatches.size() == 1 && writtenBatches[0].size() == 16);
      for (UINT i = 0; i < 16; ++i)
         CHECK(writtenBatches[0][i] == 200 + i && dst[i].storage.lastUse == 1);
      CHECK(!completedValue && !cpuWaits && !cpuSignals);
      if (failSplit) {
         CHECK(FAILED(dev.lost) && setErrorCalls && resolves == 16 && !dst[16].storage.lastUse);
         CHECK(src.storage.lastUse == 1);
      } else {
         CHECK(!setErrorCalls && resolves == 17 && dev.writtenCount == 1 && dev.writtenAllocations[0] == 216);
         CHECK(src.storage.lastUse == 2 && dst[16].storage.lastUse == 2);
         resolve(16); // The same backing consumes no second write-list entry.
         CHECK(resolves == 18 && dev.writtenCount == 1);
         CHECK(flush(&dev, false) == S_OK && submissions == 2 && writtenBatches.size() == 2);
         CHECK(writtenBatches[1] == std::vector<uint32_t>({216}) && !dev.writtenCount);
         CHECK(!completedValue && !cpuWaits && !cpuSignals);
      }
   }
   std::puts("PASS: MSAA resolves split displayable writes16/1 before source-use publication, deduplicate backing and stop on failed prefix submission without fake completion (CPU substitutes)");
}

static void msaa_draw_resolve_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
   auto &caps = adapter.vk.caps;
   caps.sampleLocations = true; caps.tirMsrtSamples = 14; caps.typedResolve = true;
   D3D11_1DDI_DEVICEFUNCS t; device_fill_table11(&t);
   Shader ps; ps.dev = &dev; ps.stage = STAGE_PS; ps.sampleKey = PS_SAMPLES_BITS | PS_FORCED_SINGLE_COVERAGE_BIT;
   const uint64_t fourKey = UINT64_C(3) << 32;
   ps.variants.push_back({fourKey, handle<VkShaderEXT>(910)});
   ps.variants.push_back({fourKey | PS_FORCED_SINGLE_COVERAGE_BIT, handle<VkShaderEXT>(911)});
   dev.stage[STAGE_PS].shader = &ps;
   static VkShaderEXT expectedPs;
   expectedPs = handle<VkShaderEXT>(910);
   dev.vk.CmdBindShadersEXT = [](VkCommandBuffer, UINT n, const VkShaderStageFlagBits *stages,
                               const VkShaderEXT *shaders) VKAPI_CALL {
      for (UINT i = 0; i < n; ++i)
         if (stages[i] == VK_SHADER_STAGE_FRAGMENT_BIT) CHECK(shaders[i] == expectedPs);
   };
   static UINT rasterSamples, outputMask, forced, locationCount, resolves, destroyed;
   static bool locationEnable, typed;
   rasterSamples = outputMask = forced = locationCount = resolves = destroyed = 0;
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
      const auto *p = static_cast<const nvk_tir_rendering_info *>(info->pNext);
      forced = p ? p->rasterSamples : 0;
   };
   dev.vk.CmdSetRasterizationSamplesEXT = [](VkCommandBuffer, VkSampleCountFlagBits n) VKAPI_CALL {rasterSamples = n;};
   dev.vk.CmdSetSampleMaskEXT = [](VkCommandBuffer, VkSampleCountFlagBits n, const VkSampleMask *mask) VKAPI_CALL {CHECK(n == rasterSamples); outputMask = *mask;};
   dev.vk.CmdSetSampleLocationsEnableEXT = [](VkCommandBuffer, VkBool32 b) VKAPI_CALL {locationEnable = b;};
   dev.vk.CmdSetSampleLocationsEXT = [](VkCommandBuffer, const VkSampleLocationsInfoEXT *info) VKAPI_CALL {
      CHECK(info->sampleLocationGridSize.width == 1 && info->sampleLocationGridSize.height == 1);
      locationCount = info->sampleLocationsCount;
      for (UINT i = 0; i < locationCount; ++i) CHECK(info->pSampleLocations[i].x == .5f && info->pSampleLocations[i].y == .5f);
   };
   target.samples = VK_SAMPLE_COUNT_4_BIT;
   t.pfnDraw({&dev}, 3, 0); CHECK(!setErrorCalls && rasterSamples == 4 && !forced && !locationEnable);
   RasterizerState legacy{}; legacy.legacyCenterSamples = true;
   t.pfnSetRasterizerState({&dev}, {&legacy});
   t.pfnDraw({&dev}, 3, 0); CHECK(!setErrorCalls && locationEnable && locationCount == 4 && !target.centeredSamples);
   legacy.legacyCenterSamples = false; dev.dirty |= DIRTY_RASTERIZER;
   t.pfnDraw({&dev}, 3, 0); CHECK(!locationEnable && !forced && rasterSamples == 4);
   t.pfnSetRasterizerState({&dev}, {});
   end_rendering(&dev); target.centeredSamples = true;
   t.pfnDraw({&dev}, 3, 0); CHECK(locationEnable && locationCount == 4);
   RasterizerState rs{}; rs.forceSampleCount = true;
   t.pfnSetRasterizerState({&dev}, {&rs});
   FLOAT factors[4]{};t.pfnSetBlendState({&dev}, {}, factors, 2);
   expectedPs = handle<VkShaderEXT>(911);
   t.pfnDraw({&dev}, 3, 0); CHECK(!setErrorCalls && rasterSamples == 4 && forced == 1 && outputMask == 2);
   CHECK(dev.stage[STAGE_PS].bound == expectedPs);
   t.pfnSetRasterizerState({&dev}, {});
   expectedPs = handle<VkShaderEXT>(910);
   t.pfnDraw({&dev}, 3, 0); CHECK(!forced && rasterSamples == 4);
   CHECK(dev.stage[STAGE_PS].bound == expectedPs);
   dev.vk.CmdResolveImage2 = [](VkCommandBuffer, const VkResolveImageInfo2 *r) VKAPI_CALL {
      ++resolves;CHECK(r->srcImage == handle<VkImage>(800) && r->dstImage == handle<VkImage>(801));
      CHECK(r->regionCount == 1 && r->pRegions[0].srcSubresource.baseArrayLayer == 1 &&
            r->pRegions[0].dstSubresource.baseArrayLayer == 0 && r->pRegions[0].extent.width == 16 && r->pRegions[0].extent.height == 16);
      const auto *f = static_cast<const nvk_resolve_format_info *>(r->pNext);typed = f != nullptr;
      if (f) CHECK(f->sType == VK_STRUCTURE_TYPE_NVK_RESOLVE_FORMAT_INFO_MESA && f->format == VK_FORMAT_R8G8B8A8_SRGB);
   };
   Resource src, dst;src.dev = dst.dev = &dev;src.kind = dst.kind = ResKind::Image;
   src.width = src.height = dst.width = dst.height = 16;src.arraySize = 2;
   src.samples = VK_SAMPLE_COUNT_4_BIT;src.format = dst.format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
   src.vkFormat = dst.vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
   src.aspects = dst.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   src.storage.image = handle<VkImage>(800);dst.storage.image = handle<VkImage>(801);
   src.storage.layoutReady = dst.storage.layoutReady = true;
   const unsigned errorsBefore = setErrorCalls;
   t.pfnResourceResolveSubresource({&dev}, {&dst}, 0, {&src}, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
   CHECK(resolves == 1 && !typed && setErrorCalls == errorsBefore);
   t.pfnResourceResolveSubresource({&dev}, {&dst}, 0, {&src}, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
   CHECK(resolves == 2 && typed && src.storage.lastUse == dev.recordingSeq() && dst.storage.lastUse == dev.recordingSeq());
   CHECK(src.storage.lastUse && dst.storage.writeSerial && !cpuWaits && !cpuSignals);
   t.pfnResourceResolveSubresource({&dev}, {&dst}, 1, {&src}, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
   CHECK(resolves == 2 && setErrorCalls == errorsBefore + 1);
   caps.typedResolve = false;
   t.pfnResourceResolveSubresource({&dev}, {&dst}, 0, {&src}, 1, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
   CHECK(resolves == 2 && setErrorCalls == errorsBefore + 2);
   t.pfnResourceCopy({&dev}, {&dst}, {&src});CHECK(resolves == 2 && setErrorCalls == errorsBefore + 3);
   D3D10DDI_MAPPED_SUBRESOURCE map{};
   t.pfnStagingResourceMap({&dev}, {&src}, 0, D3D10_DDI_MAP_READ, 0, &map);
   CHECK(!map.pData && setErrorCalls == errorsBefore + 4);
   dev.vk.DestroyImage = [](VkDevice, VkImage, const VkAllocationCallbacks *) VKAPI_CALL {++destroyed;};
   storage_destroy(&dev, src.storage, false);storage_destroy(&dev, dst.storage, false);
   CHECK(!destroyed);completedValue = dev.recordingSeq();retire(&dev);CHECK(destroyed == 2);
   // Draw's existing void-DDI contract reports only device removal. Keep
   // this failure last; subsequent valid operations need a different device.
   Resource mismatch; mismatch.dev = &dev; mismatch.kind = ResKind::Image;
   mismatch.samples = VK_SAMPLE_COUNT_8_BIT; mismatch.storage.image = handle<VkImage>(802);
   View other = view; other.res = &mismatch;
   end_rendering(&dev);dev.rtv[1] = &other;
   const unsigned errorsBeforeDraw = setErrorCalls;
   t.pfnDraw({&dev}, 3, 0);
   CHECK(setErrorCalls == errorsBeforeDraw + 1 && lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && !dev.rendering);
   std::puts("PASS: MSAA draw/center/Forced1 state transitions and full output mask, typed resolve subresources, mismatches, map rejection and real completion-owned retirement (CPU substitutes)");
}

static void missing_draw_buffer_contract();

static void indirect_draw_contract()
{
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   for (bool indexed : {false, true}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      Chunk chunk; chunk.buffer = handle<VkBuffer>(500); chunk.size = 512; chunk.live = 1;
      Resource args; args.dev = &dev; args.size = 64; args.slice = {&chunk, 256, 64};
      args.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
      dev.indexBuffer = &args;
      /* Deliberately no CPU mapping: any argument readback would be invalid. */
      drawCalls = 0;
      dev.vk.CmdDrawIndirect = [](VkCommandBuffer, VkBuffer b, VkDeviceSize offset, UINT count, UINT stride) VKAPI_CALL {
         CHECK(b == handle<VkBuffer>(500) && offset == 304 && count == 1 && stride == 16 && barriers);
         ++drawCalls;
      };
      dev.vk.CmdDrawIndexedIndirect = [](VkCommandBuffer, VkBuffer b, VkDeviceSize offset, UINT count, UINT stride) VKAPI_CALL {
         CHECK(b == handle<VkBuffer>(500) && offset == 300 && count == 1 && stride == 20 && barriers);
         ++drawCalls;
      };
      dev.vk.MapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **) VKAPI_CALL {
         CHECK(false); return VK_ERROR_MEMORY_MAP_FAILED;
      };
      CHECK(cmd_draw(&dev)); buffer_written(&dev);
      auto draw = indexed ? t.pfnDrawIndexedInstancedIndirect : t.pfnDrawInstancedIndirect;
      draw({&dev}, {&args}, indexed ? 44 : 48);
      CHECK(drawCalls == 1 && !setErrorCalls && !cpuWaits && !cpuSignals && args.sliceLastUse == 1);
      CHECK(dev.barrierSerial >= dev.bufferWriteSerial);
      slice_release(&dev, args.slice, args.sliceLastUse); args.slice = {};
      retire(&dev); CHECK(!chunk.live && waiting_slices(dev) == 1 && !dev.idleChunks);
      dev.submitted = completedValue = 1;
      retire(&dev); CHECK(dev.idleChunks == &chunk && !waiting_slices(dev) && !cpuWaits);
   }
   for (unsigned invalid = 0; invalid < 8; ++invalid) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
      Chunk chunk; chunk.buffer = handle<VkBuffer>(500);
      Resource args; args.dev = &dev; args.size = 64; args.slice = {&chunk, 0, 64};
      args.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
      UINT offset = 0;
      switch (invalid) {
      case 0: offset = 1; break;
      case 1: offset = 52; break;
      case 2: offset = UINT32_MAX - 3; break;
      case 3: args.misc = 0; break;
      case 4: args.dev = nullptr; break;
      case 5: args.slice = {}; break;
      case 6: args.slice.size = 12; break;
      case 7: adapter.vk.caps.drawIndirectFirstInstance = false; break;
      }
      t.pfnDrawInstancedIndirect({&dev}, {&args}, offset);
      CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED && !dev.cmd && !args.sliceLastUse);
      t.pfnDrawInstancedIndirect({&dev}, {&args}, 0);
      CHECK(setErrorCalls == 1 && !cpuWaits);
   }
   missing_draw_buffer_contract();
   std::puts("PASS: indirect draw uses GPU-only arguments with bounds/flags/features checked, write ordering and completion-based retirement; no CPU readback (CPU control)");
}

/* NVK gets buffers for what it draws from and captures into, made when it
 * first needs them. Without one there is no draw, and the device is lost. */
static void missing_draw_buffer_contract()
{
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   enum { Arguments, IndexedArguments, Automatic, Target, Counter, Cases };
   for (unsigned what = 0; what < Cases; ++what) for (const bool missing : {false, true}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      adapter.vk.caps.transformFeedback = true;
#define X(n) if (!std::strncmp(#n, "Cmd", 3)) dev.vk.n = Recorded<PFN_vk##n, command_names::n>::call;
      TGD3D_VK_DEVICE_FUNCS(X)
      TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
      Shader vs, gs; Resource target; View view; draw_fixture(dev, vs, target, view);
      Chunk named, other; named.buffer = handle<VkBuffer>(500);
      if (!missing) other.buffer = handle<VkBuffer>(501); // Nor is there any memory which one could be for.
      Resource indices, data; indices.dev = data.dev = &dev; indices.size = data.size = 64; indices.slice = {&named, 128, 64};
      data.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS; data.soVertexStride = 16;
      data.slice = {what == Automatic || what == Counter ? &named : &other, 0, 64};
      data.soCounter = {what == Target ? &named : &other, 64, 4};
      gs.dev = &dev; gs.stage = STAGE_GS; gs.variants.push_back({0, handle<VkShaderEXT>(603)});
      gs.so = std::make_shared<StreamOutput>(StreamOutput{{}, 16, false});
      commands.clear();
      switch (what) {
      case Arguments: t.pfnDrawInstancedIndirect({&dev}, {&data}, 0); break;
      case IndexedArguments: dev.indexBuffer = &indices; t.pfnDrawIndexedInstancedIndirect({&dev}, {&data}, 0); break;
      case Automatic: dev.vb[0] = {&data, 0, 16}; t.pfnDrawAuto({&dev}); break;
      default: dev.stage[STAGE_GS].shader = &gs; dev.soTargets[0] = &data; t.pfnDraw({&dev}, 3, 0); break;
      }
      const auto recorded = [&](const char *part) {
         return std::count_if(commands.begin(), commands.end(), [&](const std::string &name) { return name.find(part) != name.npos; });
      };
      CHECK(recorded("CmdBeginRendering") == 1 && recorded("CmdDraw") == !missing);
      CHECK(recorded("TransformFeedback") == (what < Target || missing ? 0 : 3) && !other.buffer == missing);
      CHECK(setErrorCalls == missing && FAILED(dev.lost) == missing && (!missing || lastError == D3DDDIERR_DEVICEREMOVED));
      dev.stage[STAGE_GS].shader = nullptr; gs.variants.clear(); cmd_destroy(&dev);
   }
   std::puts("PASS: indirect draws, DrawAuto and stream output without a buffer of NVK's draw nothing and remove the device (CPU control)");
}

/* Shaders may read the depth target while no draw writes it. Only what
 * changes it has to wait for them, and they for that. */
static void sampled_depth_contract(bool direct = false)
{
   using Commands = std::vector<std::string>;
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   if (direct) {
      auto &binding = dev.vk.Binding; binding.owner = dev.vkdev;
      binding.set_handles = [](VkCommandBuffer, uint32_t, uint32_t, const uint32_t *) VKAPI_CALL { };
      binding.set_constant_buffers = [](VkCommandBuffer, uint32_t, uint32_t, const nvk_tgd3d_constant_buffer *) VKAPI_CALL { };
      binding.get_sampler_handle = [](VkSampler) VKAPI_CALL { return 1u << 20; };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
         *out = handle<VkSampler>(1); return VK_SUCCESS;
      };
   }
   adapter.vk.caps.maxFramebufferWidth = adapter.vk.caps.maxFramebufferHeight = 1024;
#define X(n) if (!std::strncmp(#n, "Cmd", 3)) dev.vk.n = Recorded<PFN_vk##n, command_names::n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   struct Pass { VkRenderingAttachmentInfo depth, stencil; };
   static std::vector<Pass> passes;
   passes.clear();
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
      commands.push_back("CmdBeginRendering");
      passes.push_back({*info->pDepthAttachment, info->pStencilAttachment ? *info->pStencilAttachment : VkRenderingAttachmentInfo{}});
   };
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *,
                                        const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
   };
   dev.framePools.push_back(handle<VkDescriptorPool>(200));
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(300 + descriptorSets++); return VK_SUCCESS;
   };
   CHECK(device_layouts_create(&dev) == S_OK);
   D3D10DDI_DEVICEFUNCS table = {};
   draw_fill_table(&table); state_fill_table(&table); shader_fill_table(&table);
   const D3D10DDI_HDEVICE h = {&dev};
   Shader vs, plain, reader; // Only the reader looks at textures, the depth first.
   for (Shader *shader : {&vs, &plain, &reader}) {
      shader->dev = &dev; shader->stage = shader == &vs ? STAGE_VS : STAGE_PS;
      shader->variants.push_back({0, handle<VkShaderEXT>(600 + (shader == &plain) + 2 * (shader == &reader))});
   }
   reader.srvMask[0] = 1 << 0 | 1 << 1; reader.srvKind[0] = reader.srvKind[1] = 5;
   Resource target, depth, textures[2]; View rtv, dsvs[4], onlyDepth, srvs[3];
   auto view = [&](View &v, Resource &res, ViewType type, UINT flags = 0, uint16_t format = 0) {
      res.dev = &dev; res.kind = ResKind::Image; res.samples = VK_SAMPLE_COUNT_1_BIT;
      res.storage.image = handle<VkImage>(uintptr_t(&res)); res.storage.layoutReady = true;
      v.dev = &dev; v.res = &res; v.type = type; v.width = v.height = 32; v.layers = 1; v.dsvFlags = flags; v.formatFlags = format;
      v.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      v.cache[0] = {res.storage.image, handle<VkImageView>(uintptr_t(&v)), false, 1};
   };
   constexpr UINT noDepth = D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH, noStencil = D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL;
   view(rtv, target, ViewType::RTV);
   for (UINT flags = 0; flags < 4; ++flags) view(dsvs[flags], depth, ViewType::DSV, flags, FMT_DEPTH | FMT_STENCIL);
   view(onlyDepth, depth, ViewType::DSV, noDepth, FMT_DEPTH);
   view(srvs[0], depth, ViewType::SRV); view(srvs[1], textures[0], ViewType::SRV); view(srvs[2], textures[1], ViewType::SRV);
   enum { Test, Depth, Stencil, Keep, Masked, Off, States };
   DepthStencilState states[States] = {};
   for (UINT i = 0; i < States; ++i) {
      auto &d = states[i].desc;
      d.DepthEnable = i != Off; d.DepthFunc = D3D10_DDI_COMPARISON_LESS_EQUAL;
      d.DepthWriteMask = i == Depth || i == Off ? D3D10_DDI_DEPTH_WRITE_MASK_ALL : D3D10_DDI_DEPTH_WRITE_MASK_ZERO;
      d.StencilEnable = i == Stencil || i == Keep || i == Masked; d.StencilWriteMask = i == Masked ? 0 : 0xf0;
      const auto pass = i == Keep ? D3D10_DDI_STENCIL_OP_KEEP : D3D10_DDI_STENCIL_OP_REPLACE;
      d.FrontEnable = d.BackEnable = TRUE;
      d.FrontFace = {D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_COMPARISON_ALWAYS};
      d.BackFace = {D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_STENCIL_OP_KEEP, pass, D3D10_DDI_COMPARISON_ALWAYS};
   }
   auto targets = [&](View *dsv) { D3D10DDI_HRENDERTARGETVIEW r{&rtv}; table.pfnSetRenderTargets(h, &r, 1, 7, {dsv}); };
   auto state = [&](UINT i) { table.pfnSetDepthStencilState(h, {&states[i]}, 0); };
   auto shader = [&](Shader *ps) { table.pfnPsSetShader(h, {ps}); };
   auto srv = [&](UINT slot, View *v) { D3D10DDI_HSHADERRESOURCEVIEW r{v}; table.pfnPsSetShaderResources(h, slot, 1, &r); };
   auto draw = [&] { commands.clear(); table.pfnDraw(h, 3, 0); CHECK(!setErrorCalls); return commands; };
   auto has = [&](const Commands &list, const char *name) { return std::count(list.begin(), list.end(), name) == 1; };
   // How a draw went on: in the pass, or in one of its own after waiting.
   auto same_pass = [&] { const auto l = draw(); return dev.rendering && l.back() == "CmdDraw" && !has(l, "CmdBeginRendering") && !has(l, "CmdPipelineBarrier2"); };
   auto new_pass = [&] { const auto l = draw(); return l.back() == "CmdDraw" && l.front() == "CmdEndRendering" && has(l, "CmdPipelineBarrier2") && has(l, "CmdBeginRendering"); };
   const Commands one{"CmdDraw"};
   auto stored = [&](VkAttachmentStoreOp depth, VkAttachmentStoreOp stencil) { return passes.back().depth.storeOp == depth && passes.back().stencil.storeOp == stencil; };
   auto loaded = [&](const Pass &p, VkAttachmentLoadOp op) { return p.depth.loadOp == op && p.stencil.loadOp == op; };
   constexpr auto STORE = VK_ATTACHMENT_STORE_OP_STORE, NONE = VK_ATTACHMENT_STORE_OP_NONE;
   const D3D10_DDI_VIEWPORT viewport{0, 0, 32, 32, 0, 1}; table.pfnSetViewports(h, 1, 15, &viewport);
   table.pfnVsSetShader(h, {&vs}); shader(&reader); srv(0, &srvs[0]); srv(1, &srvs[1]);

   // The view allows no writes, whatever the state asks for.
   targets(&dsvs[noDepth | noStencil]); state(Depth);
   uint64_t written = depth.storage.writeSerial = ++dev.writeSerial;
   CHECK(has(draw(), "CmdBeginRendering") && dev.passReady && draw() == one && draw() == one && depth.storage.writeSerial == written);
   CHECK(stored(NONE, NONE) && loaded(passes.back(), VK_ATTACHMENT_LOAD_OP_LOAD));
   for (UINT i = 0; i < States; ++i) { state(i); CHECK(same_pass() && draw() == one); }
   srv(1, &srvs[2]); CHECK(same_pass() && draw() == one && depth.storage.lastUse == dev.recordingSeq());
   table.pfnClearDepthStencilView(h, {&dsvs[3]}, D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL, 1, 0);
   CHECK(draw() == one && depth.storage.writeSerial == written && dev.stats.renderPasses == 1);

   // It allows writes of stencil: those of the state decide.
   state(Test); targets(&dsvs[noDepth]); CHECK(has(draw(), "CmdBeginRendering") && draw() == one);
   CHECK(stored(NONE, STORE));
   for (const UINT i : {Depth, Keep, Masked, Off}) { state(i); CHECK(same_pass() && draw() == one); }
   CHECK(depth.storage.writeSerial == written);
   state(Stencil); CHECK(new_pass() && depth.storage.writeSerial > written && !dev.passReady && new_pass() && new_pass());
   state(Test); CHECK(new_pass()); written = depth.storage.writeSerial; CHECK(draw() == one && draw() == one && depth.storage.writeSerial == written);
   // A draw which read the depth and wrote the stencil has to be waited for by
   // others which write, even if they read nothing, but by no others.
   state(Stencil); CHECK(new_pass()); shader(&plain); CHECK(new_pass() && draw() == one && draw() == one);
   shader(&reader); CHECK(new_pass()); shader(&plain); state(Test); CHECK(same_pass() && draw() == one);
   state(Stencil); CHECK(new_pass() && draw() == one); state(Test); shader(&reader); CHECK(new_pass() && draw() == one);
   written = depth.storage.writeSerial;
   // Without a stencil there is nothing to write.
   state(Stencil); targets(&onlyDepth); CHECK(has(draw(), "CmdBeginRendering") && draw() == one && depth.storage.writeSerial == written);
   CHECK(passes.back().depth.storeOp == NONE && !passes.back().stencil.imageView);

   // What the draws before have read counts, not what this one reads.
   state(Test); targets(&dsvs[0]); CHECK(has(draw(), "CmdBeginRendering") && draw() == one);
   CHECK(stored(STORE, STORE));
   // Re-enter with a pending buffer write. The barrier closes the old
   // pass after the new draw has already identified its texture reads.
   buffer_written(&dev);
   dev.passReady = false;
   CHECK(new_pass() && dev.depthSampled);
   shader(&plain); CHECK(same_pass() && draw() == one);
   state(Depth); CHECK(new_pass() && depth.storage.writeSerial > written && draw() == one && draw() == one);
   written = depth.storage.writeSerial; state(Test); CHECK(same_pass()); state(Stencil); CHECK(same_pass() && draw() == one && depth.storage.writeSerial == written);
   // A shader may read it from a slot which nobody touched since an earlier pass.
   end_rendering(&dev); state(Test); CHECK(has(draw(), "CmdBeginRendering") && draw() == one);
   shader(&reader); CHECK(same_pass() && draw() == one); shader(&plain); state(Depth); CHECK(new_pass() && draw() == one);
   written = depth.storage.writeSerial;
   // Nobody has read it: the pass goes on. Who reads it now has to wait.
   end_rendering(&dev); state(Off); CHECK(has(draw(), "CmdBeginRendering") && depth.storage.writeSerial == written);
   state(Depth); CHECK(same_pass() && draw() == one && depth.storage.writeSerial > written);
   state(Test); shader(&reader); CHECK(new_pass() && draw() == one);

   // Another texture ends the pass after the depth has been looked at.
   textures[1].storage.writeSerial = ++dev.writeSerial; srv(1, &srvs[1]); draw(); textures[0].storage.writeSerial = ++dev.writeSerial;
   srv(1, &srvs[2]); CHECK(new_pass() && draw() == one);
   shader(&plain); CHECK(same_pass()); state(Stencil); CHECK(new_pass() && draw() == one);

   // Clears in the pass write as well.
   auto clear = [&](View *v) { commands.clear(); table.pfnClearDepthStencilView(h, {v}, D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL, 0.5f, 3); return commands; };
   end_rendering(&dev); state(Test); draw(); written = depth.storage.writeSerial;
   CHECK(clear(&dsvs[0]) == Commands{"CmdClearAttachments"} && depth.storage.writeSerial > written && draw() == one);
   shader(&reader); CHECK(new_pass() && draw() == one); written = depth.storage.writeSerial;
   auto cleared = [&](const Pass &p) {
      return loaded(p, VK_ATTACHMENT_LOAD_OP_CLEAR) && p.depth.clearValue.depthStencil.depth == 0.5f && p.stencil.clearValue.depthStencil.stencil == 3; };
   auto clear_waits = [&] { passes.clear(); return clear(&dsvs[0]) == Commands{"CmdEndRendering"} && dev.pendingClears.size() == 1; };
   // A draw has to wait for the clear if it reads the target. Else its pass begins with that.
   CHECK(clear_waits() && draw() == (Commands{"CmdPipelineBarrier2", "CmdBeginRendering", "CmdEndRendering", "CmdPipelineBarrier2", "CmdBeginRendering", "CmdDraw"}));
   CHECK(passes.size() == 2 && cleared(passes[0]) && loaded(passes[1], VK_ATTACHMENT_LOAD_OP_LOAD) && dev.pendingClears.empty());
   CHECK(depth.storage.writeSerial > written && draw() == one);
   CHECK(clear_waits()); shader(&plain); CHECK(has(draw(), "CmdBeginRendering") && commands.back() == "CmdDraw");
   CHECK(passes.size() == 1 && cleared(passes[0]) && dev.pendingClears.empty() && draw() == one);
   shader(&reader); CHECK(new_pass() && draw() == one);
   end_rendering(&dev);

   // A texture change alone can introduce a read in an already active pass.
   srv(0, &srvs[2]);
   CHECK(has(draw(), "CmdBeginRendering") && dev.passReady && !dev.depthSampled);
   srv(0, &srvs[0]);
   CHECK(same_pass() && dev.depthSampled);
   shader(&plain); state(Depth); CHECK(new_pass() && draw() == one);
   end_rendering(&dev);
   CHECK(!dev.depthSampled && !cpuWaits && !setErrorCalls);
   printf("PASS: shaders read a depth target through %s in one pass until something writes it (CPU control)\n",
          direct ? "handles" : "descriptor sets");
}

static void readonly_depth_contract(bool packed=false)
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   Shader vs; Resource target; View view; draw_fixture(dev, vs, target, view);
   Resource depth; depth.dev = &dev; depth.kind = ResKind::Image;
   depth.storage.image = handle<VkImage>(800); depth.storage.layoutReady = true;
   DepthStencilState state = {};
   state.desc.DepthEnable = state.desc.StencilEnable = TRUE;
   state.desc.DepthWriteMask = D3D10_DDI_DEPTH_WRITE_MASK_ALL;
   state.desc.StencilWriteMask = 0x5a; dev.depthStencil = &state;
   static VkBool32 depthWrites;
   static uint32_t stencilWrites;
   static unsigned stateChanges;
   stateChanges = 0;
   dev.vk.CmdSetDepthWriteEnable = [](VkCommandBuffer, VkBool32 value) VKAPI_CALL { depthWrites = value; ++stateChanges; };
   dev.vk.CmdSetStencilWriteMask = [](VkCommandBuffer, VkStencilFaceFlags, UINT value) VKAPI_CALL { stencilWrites = value; };
   if (packed) dev.vk.SetDepthStencilState=[](VkDevice,VkCommandBuffer,uint32_t size,const void *p) VKAPI_CALL -> VkBool32 {
      CHECK(size==sizeof(nvk_tgd3d_depth_stencil_state));
      nvk_tgd3d_depth_stencil_state state;memcpy(&state,p,size);
      CHECK(state.version==1&&state.size==size&&state.groups==2&&state.depth_test&&state.stencil_test);
      depthWrites=state.depth_write;stencilWrites=state.write_mask;stateChanges++;return VK_TRUE;
   };

   View dsv[4];
   for (UINT flags = 0; flags < 4; ++flags) {
      dsv[flags].dev = &dev; dsv[flags].res = &depth; dsv[flags].type = ViewType::DSV;
      dsv[flags].dsvFlags = flags; dsv[flags].formatFlags = FMT_DEPTH | FMT_STENCIL;
      dsv[flags].width = dsv[flags].height = 32;
      dsv[flags].cache[0] = {depth.storage.image, handle<VkImageView>(801), false};
   }
   for (UINT flags : {0u, 1u, 2u, 3u, 0u}) {
      D3D10DDI_HRENDERTARGETVIEW rtv = {&view};
      const UINT previous = stateChanges;
      t.pfnSetRenderTargets({&dev}, &rtv, 1, 0, {&dsv[flags]}, nullptr, nullptr, 0, 0, 0, 0);
      t.pfnDraw({&dev}, 3, 0);
      CHECK(!setErrorCalls && stateChanges == previous + 1);
      CHECK(depthWrites == !(flags & 1) && stencilWrites == ((flags & 2) ? 0 : 0x5a));
      end_rendering(&dev);
      t.pfnClearDepthStencilView({&dev}, {&dsv[flags]}, D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL, 0.5f, 7);
      const VkImageAspectFlags expected = ((flags & 1) ? 0 : VK_IMAGE_ASPECT_DEPTH_BIT) |
                                         ((flags & 2) ? 0 : VK_IMAGE_ASPECT_STENCIL_BIT);
      if (expected) CHECK(dev.pendingClears.size() == 1 && dev.pendingClears[0].aspects == expected);
      else CHECK(dev.pendingClears.empty());
      dev.pendingClears.clear();
   }
   CHECK(!cpuWaits);
   std::puts("PASS: read-only depth/stencil views suppress matching writes/clears, and switching back restores writable state (CPU control)");
}

static unsigned regionCopies;
static VkImageCopy regionImage;
static VkBufferImageCopy regionTransfer;

static void empty_box_contract()
{
   const D3D10_DDI_BOX boxes[] = {
      {8,0,0,4,1,1}, {4,0,0,4,1,1},
      {0,5,0,1,3,1}, {0,3,0,1,3,1},
      {0,0,1,1,1,0}, {0,0,1,1,1,1}, {0,0,0,0,0,0},
   };
   const ResKind kinds[][2] = {
      {ResKind::Image, ResKind::Image}, {ResKind::Image, ResKind::Staging},
      {ResKind::Staging, ResKind::Image}, {ResKind::Staging, ResKind::Staging},
      {ResKind::Buffer, ResKind::Buffer},
   };
   D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
   for (const auto &kind : kinds) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
      regionCopies = 0;
      dev.submitted = dev.gated = 1; /* Existing work must remain untouched by a no-op. */
      dev.vk.CmdCopyImage = [](VkCommandBuffer, VkImage, VkImageLayout, VkImage, VkImageLayout,
                              uint32_t count, const VkImageCopy *r) VKAPI_CALL {
         CHECK(count == 1); ++regionCopies; regionImage = *r;
      };
      dev.vk.CmdCopyImageToBuffer = [](VkCommandBuffer, VkImage, VkImageLayout, VkBuffer,
                                      uint32_t count, const VkBufferImageCopy *r) VKAPI_CALL {
         CHECK(count == 1); ++regionCopies; regionTransfer = *r;
      };
      dev.vk.CmdCopyBufferToImage = [](VkCommandBuffer, VkBuffer, VkImage, VkImageLayout,
                                      uint32_t count, const VkBufferImageCopy *r) VKAPI_CALL {
         CHECK(count == 1); ++regionCopies; regionTransfer = *r;
      };
      dev.vk.CmdCopyBuffer = [](VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *) VKAPI_CALL {
         ++regionCopies;
      };
      std::vector<uint8_t> source(9216, 0x19), destination(9216, 0xa5), upload(8840, 0x3c);
      Chunk sc, dc; sc.cpu = source.data(); dc.cpu = destination.data();
      sc.buffer = handle<VkBuffer>(100); dc.buffer = handle<VkBuffer>(101);
      Resource src, dst;
      auto init = [&](Resource &r, ResKind k, Chunk *chunk, uintptr_t image) {
         r.dev = &dev; r.kind = k; r.dim = k == ResKind::Buffer ? D3D10DDIRESOURCE_BUFFER : D3D10DDIRESOURCE_TEXTURE3D;
         r.format = DXGI_FORMAT_B8G8R8A8_UNORM; r.width = 65; r.height = 17; r.depth = 2;
         r.storage.image = handle<VkImage>(image); r.storage.layoutReady = true;
         r.storage.lastUse = r.sliceLastUse = r.sliceLastWrite = 1;
         r.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
         r.slice = {chunk, 16, 8840}; r.size = 8840;
         r.layout.push_back({0, 260, 4420, 65, 17, 2}); r.maps.resize(1);
      };
      init(src, kind[0], &sc, 200); init(dst, kind[1], &dc, 201);
      for (const auto &box : boxes) {
         table.pfnResourceCopyRegion({&dev}, {&dst}, 0, 0, 0, 0, {&src}, 0, &box);
         CHECK(!regionCopies && !dev.cmd && !setErrorCalls && !cpuWaits && !submissions);
         table.pfnResourceUpdateSubresourceUP({&dev}, {&dst}, 0, &box, upload.data(), 260, 4420);
         CHECK(!regionCopies && !dev.cmd && !setErrorCalls && !cpuWaits && !submissions);
         CHECK(destination == std::vector<uint8_t>(9216, 0xa5));
         CHECK(dev.submitted == 1 && !completedValue && !waiting_slices(dev));
         CHECK(!dev.stats.copyBytes && !dev.stats.uploadBytes);
      }
      /* NULL still means the full nonempty source, not an empty box. */
      completedValue = 1;
      table.pfnResourceCopyRegion({&dev}, {&dst}, 0, 0, 0, 0, {&src}, 0, nullptr);
      if (kind[0] == ResKind::Staging && kind[1] == ResKind::Staging) {
         CHECK(!regionCopies);
         for (size_t i = 0; i < destination.size(); i++)
            CHECK(destination[i] == (i >= 16 && i < 8856 ? 0x19 : 0xa5));
      } else {
         CHECK(regionCopies == 1);
         if (kind[0] == ResKind::Image && kind[1] == ResKind::Image)
            CHECK(regionImage.extent.width == 65 && regionImage.extent.height == 17 && regionImage.extent.depth == 2);
         else if (kind[0] != ResKind::Buffer)
            CHECK(regionTransfer.imageExtent.width == 65 && regionTransfer.imageExtent.height == 17 &&
                  regionTransfer.imageExtent.depth == 2 && regionTransfer.bufferOffset == 16 &&
                  regionTransfer.bufferRowLength == 65 && regionTransfer.bufferImageHeight == 17);
      }
      CHECK(!setErrorCalls);
      if (kind[0] == ResKind::Staging && kind[1] == ResKind::Staging) {
         D3D11_1DDI_DEVICEFUNCS modern = {};
         device_fill_table11(&modern);
         D3D10_DDI_BOX pair = {0, 0, 0, 2, 1, 1};
         auto expected = destination;
         std::fill_n(source.begin() + 16, 8, 0x7a);
         modern.pfnResourceCopyRegion({&dev}, {&dst}, 0, 8, 0, 0, {&src}, 0, &pair,
                                      D3D11_1DDI_COPY_TILEABLE);
         std::fill_n(expected.begin() + 16 + 8 * 4, 8, 0x7a);
         CHECK(!setErrorCalls && destination == expected);
         modern.pfnResourceUpdateSubresourceUP({&dev}, {&dst}, 0, &pair, upload.data(), 8, 8,
                                              D3D11_1DDI_COPY_TILEABLE | D3D11_1DDI_COPY_DISCARD);
         std::fill_n(expected.begin() + 16, 8, 0x3c);
         CHECK(!setErrorCalls && destination == expected);
         modern.pfnResourceCopyRegion({&dev}, {&dst}, 0, 0, 0, 0, {&src}, 0, &pair, 0x80000000u);
         CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && destination == expected);
      }
   }
   std::puts("PASS: tileable DDI copy/update preserve the requested range and reject unknown flags");
   std::puts("PASS: empty/inverted copy and update boxes touch no commands, waits or memory; NULL full 65x17x2 copies retain exact layout (CPU control)");
}

static uint32_t read32(const BYTE *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void query_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   D3D10DDI_DEVICEFUNCS table = {}; query_fill_table(&table);
   dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *,
                               const VkAllocationCallbacks *, VkQueryPool *out) VKAPI_CALL {
      static uintptr_t next = 1; *out = handle<VkQueryPool>(next++); return VK_SUCCESS;
   };
   dev.vk.GetQueryPoolResults = [](VkDevice, VkQueryPool, uint32_t, uint32_t count,
                                   size_t size, void *data, VkDeviceSize stride, VkQueryResultFlags) VKAPI_CALL {
      CHECK(size == count * 8 && stride == 8);
      for (uint32_t i = 0; i < count; i++) static_cast<uint64_t *>(data)[i] = 1;
      return VK_SUCCESS;
   };
   alignas(Query) BYTE storage[sizeof(Query)]; D3D10DDIARG_CREATEQUERY desc = {};
   desc.Query = D3D10DDI_QUERY_OCCLUSION;
   DeferredReserveScope other(&dev, 3);
   CHECK(other.ok());
   const size_t reserved = dev.deferredReserved;
   table.pfnCreateQuery({&dev}, &desc, {storage}, {});
   table.pfnQueryBegin({&dev}, {storage});
   VkCommandBuffer cmd = cmd_draw(&dev);
   constexpr unsigned passes = query_pool_size[QUERY_OCCLUSION] + 1;
   CHECK(cmd);
   for (unsigned i = 0; i < passes; i++) { queries_update(&dev); queries_stop(&dev); }
   table.pfnQueryEnd({&dev}, {storage});
   uint64_t value = 0;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
   CHECK(lastError == DXGI_DDI_ERR_WASSTILLDRAWING && !submissions && !cpuWaits);
   lastError = S_OK;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
   CHECK(lastError == DXGI_DDI_ERR_WASSTILLDRAWING && submissions == 1 && !cpuWaits);
   completedValue = 1; lastError = S_OK;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
   CHECK(lastError == S_OK && value == passes && dev.queries[QUERY_OCCLUSION].pools.size() == 2);
   /* A second End without Begin describes a fresh empty interval. */
   table.pfnQueryEnd({&dev}, {storage});
   value = UINT64_MAX;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
   CHECK(lastError == S_OK && value == 0);
   table.pfnDestroyQuery({&dev}, {storage}); retire(&dev);
   CHECK(dev.deferred.empty() && !dev.queries[QUERY_OCCLUSION].queries);
   queries_destroy(&dev);
   CHECK(dev.deferredReserved == reserved);
   std::puts("PASS: nonblocking query polling; every render pass counted across pool rollover");
}

static unsigned queryPoolCalls, queryFailPoolCall, queryResultCalls, queryBeginCalls, timestampCalls;
static VkResult queryPoolFailure, queryReadResult;

static void query_backend(Device &dev)
{
   queryPoolCalls = queryFailPoolCall = queryResultCalls = queryBeginCalls = timestampCalls = 0;
   queryPoolFailure = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   queryReadResult = VK_NOT_READY;
   dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *,
                               const VkAllocationCallbacks *, VkQueryPool *out) VKAPI_CALL {
      ++queryPoolCalls;
      if (queryPoolCalls == queryFailPoolCall) {
         *out = VK_NULL_HANDLE;
         return queryPoolFailure;
      }
      *out = handle<VkQueryPool>(queryPoolCalls);
      return VK_SUCCESS;
   };
   dev.vk.CmdBeginQuery = [](VkCommandBuffer, VkQueryPool pool, uint32_t slot, VkQueryControlFlags) VKAPI_CALL {
      CHECK(pool && slot < query_pool_size[QUERY_OCCLUSION]); ++queryBeginCalls;
   };
   dev.vk.CmdWriteTimestamp = [](VkCommandBuffer, VkPipelineStageFlagBits, VkQueryPool pool, uint32_t) VKAPI_CALL {
      CHECK(pool); ++timestampCalls;
   };
   dev.vk.GetQueryPoolResults = [](VkDevice, VkQueryPool, uint32_t, uint32_t,
                                   size_t, void *, VkDeviceSize, VkQueryResultFlags) VKAPI_CALL {
      ++queryResultCalls; return queryReadResult;
   };
}

static void query_failure_contract()
{
   D3D10DDI_DEVICEFUNCS table = {}; query_fill_table(&table);
   D3D10DDIARG_CREATEQUERY desc = {}; desc.Query = D3D10DDI_QUERY_OCCLUSION;
   alignas(Query) BYTE storage[sizeof(Query)];
   for (VkResult failure : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_UNKNOWN}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
      queryFailPoolCall = 1; queryPoolFailure = failure;
      table.pfnCreateQuery({&dev}, &desc, {storage}, {});
      const bool oom = failure != VK_ERROR_UNKNOWN;
      CHECK(lastError == (oom ? E_OUTOFMEMORY : D3DDDIERR_DEVICEREMOVED));
      CHECK(FAILED(dev.lost) == !oom && queryPoolCalls == 1 && dev.deferred.empty());
      /* The failed handle is invalid: runtime does not call DestroyQuery. */
      if (oom) {
         lastError = S_OK;
         table.pfnCreateQuery({&dev}, &desc, {storage}, {});
         CHECK(lastError == S_OK && queryPoolCalls == 2);
         table.pfnDestroyQuery({&dev}, {storage}); retire(&dev); queries_destroy(&dev);
      }
   }
   for (D3D10DDI_QUERY type : {D3D10DDI_QUERY_STREAMOUTPUTSTATS, D3D10DDI_QUERY_TIMESTAMP,
                              D3D10DDI_QUERY_PIPELINESTATS}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
      desc.Query = type;
      table.pfnCreateQuery({&dev}, &desc, {storage}, {});
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && !queryPoolCalls);
   }
   /* A new pool, when all queries of the first one are handed out, for passes
    * and for timestamps: its failure must keep old GPU ownership while
    * stopping the failed command stream. */
   for (const QueryType kind : {QUERY_OCCLUSION, QUERY_STATISTICS, QUERY_TIMESTAMP}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
      adapter.vk.caps.timestampValidBits = 64;
      adapter.vk.caps.pipelineStatistics = true;
      desc.Query = kind == QUERY_TIMESTAMP ? D3D10DDI_QUERY_TIMESTAMP : kind == QUERY_STATISTICS ? D3D11DDI_QUERY_PIPELINESTATS :
                   D3D10DDI_QUERY_OCCLUSION;
      table.pfnCreateQuery({&dev}, &desc, {storage}, {});
      CHECK(lastError == S_OK);
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY {
         CHECK(hr == D3DDDIERR_DEVICEREMOVED); ++setErrorCalls; lastError = hr;
      };
      queryFailPoolCall = 2;
      const QueryCounter &counter = dev.queries[kind];
      if (kind != QUERY_TIMESTAMP) {
         table.pfnQueryBegin({&dev}, {storage});
         CHECK(cmd_draw(&dev));
      }
      for (unsigned i = 0; i < query_pool_size[kind]; i++) {
         CHECK(SUCCEEDED(dev.lost));
         if (kind == QUERY_TIMESTAMP) table.pfnQueryEnd({&dev}, {storage});
         else { queries_update(&dev); queries_stop(&dev); }
      }
      CHECK(SUCCEEDED(dev.lost) && queryPoolCalls == 1 && counter.current->used == query_pool_size[kind]);
      if (kind == QUERY_TIMESTAMP) table.pfnQueryEnd({&dev}, {storage});
      else queries_update(&dev);
      CHECK(lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && !counter.counting);
      const unsigned begins = queryBeginCalls, timestamps = timestampCalls;
      CHECK(begins + timestamps == query_pool_size[kind]);
      table.pfnQueryBegin({&dev}, {storage});
      table.pfnQueryEnd({&dev}, {storage});
      queries_update(&dev);
      uint64_t value = UINT64_MAX;
      table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
      CHECK(value == UINT64_MAX && !queryResultCalls && queryPoolCalls == 2);
      CHECK(queryBeginCalls == begins && timestampCalls == timestamps);
      CHECK(FAILED(flush(&dev, false)) && !submissions && !cpuWaits && !cpuSignals);
      table.pfnDestroyQuery({&dev}, {storage}); retire(&dev);
      /* failed device does not fake completion */
      CHECK(counter.pools.size() == 1 && counter.pools[0]->pool == handle<VkQueryPool>(1) && dev.deferred.empty());
      retire(&dev, true); queries_destroy(&dev); /* fixture teardown: no GPU was ever executed */
   }
   for (VkResult result : {VK_NOT_READY, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_DEVICE_LOST}) {
      reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
      desc.Query = D3D10DDI_QUERY_OCCLUSION;
      table.pfnCreateQuery({&dev}, &desc, {storage}, {});
      table.pfnQueryBegin({&dev}, {storage});
      VkCommandBuffer cmd = cmd_draw(&dev);
      CHECK(cmd); queries_update(&dev); queries_stop(&dev);
      table.pfnQueryEnd({&dev}, {storage}); CHECK(SUCCEEDED(flush(&dev, false)));
      completedValue = dev.submitted; queryReadResult = result;
      uint64_t value = UINT64_MAX;
      table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
      CHECK(value == UINT64_MAX && queryResultCalls == 1 && !cpuWaits);
      CHECK(lastError == (result == VK_NOT_READY ? DXGI_DDI_ERR_WASSTILLDRAWING : D3DDDIERR_DEVICEREMOVED));
      CHECK(FAILED(dev.lost) == (result != VK_NOT_READY));
      table.pfnDestroyQuery({&dev}, {storage}); retire(&dev, true); queries_destroy(&dev);
   }
   /* Completion failure must not be overwritten by WASSTILLDRAWING. */
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
   desc.Query = D3D10DDI_QUERY_EVENT;
   table.pfnCreateQuery({&dev}, &desc, {storage}, {});
   CHECK(cmd_draw(&dev)); table.pfnQueryEnd({&dev}, {storage});
   CHECK(SUCCEEDED(flush(&dev, false)));
   dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *) VKAPI_CALL { return VK_ERROR_DEVICE_LOST; };
   uint64_t value = UINT64_MAX;
   table.pfnQueryGetData({&dev}, {storage}, &value, sizeof(value), 0);
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED && value == UINT64_MAX && !queryResultCalls);
   table.pfnDestroyQuery({&dev}, {storage}); retire(&dev, true);

   /* Timestamp recording also reaches the command-buffer allocator. */
   reset(); Adapter timestampAdapter; Device timestampDev; init_device(timestampDev, &timestampAdapter);
   query_backend(timestampDev); timestampAdapter.vk.caps.timestampValidBits = 64;
   desc.Query = D3D10DDI_QUERY_TIMESTAMP;
   table.pfnCreateQuery({&timestampDev}, &desc, {storage}, {});
   timestampDev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY {
      CHECK(hr == D3DDDIERR_DEVICEREMOVED); lastError = hr;
   };
   timestampDev.vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *) VKAPI_CALL {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   };
   table.pfnQueryEnd({&timestampDev}, {storage});
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED && !timestampCalls && FAILED(timestampDev.lost));
   table.pfnDestroyQuery({&timestampDev}, {storage}); retire(&timestampDev, true); queries_destroy(&timestampDev);
   std::puts("PASS: query failures obey DDI error classes, preserve output/ownership and stop recording; End without Begin resets results");
}

/* One Vulkan query of a type counts for all active Direct3D queries. It
 * begins with a draw and ends when others are active at a draw, or before the
 * pass does. A repeated draw is still a single command. */
static void query_recording_contract(bool direct = false)
{
   using Commands = std::vector<std::string>;
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter); query_backend(dev);
   auto &caps = adapter.vk.caps;
   caps.maxFramebufferWidth = caps.maxFramebufferHeight = 1024;
   caps.pipelineStatistics = caps.compute = true;
   for (auto &limit : caps.maxWorkgroups) limit = 65535;
   caps.memory.memoryTypeCount = 1;
   caps.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   if (direct) {
      auto &binding = dev.vk.Binding; binding.owner = dev.vkdev;
      binding.set_handles = [](VkCommandBuffer, uint32_t, uint32_t, const uint32_t *) VKAPI_CALL { };
      binding.set_constant_buffers = [](VkCommandBuffer, uint32_t, uint32_t, const nvk_tgd3d_constant_buffer *) VKAPI_CALL { };
      binding.get_buffer_address = [](VkBuffer) VKAPI_CALL { return UINT64_C(1) << 20; };
      binding.get_sampler_handle = [](VkSampler) VKAPI_CALL { return 1u << 20; };
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
         *out = handle<VkSampler>(1); return VK_SUCCESS;
      };
   }
#define X(n) if (!std::strncmp(#n, "Cmd", 3)) dev.vk.n = Recorded<PFN_vk##n, command_names::n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *,
                                        const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      *out = handle<VkDescriptorSetLayout>(100 + layouts++); return VK_SUCCESS;
   };
   dev.framePools.push_back(handle<VkDescriptorPool>(200));
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(300 + descriptorSets++); return VK_SUCCESS;
   };
   CHECK(device_layouts_create(&dev) == S_OK && !dev.directSrvs == !direct);
   D3D10DDI_DEVICEFUNCS table = {}; draw_fill_table(&table); query_fill_table(&table);
   Shader vs, cs; Resource target; View view; draw_fixture(dev, vs, target, view);
   cs.dev = &dev; cs.stage = STAGE_CS; cs.groupSize = 8; cs.variants.push_back({0, handle<VkShaderEXT>(602)});
   dev.stage[STAGE_CS].shader = &cs;
   enum { A, B, Statistics, Queries };
   alignas(Query) BYTE storage[Queries][sizeof(Query)];
   for (unsigned i = 0; i < Queries; ++i) {
      D3D10DDIARG_CREATEQUERY desc = {};
      desc.Query = i == Statistics ? D3D11DDI_QUERY_PIPELINESTATS : D3D10DDI_QUERY_OCCLUSION;
      table.pfnCreateQuery({&dev}, &desc, {storage[i]}, {});
   }
   auto begin = [&](unsigned i) { commands.clear(); table.pfnQueryBegin({&dev}, {storage[i]}); CHECK(commands.empty()); };
   auto end = [&](unsigned i) { commands.clear(); table.pfnQueryEnd({&dev}, {storage[i]}); CHECK(commands.empty()); };
   auto draw = [&] { commands.clear(); table.pfnDraw({&dev}, 3, 0); return commands; };
   auto end_pass = [&] { commands.clear(); end_rendering(&dev); return commands; };
   const Commands one{"CmdDraw"}, begins{"CmdBeginQuery", "CmdDraw"}, ends{"CmdEndQuery", "CmdDraw"},
                  others{"CmdEndQuery", "CmdBeginQuery", "CmdDraw"};
   auto next_pass = [&](unsigned queries) {
      Commands want{"CmdPipelineBarrier2", "CmdBeginRendering"};
      want.insert(want.end(), queries, "CmdBeginQuery"); want.push_back("CmdDraw");
      return draw() == want && draw() == one && !(dev.dirty & DIRTY_QUERIES);
   };
   CHECK(draw().back() == "CmdDraw" && draw() == one);
   const uint32_t rest = dev.dirty; CHECK(!(rest & DIRTY_QUERIES)); // What these draws do not need.
   begin(A); CHECK(dev.dirty == (rest | DIRTY_QUERIES) && draw() == begins && dev.dirty == rest && draw() == one);
   begin(B); CHECK(draw() == others && dev.dirty == rest && draw() == one);
   end(A); CHECK(draw() == others && draw() == one); end(B); CHECK(draw() == ends && draw() == one);
   // Without a draw in between there is nothing to count.
   begin(A); end(A); begin(B); end(B); CHECK(draw() == one && dev.dirty == rest);
   // Begun again it counts from zero, so the draw before is not its any more.
   begin(A); CHECK(draw() == begins); begin(A); CHECK(draw() == others && draw() == one);
   // The types do not disturb each other.
   begin(Statistics); CHECK(draw() == begins && draw() == one);
   end(A); CHECK(draw() == ends); begin(A); CHECK(draw() == begins && draw() == one);
   // Vulkan wants a query closed in the pass in which it was opened.
   const Commands closed{"CmdEndQuery", "CmdEndQuery", "CmdEndRendering"};
   CHECK(end_pass() == closed && next_pass(2) && end_pass() == closed && next_pass(2));
   end(A); end(Statistics); CHECK(end_pass() == closed && next_pass(0) && end_pass() == Commands{"CmdEndRendering"} && next_pass(0));

   // Compute shaders are counted one dispatch at a time.
   D3D11_1DDI_DEVICEFUNCS table11{}; device_fill_table11(&table11);
   auto last = [&](size_t n) { return Commands(commands.end() - std::min(n, commands.size()), commands.end()); };
   auto dispatch = [&](UINT z) { commands.clear(); table11.pfnDispatch({&dev}, 1, 2, z); return last(3); };
   const Commands counted{"CmdBeginQuery", "CmdDispatch", "CmdEndQuery"};
   auto recorded = [&](const char *name) { return std::count(commands.begin(), commands.end(), name); };
   dev.nvk = true; adapter.info.chipset = 0x12b;
   begin(A); CHECK(dispatch(3).back() == "CmdDispatch" && !recorded("CmdBeginQuery")); end(A); // An occlusion query does not care.
   begin(Statistics);
   CHECK(dispatch(3) == counted && dispatch(3) == counted && recorded("CmdBeginQuery") == 1 && !dev.queries[QUERY_STATISTICS].counting);
   const Query &statistics = *reinterpret_cast<const Query *>(storage[Statistics]);
   CHECK(statistics.ranges.size() == 1 && statistics.ranges[0].count == 2 && !statistics.explicitInvocations);
   CHECK(draw().back() == "CmdDraw" && recorded("CmdBeginQuery") == 1 && statistics.ranges[0].count == 3);
   end(Statistics); CHECK(dispatch(3).back() == "CmdDispatch" && !recorded("CmdBeginQuery"));

   // The driver counts them itself for this GPU, indirect ones from a copy of their arguments.
   dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
      *out = handle<VkBuffer>(0x500); return VK_SUCCESS;
   };
   dev.vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements *req) VKAPI_CALL { *req = {2 << 20, 256, 1}; };
   dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
      *out = handle<VkDeviceMemory>(0x200); return VK_SUCCESS;
   };
   static std::vector<BYTE> memory; memory.assign(2 << 20, 0xa5);
   dev.vk.MapMemory = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **out) VKAPI_CALL {
      *out = memory.data(); return VK_SUCCESS;
   };
   Chunk chunk; chunk.buffer = handle<VkBuffer>(500);
   Resource arguments; arguments.dev = &dev; arguments.kind = ResKind::Buffer; arguments.size = 256;
   arguments.slice = {&chunk, 0, 256}; arguments.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
   adapter.info.chipset = 0x12e;
   begin(Statistics); CHECK(!statistics.explicitInvocations && statistics.ranges.empty());
   CHECK(dispatch(3).back() == "CmdDispatch" && !recorded("CmdBeginQuery") && dispatch(5).back() == "CmdDispatch");
   CHECK(statistics.explicitInvocations == 8 * (2 * 3 + 2 * 5) && statistics.ranges.empty());
   commands.clear(); table11.pfnDispatchIndirect({&dev}, {&arguments}, 16);
   CHECK(last(3) == Commands({"CmdCopyBuffer", "CmdPipelineBarrier2", "CmdDispatchIndirect"}) && statistics.indirectInvocations.size() == 1);
   end(Statistics); CHECK(dispatch(7).back() == "CmdDispatch"); // Not for this one any more.
   CHECK(SUCCEEDED(flush(&dev, false))); completedValue = dev.submitted;
   const uint32_t groups[3] = {2, 3, 4}; // The GPU copied them.
   memcpy(statistics.indirectInvocations[0].counts.cpu(), groups, sizeof(groups));
   D3D11_DDI_QUERY_DATA_PIPELINE_STATISTICS data = {};
   for (unsigned look = 0; look < 2; ++look) {
      data.CSInvocations = 0; table.pfnQueryGetData({&dev}, {storage[Statistics]}, &data, sizeof(data), 0);
      CHECK(!setErrorCalls && data.CSInvocations == 8 * (2 * 3 + 2 * 5 + 2 * 3 * 4) && statistics.indirectInvocations.empty());
   }

   // NVK has no buffer with the arguments, and it does not matter who counts.
   chunk.buffer = VK_NULL_HANDLE;
   for (const bool counts : {false, true}) {
      if (counts) begin(Statistics);
      commands.clear(); table11.pfnDispatchIndirect({&dev}, {&arguments}, 16);
      CHECK(!recorded("CmdDispatchIndirect") && !recorded("CmdCopyBuffer"));
      CHECK(setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost));
      dev.lost = lastError = S_OK; setErrorCalls = 0;
      if (counts) end(Statistics);
   }
   chunk.buffer = handle<VkBuffer>(500);

   // A draw which its query cannot count must not happen, whatever the way it takes.
   CHECK(draw().back() == "CmdDraw" && draw() == one);
   begin(B); QueryCounter &counter = dev.queries[QUERY_OCCLUSION];
   counter.current->used = query_pool_size[QUERY_OCCLUSION]; counter.current->lastUse = dev.recordingSeq();
   queryFailPoolCall = queryPoolCalls + 1;
   CHECK(draw().empty() && setErrorCalls == 1 && lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && !counter.counting);
   CHECK(draw().empty() && !cpuWaits);
   for (auto &bytes : storage) table.pfnDestroyQuery({&dev}, {bytes});
   retire(&dev, true); queries_destroy(&dev); cmd_destroy(&dev); device_layouts_destroy(&dev); upload_destroy(&dev);
   printf("PASS: queries record nothing themselves, count from draw to draw and across passes, dispatches one by one or by their "
          "arguments, and stop a draw they cannot count; %s (CPU control)\n", direct ? "short way" : "complete way");
}

static void shader_contract(const BYTE *dxbc, bool vertex, const char *outputPath,
                            bool sampled = false, bool exportOnly = false)
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   shaderOutput = outputPath;
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT *info,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1 && info->codeSize > 20 && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT);
      CHECK(static_cast<const uint32_t *>(info->pCode)[0] == 0x07230203);
      FILE *file = fopen(shaderOutput, "wb"); CHECK(file);
      CHECK(fwrite(info->pCode, 1, info->codeSize, file) == info->codeSize); CHECK(!fclose(file));
      *out = handle<VkShaderEXT>(1); return VK_SUCCESS;
   };
   std::vector<D3D10DDIARG_SIGNATURE_ENTRY> input, output;
   std::vector<UINT> tokens;
   for (UINT c = 0; c < read32(dxbc + 28); c++) {
      const BYTE *chunk = dxbc + read32(dxbc + 32 + 4 * c);
      const BYTE *data = chunk + 8;
      if (!memcmp(chunk, "SHDR", 4) || !memcmp(chunk, "SHEX", 4)) {
         tokens.resize(read32(chunk + 4) / 4); memcpy(tokens.data(), data, read32(chunk + 4));
      } else if (!memcmp(chunk, "ISGN", 4) || !memcmp(chunk, "OSGN", 4)) {
         auto &entries = chunk[0] == 'I' ? input : output;
         for (UINT i = 0; i < read32(data); i++) {
            const BYTE *entry = data + 8 + 24 * i;
            entries.push_back({(D3D10_SB_NAME)read32(entry + 8), read32(entry + 16), entry[20]});
         }
      }
   }
   CHECK(!tokens.empty());
   D3D10DDIARG_STAGE_IO_SIGNATURES sig = {input.data(), (UINT)input.size(), output.data(), (UINT)output.size()};
   D3D10DDI_DEVICEFUNCS table = {}; shader_fill_table(&table);
   alignas(Shader) BYTE storage[sizeof(Shader)];
   auto create = vertex ? table.pfnCreateVertexShader : table.pfnCreatePixelShader;
   create({&dev}, tokens.data(), {storage}, {}, &sig);
   CHECK(SUCCEEDED(lastError) && reinterpret_cast<Shader *>(storage)->variants.size() == 1);
   if (sampled) {
      const Shader *shader = reinterpret_cast<Shader *>(storage);
      CHECK(shader->cbMask == (1u << 13) && shader->srvMask[0] == 1 && shader->samplerMask == 1);
   }
   if (exportOnly) {
      table.pfnDestroyShader({&dev}, {storage});
      retire(&dev, true);
      std::puts("PASS: supplied SM4 DXBC converted through the production DDI; no GPU execution");
      return;
   }
   /* A lazily compiled variant can discover removal after base creation.
    * The base handle must not make the device look usable again. */
   shaderBackendCalls = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      ++shaderBackendCalls; *out = VK_NULL_HANDLE; return VK_ERROR_DEVICE_LOST;
   };
   Shader *created = reinterpret_cast<Shader *>(storage);
   CHECK(!shader_variant(created, 1u << 16));
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost));
   CHECK(created->error == D3DDDIERR_DEVICEREMOVED && shaderBackendCalls == 1);
   CHECK(!shader_variant(created, 0) && !shader_variant(created, 1u << 17));
   CHECK(shaderBackendCalls == 1);
   table.pfnDestroyShader({&dev}, {storage}); retire(&dev, true);
   dev.lost = S_OK;
   std::puts(vertex ? "PASS: real SM4 VS DDI-to-SPIR-V conversion" : "PASS: real SM4 PS DDI-to-SPIR-V conversion");

   /* The runtime does not call DestroyShader after a creation error. Test
    * that the production callback frees its arrays before reporting it. */
   failedShader = reinterpret_cast<Shader *>(storage);
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      shaderAllocations[0] = failedShader->tokens.data();
      shaderAllocations[1] = failedShader->inputs.data();
      shaderAllocations[2] = failedShader->outputs.data();
      CHECK(shaderAllocations[0] && shaderAllocations[1] && shaderAllocations[2]);
      *out = VK_NULL_HANDLE;
      return shaderFailure;
   };
   dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY {
      CHECK(shaderAllocationFrees == 3);
      lastError = hr;
   };
   for (VkResult failure : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                            VK_ERROR_UNKNOWN, VK_ERROR_DEVICE_LOST}) {
      shaderFailure = failure;
      shaderAllocationFrees = 0;
      lastError = S_OK;
      create({&dev}, tokens.data(), {storage}, {}, &sig);
      const HRESULT expected = failure == VK_ERROR_DEVICE_LOST ? D3DDDIERR_DEVICEREMOVED :
         failure == VK_ERROR_UNKNOWN ? E_FAIL : E_OUTOFMEMORY;
      CHECK(lastError == expected && shaderAllocationFrees == 3 && dev.deferred.empty());
      CHECK(FAILED(dev.lost) == (failure == VK_ERROR_DEVICE_LOST));
   }
   failedShader = nullptr;
   /* Even an existing cached variant cannot be reused after device loss. */
   Shader cached; cached.dev = &dev; cached.variants.push_back({0, handle<VkShaderEXT>(1)});
   CHECK(shader_variant(&cached, 0) == VK_NULL_HANDLE);
   CHECK(!cmd_begin(&dev) && FAILED(flush(&dev, true)) && !submissions);
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *) VKAPI_CALL -> VkResult {
      CHECK(false); return VK_ERROR_UNKNOWN;
   };
   create({&dev}, tokens.data(), {storage}, {}, &sig);
   CHECK(lastError == D3DDDIERR_DEVICEREMOVED);
   std::puts("PASS: shader failure preserves OOM/device-loss status and cleans before SetErrorCb");
}

/* The version of a shader which is compiled when it is created, for the types
 * which it declares itself, is the one its draws use, and samples matter only
 * to the pixel shaders which ask for them. Another version would cost the
 * application a compilation at the first draw which needs it. What a draw does
 * use must be what the complete key would have given, see shader_variant(). */
static void created_variant_contract(bool cached = false)
{
   using Words = std::vector<uint32_t>;
   static std::vector<Words> programs; // SPIR-V, that with the handle 0x1000 first
   static unsigned translated, imported, destroyed, boundVertex, boundPixel, draws;
   programs.clear(); translated = imported = destroyed = boundVertex = boundPixel = draws = 0;
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   adapter.vk.caps.sampleLocations = true; adapter.vk.caps.tirMsrtSamples = 14;
   adapter.vk.shaderProgramInterning = false; adapter.vk.graphicsShaderShortcut = cached;
   if (cached) {
      VkPhysicalDeviceShaderObjectPropertiesEXT props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_PROPERTIES_EXT};
      const uint64_t unique = (uint64_t(GetCurrentProcessId()) << 32) | GetTickCount();
      memcpy(props.shaderBinaryUUID, &unique, sizeof(unique)); props.shaderBinaryVersion = 34;
      adapter.vk.shaderCache = create_shader_cache(props); CHECK(adapter.vk.shaderCache);
   }
   /* The binary of a program is its SPIR-V here, so that an import shows what it is. */
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t n, const VkShaderCreateInfoEXT *info,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(n == 1 && info->codeSize > 20 && !(info->codeSize % 4));
      ++(info->codeType == VK_SHADER_CODE_TYPE_BINARY_EXT ? imported : translated);
      const auto *words = static_cast<const uint32_t *>(info->pCode);
      CHECK(words[0] == SpvMagicNumber);
      programs.emplace_back(words, words + info->codeSize / 4);
      *out = handle<VkShaderEXT>(0xfff + programs.size()); return VK_SUCCESS;
   };
   dev.vk.GetShaderBinaryDataEXT = [](VkDevice, VkShaderEXT shader, size_t *size, void *data) VKAPI_CALL {
      const Words &code = programs.at((uintptr_t)shader - 0x1000);
      if (data) { CHECK(*size >= 4 * code.size()); memcpy(data, code.data(), 4 * code.size()); }
      *size = 4 * code.size(); return VK_SUCCESS;
   };
   dev.vk.DestroyShaderEXT = [](VkDevice, VkShaderEXT, const VkAllocationCallbacks *) VKAPI_CALL { ++destroyed; };
   dev.vk.CmdBindShadersEXT = [](VkCommandBuffer, uint32_t n, const VkShaderStageFlagBits *stages, const VkShaderEXT *shaders) VKAPI_CALL {
      for (uint32_t i = 0; i < n; ++i) {
         if (stages[i] == VK_SHADER_STAGE_VERTEX_BIT) boundVertex = (uintptr_t)shaders[i];
         if (stages[i] == VK_SHADER_STAGE_FRAGMENT_BIT) boundPixel = (uintptr_t)shaders[i];
      }
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) VKAPI_CALL { ++draws; };
   D3D11_1DDI_DEVICEFUNCS table; device_fill_table11(&table);
   const D3D10DDI_HDEVICE h{&dev};

   /* float4 o = v0 + v1. The signature has a third register which nobody reads. */
   const UINT vertexTokens[] = {
      0x00010050, 20,
      0x0300005f, 0x001010f2, 0, 0x0300005f, 0x001010f2, 1,        // dcl_input v0, v1
      0x04000067, 0x001020f2, 0, 1,                                // dcl_output_siv o0, position
      0x07000000, 0x001020f2, 0, 0x00101e46, 0, 0x00101e46, 1,     // add o0, v0, v1
      0x0100003e};                                                 // ret
   enum { AsksCount = 1, AsksCoverage = 2 };
   std::vector<UINT> pixelTokens[4];
   for (UINT asks = 0; asks < 4; ++asks) {
      auto &code = pixelTokens[asks]; code = {0x00000050, 0};
      auto op = [&](std::initializer_list<UINT> words) { code.insert(code.end(), words); };
      op({0x04000863, 0x00101012, 0, 9});                                              // dcl_input_ps_sgv constant v0.x, is_front_face
      if (asks & AsksCoverage) op({0x0200005f, 0x00023001});                           // dcl_input vCoverage
      op({0x03000065, 0x001020f2, 0, 0x03000065, 0x001020f2, 1, 0x02000068, 1});       // dcl_output o0, o1; dcl_temps 1
      op({0x08000036, 0x001000f2, 0, 0x00004002, 1, 2, 3, 4});                         // mov r0, l(1, 2, 3, 4)
      op({0x0700003c, 0x00100042, 0, 0x0010002a, 0, 0x0010100a, 0});                   // or r0.z, r0.z, v0.x
      if (asks & AsksCount) op({0x0400086f, 0x00100012, 0, 0x0000e00a});               // sampleinfo_uint r0.x, rasterizer.x
      if (asks & AsksCoverage) op({0x0600003c, 0x00100022, 0, 0x0010001a, 0, 0x0002300a}); // or r0.y, r0.y, vCoverage.x
      op({0x05000036, 0x001020f2, 0, 0x00100e46, 0, 0x05000036, 0x001020f2, 1, 0x00100e46, 0, 0x0100003e}); // mov o0, r0; mov o1, r0; ret
      code[1] = code.size();
   }
   /* Component types of a signature: 0 unknown, 1 uint, 2 sint, 3 float. */
   auto entry = [](UINT reg, UINT type, D3D10_SB_NAME name = D3D10_SB_NAME_UNDEFINED) {
      D3D11_1DDIARG_SIGNATURE_ENTRY2 e{}; e.SystemValue = name; e.Register = reg; e.Mask = 15;
      e.RegisterComponentType = static_cast<decltype(e.RegisterComponentType)>(type); return e;
   };
   constexpr UINT classOf[] = {0, 1, 2, 0};
   struct Object {
      alignas(Shader) BYTE memory[sizeof(Shader)];
      UINT kind, types[2]; // of a pixel shader AsksCount and AsksCoverage, 4 for the vertex shader
      std::vector<uint64_t> versions;
      Shader *shader() { return reinterpret_cast<Shader *>(memory); }
   };
   auto create = [&](Object &o, UINT kind, UINT type0, UINT type1, UINT unread) {
      o.kind = kind; o.types[0] = type0; o.types[1] = type1; o.versions.clear();
      D3D11_1DDIARG_SIGNATURE_ENTRY2 values[] = {entry(0, type0), entry(1, type1), entry(2, unread)};
      auto position = entry(0, 3, D3D10_SB_NAME_POSITION), face = entry(0, 1, D3D10_SB_NAME_IS_FRONT_FACE);
      face.Mask = 1;
      const bool vertex = kind == 4;
      D3D11_1DDIARG_STAGE_IO_SIGNATURES io{};
      if (vertex) { io.pInputSignature = values; io.NumInputSignatureEntries = 3; io.pOutputSignature = &position; io.NumOutputSignatureEntries = 1; }
      else { io.pInputSignature = &face; io.NumInputSignatureEntries = 1; io.pOutputSignature = values; io.NumOutputSignatureEntries = 2; }
      (vertex ? table.pfnCreateVertexShader : table.pfnCreatePixelShader)
         (h, vertex ? vertexTokens : pixelTokens[kind].data(), {o.memory}, {}, &io);
      CHECK(!setErrorCalls && o.shader()->variants.size() == 1);
   };
   /* What the complete key gives, compiled from a signature without types. */
   std::map<std::pair<UINT, uint64_t>, Words> expected;
   Object plain[5];
   auto complete = [&](UINT kind, uint64_t key) -> const Words & {
      auto &words = expected[{kind, key}];
      if (words.empty()) {
         const unsigned before[] = {translated, imported};
         const VkShaderEXT shader = shader_variant(plain[kind].shader(), key); CHECK(shader);
         words = programs.at((uintptr_t)shader - 0x1000);
         translated = before[0]; imported = before[1];
      }
      return words;
   };
   for (UINT kind = 0; kind < 5; ++kind) create(plain[kind], kind, 0, 0, 0);

   /* Targets of three numeric classes for either slot, with one, four and eight samples. */
   constexpr UINT sampleCounts[] = {1, 4, 8};
   Resource images[3][2][3]; View targets[3][2][3];
   for (UINT i = 0; i < 18; ++i) {
      Resource &r = images[i / 6][i / 3 % 2][i % 3]; View &v = targets[i / 6][i / 3 % 2][i % 3];
      r.dev = v.dev = &dev; r.kind = ResKind::Image; r.samples = VkSampleCountFlagBits(sampleCounts[i / 6]);
      r.storage.image = handle<VkImage>(700 + i); r.storage.layoutReady = true;
      v.res = &r; v.type = ViewType::RTV; v.width = v.height = 32; v.formatFlags = i % 3 == 1 ? FMT_UINT : i % 3 == 2 ? FMT_SINT : 0;
      v.cache[0] = {r.storage.image, handle<VkImageView>(800 + i), false};
   }
   /* A layout for each pair of classes, and for those of the register nobody reads. */
   constexpr DXGI_FORMAT formats[] = {DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT};
   alignas(ElementLayout) BYTE layouts[27][sizeof(ElementLayout)];
   for (UINT i = 0; i < 27; ++i) {
      D3D10DDIARG_INPUT_ELEMENT_DESC elements[3]{};
      for (UINT reg = 0; reg < 3; ++reg) {
         elements[reg].Format = formats[reg == 0 ? i % 3 : reg == 1 ? i / 3 % 3 : i / 9];
         elements[reg].AlignedByteOffset = 16 * reg; elements[reg].InputRegister = reg;
      }
      const D3D10DDIARG_CREATEELEMENTLAYOUT layout{elements, 3};
      table.pfnCreateElementLayout(h, &layout, {layouts[i]}, {});
   }
   D3D10_DDI_VIEWPORT viewport{}; viewport.Width = viewport.Height = 32; viewport.MaxDepth = 1;
   table.pfnSetViewports(h, 1, 15, &viewport);
   RasterizerState rasters[2]{}; rasters[1].forceSampleCount = true;
   table.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

   uint32_t seed = 1; auto pick = [&](UINT n) { seed = seed * 1664525 + 1013904223; return (seed >> 8) % n; };
   constexpr UINT vertexTypes = 16, pixelTypes = 16;
   std::unique_ptr<Object[]> vertex(new Object[vertexTypes]), pixel(new Object[4 * pixelTypes]);
   unsigned counted = 0, atDraws = 0, declared = 0;
   for (UINT round = 0; round < (cached ? 2u : 1u); ++round) {
      if (round) { // By now everything is in the cache.
         for (uint64_t classes = 0; classes < 16; ++classes) {
            if (classes % 4 == 3 || classes / 4 == 3) continue;
            complete(4, classes);
            for (UINT i = 0; i < 24; ++i)
               complete(i % 4, classes | uint64_t(sampleCounts[i / 8] - 1) << 32 | (i / 4 % 2 && i / 8 ? PS_FORCED_SINGLE_COVERAGE_BIT : 0));
         }
         disk_cache_wait_for_idle(adapter.vk.shaderCache);
      }
      const unsigned before[] = {translated, imported};
      for (UINT i = 0; i < vertexTypes; ++i) create(vertex[i], 4, i % 4, i / 4, pick(4));
      for (UINT i = 0; i < 4 * pixelTypes; ++i) create(pixel[i], i / 16, i % 4, i / 4 % 4, 0);
      const unsigned objects = vertexTypes + 4 * pixelTypes;
      CHECK(translated - before[0] + imported - before[1] == objects && (!round || translated == before[0]));
      UINT v = 0, p = 0, layout = 0, samples = 0, slots[2] = {}, forced = 0;
      auto change = [&](UINT what) {
         switch (what) {
         case 0: v = pick(vertexTypes); table.pfnVsSetShader(h, {vertex[v].memory}); break;
         case 1: p = pick(4 * pixelTypes); table.pfnPsSetShader(h, {pixel[p].memory}); break;
         case 2: layout = pick(27); table.pfnIaSetInputLayout(h, {layouts[layout]}); break;
         case 3: forced = pick(3) == 0; table.pfnSetRasterizerState(h, {&rasters[forced]}); break;
         default: { // The value 3 stands for a slot without a target.
            samples = pick(3); do { slots[0] = pick(4); slots[1] = pick(4); } while (slots[0] == 3 && slots[1] == 3);
            D3D10DDI_HRENDERTARGETVIEW views[2];
            for (UINT i = 0; i < 2; ++i) views[i].pDrvPrivate = slots[i] == 3 ? nullptr : &targets[samples][i][slots[i]];
            table.pfnSetRenderTargets(h, views, 2, 6, {}, nullptr, nullptr, 0, 0, 0, 0);
         }
         }
      };
      for (UINT what = 0; what < 4; ++what) change(what);
      for (UINT step = 0; step < 6000; ++step) {
         change(step ? pick(5) : 4);
         Object &vs = vertex[v], &ps = pixel[p];
         const uint64_t vertexKey = layout % 3 | layout / 3 % 3 << 2;
         const uint64_t all = uint64_t(sampleCounts[samples] - 1) << 32 | (forced && samples ? PS_FORCED_SINGLE_COVERAGE_BIT : 0);
         const uint64_t asked = all & ((ps.kind & AsksCount ? PS_SAMPLES_BITS : 0) |
                                       (ps.kind & AsksCoverage ? PS_FORCED_SINGLE_COVERAGE_BIT : 0));
         uint64_t classes = 0; // An output without a target counts as what the shader declares.
         for (UINT i = 0; i < 2; ++i) classes |= uint64_t(slots[i] == 3 ? classOf[ps.types[i]] : slots[i]) << (2 * i);
         /* Only a version which nobody has needed yet is compiled, or comes from the cache. */
         unsigned news = 0;
         auto need = [&](Object &o, uint64_t version) {
            if (o.versions.empty()) o.versions.push_back(classOf[o.types[0]] | classOf[o.types[1]] << 2);
            if (std::find(o.versions.begin(), o.versions.end(), version) == o.versions.end()) { o.versions.push_back(version); ++news; }
            else if (o.versions[0] == version && version) ++declared;
         };
         const unsigned known = translated + imported, spirv = translated;
         table.pfnDraw(h, 3, 0);
         need(vs, vertexKey); need(ps, classes | asked);
         CHECK(!setErrorCalls && draws == ++counted && translated + imported == known + news && (!round || translated == spirv));
         atDraws += news;
         const Words &wantVertex = complete(4, vertexKey), &wantPixel = complete(ps.kind, classes | all); // may add programs
         CHECK(programs.at(boundVertex - 0x1000) == wantVertex && programs.at(boundPixel - 0x1000) == wantPixel);
      }
      for (UINT i = 0; i < vertexTypes; ++i) table.pfnDestroyShader(h, {vertex[i].memory});
      for (UINT i = 0; i < 4 * pixelTypes; ++i) table.pfnDestroyShader(h, {pixel[i].memory});
   }
   for (Object &o : plain) table.pfnDestroyShader(h, {o.memory});
   for (auto &row : images) for (auto &slot : row) for (Resource &r : slot) r.storage.image = VK_NULL_HANDLE;
   CHECK(SUCCEEDED(flush(&dev, false))); completedValue = dev.submitted; retire(&dev, true);
   CHECK(destroyed == programs.size() && declared > 1000 && atDraws > 100 && !setErrorCalls);
   cmd_destroy(&dev);
   if (cached) adapter.vk.close();
   std::printf("PASS: %u draws use the version compiled at creation, %u of them with integers, and need %u others%s; "
               "each is the one of the complete key (CPU control)\n", counted, declared, atDraws, cached ? ", from the cache the second time" : "");
}

#include "native/compute_sources.h"

#include "native/shader_signature.h"
#include "native/tess_cases.h"

static void stream_output_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   auto &caps = adapter.vk.caps;
   caps.transformFeedback = true; caps.maxFeedbackBuffer = UINT_MAX;
   caps.maxFramebufferWidth = caps.maxFramebufferHeight = 1024;
   D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
   const D3D10DDI_HDEVICE device{&dev};
   const char source[] =
      "struct Vertex {float4 p:SV_Position;}; [maxvertexcount(3)] void main(triangle Vertex v[3],"
      "inout TriangleStream<Vertex> stream) { [unroll] for(uint i=0;i<3;++i) stream.Append(v[i]); }";
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll"); CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile")));
   ID3DBlob *blob = nullptr, *error = nullptr;
   CHECK(compile && SUCCEEDED(compile(source, sizeof(source)-1, nullptr, nullptr, nullptr, "main", "gs_5_0",
                                       0, 0, &blob, &error)));
   Signature sig(static_cast<const UINT *>(blob->GetBufferPointer()), blob->GetBufferSize() / 4);
   CHECK(sig.code && sig.outputs.size() == 1);
   const UINT stride = 16;
   D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY entries[] = {
      {0, 0, D3D10_SO_DDI_REGISTER_INDEX_DENOTING_GAP, 1}, {0, 0, sig.outputs[0].Register, 6}};
   D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT so{sig.code, entries, 2, &stride, 1, UINT_MAX};
   alignas(Shader) BYTE storage[sizeof(Shader)]{};
   dev.vk.CreateShadersEXT = [](VkDevice, UINT n, const VkShaderCreateInfoEXT *info,
                                 const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(n == 1 && info->stage == VK_SHADER_STAGE_GEOMETRY_BIT && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT);
      FILE *f = std::fopen(shaderOutput, "wb"); CHECK(f);
      CHECK(std::fwrite(info->pCode, 1, info->codeSize, f) == info->codeSize && !std::fclose(f));
      *out = handle<VkShaderEXT>(801); return VK_SUCCESS;
   };
   // Unsupported declarations must fail before constructing a backend shader.
   entries[1].OutputSlot = 1;
   table.pfnCreateGeometryShaderWithStreamOutput(device, &so, {storage}, {}, &sig.io);
   CHECK(setErrorCalls == 1 && lastError == DXGI_ERROR_UNSUPPORTED);
   entries[1].OutputSlot = 0;
   const UINT shortStride = 8;
   so.BufferStridesInBytes = &shortStride;
   table.pfnCreateGeometryShaderWithStreamOutput(device, &so, {storage}, {}, &sig.io);
   CHECK(setErrorCalls == 2 && lastError == E_INVALIDARG);
   so.BufferStridesInBytes = &stride;
   lastError = S_OK; setErrorCalls = 0;
   for (UINT raster : {0u, UINT_MAX}) {
      so.RasterizedStream = raster;
      shaderOutput = raster ? "tgd3d-so-discard.spv" : "tgd3d-so-raster.spv";
      table.pfnCreateGeometryShaderWithStreamOutput(device, &so, {storage}, {}, &sig.io);
      CHECK(!setErrorCalls);
      if (!raster) table.pfnDestroyShader(device, {storage});
   }
   shaderOutput = nullptr;
   if (error) error->Release();
   blob->Release(); FreeLibrary(module);
   table.pfnGsSetShader(device, {storage});
   Shader vs; vs.dev = &dev; vs.variants.push_back({0, handle<VkShaderEXT>(802)});
   dev.stage[STAGE_VS].shader = &vs;
   Chunk chunk; chunk.buffer = handle<VkBuffer>(803);
   Resource data; data.dev = &dev; data.bind = D3D10_DDI_BIND_STREAM_OUTPUT | D3D10_DDI_BIND_VERTEX_BUFFER;
   data.slice = {&chunk, 64, 256}; data.size = 256; data.soCounter = {&chunk, 384, 4};
   dev.vk.CmdFillBuffer = [](VkCommandBuffer, VkBuffer b, VkDeviceSize off, VkDeviceSize size, UINT value) VKAPI_CALL {
      CHECK(b == handle<VkBuffer>(803) && off == 384 && size == 4 && value == 16); events.push_back(10);
   };
   dev.vk.CmdBindTransformFeedbackBuffersEXT = [](VkCommandBuffer, UINT slot, UINT n, const VkBuffer *b,
                                                    const VkDeviceSize *off, const VkDeviceSize *size) VKAPI_CALL {
      CHECK(!slot && n == 1 && *b == handle<VkBuffer>(803) && *off == 64 && *size == 256); events.push_back(11);
   };
   dev.vk.CmdBeginTransformFeedbackEXT = [](VkCommandBuffer, UINT slot, UINT n, const VkBuffer *b, const VkDeviceSize *off) VKAPI_CALL {
      CHECK(!slot && n == 1 && *b == handle<VkBuffer>(803) && *off == 384); events.push_back(12);
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT n, UINT instances, UINT start, UINT) VKAPI_CALL {
      CHECK(n == 3 && instances == 1 && !start); events.push_back(13);
   };
   dev.vk.CmdEndTransformFeedbackEXT = [](VkCommandBuffer, UINT slot, UINT n, const VkBuffer *b, const VkDeviceSize *off) VKAPI_CALL {
      CHECK(!slot && n == 1 && *b == handle<VkBuffer>(803) && *off == 384); events.push_back(14);
   };
   dev.vk.CmdDrawIndirectByteCountEXT = [](VkCommandBuffer, UINT n, UINT first, VkBuffer b, VkDeviceSize at,
                                           UINT subtract, UINT vertexStride) VKAPI_CALL {
      CHECK(n == 1 && !first && b == handle<VkBuffer>(803) && at == 384 && subtract == 16 && vertexStride == 16);
      events.push_back(15);
   };
   D3D10DDI_HRESOURCE target{&data};
   UINT offset = 15;
   table.pfnSoSetTargets(device, 1, 0, &target, &offset);
   CHECK(setErrorCalls == 1 && lastError == E_INVALIDARG && !dev.soTargets[0] && events.empty());
   setErrorCalls = 0; lastError = S_OK;
   offset = 16;
   table.pfnSoSetTargets(device, 1, 0, &target, &offset);
   table.pfnDraw(device, 3, 0);
   CHECK(data.soVertexStride == stride && data.sliceLastWrite == dev.recordingSeq());
   table.pfnSoSetTargets(device, 0, 1, nullptr, nullptr);
   offset = UINT_MAX;
   table.pfnSoSetTargets(device, 1, 0, &target, &offset);
   const unsigned previousBarriers = barriers;
   table.pfnDraw(device, 3, 0);
   CHECK(barriers > previousBarriers);
   table.pfnSoSetTargets(device, 0, 1, nullptr, nullptr);
   table.pfnGsSetShader(device, {});
   Resource image; image.dev = &dev; image.kind = ResKind::Image;
   image.storage.image = handle<VkImage>(804); image.storage.layoutReady = true;
   View view; view.dev = &dev; view.res = &image; view.type = ViewType::RTV; view.width = view.height = view.layers = 1;
   view.cache[0] = {image.storage.image, handle<VkImageView>(805), false};
   end_rendering(&dev); dev.rtv[0] = &view; dev.viewportCount = 1;
   dev.viewports[0].Width = dev.viewports[0].Height = 1;
   dev.vb[0] = {&data, 32, 16};
   table.pfnDrawAuto(device);
   CHECK(events == std::vector<unsigned>({10,11,12,13,14,11,12,13,14,15}));
   CHECK(!setErrorCalls && !cpuWaits && !cpuSignals);
   table.pfnDestroyShader(device, {storage}); retire(&dev, true); cmd_destroy(&dev);
   std::puts("PASS: GS stream output via DDI, gap and component mask, GPU cursor reset/append and DrawAuto replay (CPU control)");
}

static void so_producer_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   auto &caps = adapter.vk.caps;
   caps.transformFeedback = caps.tessellationShader = true;
   caps.graphicsUavSlots = D3D_UAV_SLOTS;
   caps.graphicsUavStages = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
   D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
   const D3D10DDI_HDEVICE h{&dev};
   static unsigned calls;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT n, const VkShaderCreateInfoEXT *info,
                                const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(n == 1 && (info->stage == VK_SHADER_STAGE_VERTEX_BIT || info->stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT));
      if (shaderOutput) {
         FILE *f = std::fopen(shaderOutput, "wb"); CHECK(f);
         CHECK(std::fwrite(info->pCode, 1, info->codeSize, f) == info->codeSize && !std::fclose(f));
      }
      *out = handle<VkShaderEXT>(900 + ++calls); return VK_SUCCESS;
   };
   for (bool domain : {false, true}) {
      Signature sig(domain ? line_ds : line_replay_vs, domain ? std::size(line_ds) : std::size(line_replay_vs));
      CHECK(sig.code && sig.outputs.size() == 2);
      alignas(Shader) BYTE producerMemory[sizeof(Shader)]{}, soMemory[sizeof(Shader)]{};
      const D3D10DDI_HSHADER prod{producerMemory}, so{soMemory};
      if (domain) table.pfnCreateDomainShader(h, sig.code, prod, {}, &sig.tess);
      else table.pfnCreateVertexShader(h, sig.code, prod, {}, &sig.io);
      CHECK(!setErrorCalls);
      Shader *producer = reinterpret_cast<Shader *>(producerMemory);
      UINT stride = 20;
      D3D11DDIARG_STREAM_OUTPUT_DECLARATION_ENTRY fields[] = {
         {0, 0, sig.outputs[0].Register, 15}, {0, 0, sig.outputs[1].Register, 1}};
      D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT args{nullptr, fields, 2, &stride, 1, 0};
      const uint64_t key = domain ? producer->tessIoMask : 0;
      const VkShaderEXT ordinary = shader_variant(producer, key);
      VkShaderEXT first = VK_NULL_HANDLE;
      for (UINT i = 0; i < 3; ++i) {
         // Recreate the object in the same private memory. Only the third
         // declaration changes the byte layout. The cached variant owns it.
         args.pShaderCode = i ? sig.code : nullptr;
         if (i == 2) stride = 24;
         const unsigned before = calls;
         table.pfnCreateGeometryShaderWithStreamOutput(h, &args, so, {}, i ? &sig.io : nullptr);
         auto *state = reinterpret_cast<Shader *>(soMemory);
         CHECK(!setErrorCalls && state->soPassthrough && state->variants.empty() && calls == before);
         shaderOutput = i == 0 ? (domain ? "tgd3d-so-ds.spv" : "tgd3d-so-vs.spv") : nullptr;
         VkShaderEXT capture = shader_variant(producer, key, state->so);
         CHECK(capture && capture != ordinary && calls == before + (i != 1));
         if (i == 0) first = capture;
         if (i == 1) CHECK(first == capture);
         if (i == 2) CHECK(first != capture);
         shaderOutput = nullptr;
         table.pfnDestroyShader(h, so);
         CHECK(shader_variant(producer, key) == ordinary);
      }
      table.pfnDestroyShader(h, prod); retire(&dev, true);
   }
   std::puts("PASS: signature-only SO compiles on VS/DS, shares equivalent declarations and separates strides and ordinary shaders");
}

static void tess_shader_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   auto &caps = adapter.vk.caps;
   caps.tessellationShader = true; caps.graphicsUavSlots = D3D_UAV_SLOTS;
   caps.graphicsUavStages = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
   D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
   static UINT compiled;
   compiled = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT count, const VkShaderCreateInfoEXT *info,
                                 const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1 && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT && info->codeSize > 20);
      CHECK(info->stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT ? info->nextStage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT :
            info->stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT && info->nextStage == (VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT));
      FILE *f = std::fopen(shaderOutput, "wb"); CHECK(f);
      CHECK(std::fwrite(info->pCode, 1, info->codeSize, f) == info->codeSize); std::fclose(f);
      *out = handle<VkShaderEXT>(0x500 + ++compiled); return VK_SUCCESS;
   };
   alignas(Shader) BYTE storage[sizeof(Shader)]{};
   uint64_t outputs[std::size(tess_test::hulls)]{};
   auto check = [&](const tess_test::Blob &blob, UINT index, bool hull) {
      Signature sig(blob.code, blob.words);
      CHECK(sig.code && !sig.patch.empty() && table.pfnCalcPrivateTessellationShaderSize({&dev}, sig.code, &sig.tess) == sizeof(Shader));
      char file[64]; std::snprintf(file, sizeof(file), "tgd3d-tess-%s-%u.spv", hull ? "hs" : "ds", index);
      shaderOutput = file;
      D3D10DDI_HSHADER h{storage}; lastError = S_OK;
      (hull ? table.pfnCreateHullShader : table.pfnCreateDomainShader)({&dev}, sig.code, h, {}, &sig.tess);
      CHECK(SUCCEEDED(lastError));
      auto *sh = reinterpret_cast<Shader *>(storage);
      CHECK(sh->stage == (hull ? STAGE_HS : STAGE_DS) && sh->patchConstants.size() == sig.patch.size() && sh->tessIoMask);
      CHECK(sh->uavMask == (UINT64_C(1) << (hull ? 62 : 63)) && sh->samplerMask == (1u << 3) && sh->cbMask == (1u << 13));
      if (hull) {
         outputs[index] = sh->tessIoMask;
         CHECK(sh->inputControlPoints > 0 && sh->inputControlPoints <= 32);
      } else {
         UINT before = compiled; // Behind a hull shader which writes just what it reads.
         CHECK(shader_variant(sh, sh->tessIoMask) && compiled == before);
         if (index == tess_test::Triangle) {
            CHECK(outputs[tess_test::Tri] != outputs[tess_test::Wide]);
            shaderOutput = "tgd3d-tess-ds-wide.spv";
            CHECK(shader_variant(sh, outputs[tess_test::Wide]));
            before = compiled;
            CHECK(shader_variant(sh, outputs[tess_test::Wide]) && compiled == before);
         }
      }
      table.pfnDestroyShader({&dev}, h); retire(&dev, true);
   };
   for (UINT i = 0; i < std::size(tess_test::hulls); ++i) check(tess_test::hulls[i], i, true);
   for (UINT i = 0; i < std::size(tess_test::domains); ++i) check(tess_test::domains[i], i, false);
   shaderOutput = nullptr;
   std::puts("PASS: SM5 hull/domain DDI creation, patch constants, sparse producer linkage, SRV/CB/sampler and UAV slots (CPU control)");
}

static void compute_shader_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   adapter.vk.caps.compute = true;
   adapter.vk.shaderProgramInterning = true;
   dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *info,
                                        const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
      CHECK(info->bindingCount > 0 && info->bindingCount <= D3D_CB_SLOTS+D3D_SAMPLER_SLOTS+D3D_SRV_SLOTS+2*D3D_UAV_SLOTS);
      bool seen[D3D_CB_SLOTS+D3D_SAMPLER_SLOTS+D3D_SRV_SLOTS+2*D3D_UAV_SLOTS]{};
      for (UINT i=0;i<info->bindingCount;++i) {
         const auto &b=info->pBindings[i];
         CHECK(b.binding < std::size(seen) && !seen[b.binding] && b.descriptorCount == 1 &&
               b.stageFlags == VK_SHADER_STAGE_COMPUTE_BIT);
         seen[b.binding]=true;
      }
      *out=handle<VkDescriptorSetLayout>(0xc0); return VK_SUCCESS;
   };
   dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *info,
                                   const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
      CHECK(info->setLayoutCount == 1 && *info->pSetLayouts == handle<VkDescriptorSetLayout>(0xc0));
      *out=handle<VkPipelineLayout>(0xc1); return VK_SUCCESS;
   };
   dev.vk.CreateShadersEXT = [](VkDevice,UINT count,const VkShaderCreateInfoEXT *info,
                                const VkAllocationCallbacks *,VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1 && info->stage == VK_SHADER_STAGE_COMPUTE_BIT && !info->nextStage &&
            info->setLayoutCount == 1 && *info->pSetLayouts == handle<VkDescriptorSetLayout>(0xc0) &&
            info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT && info->codeSize >= 20);
      ++shaderBackendCalls;
      FILE *file = fopen(shaderOutput,"wb"); CHECK(file);
      CHECK(fwrite(info->pCode,1,info->codeSize,file)==info->codeSize && !fclose(file));
      *out=handle<VkShaderEXT>(0xc2);return VK_SUCCESS;
   };
   dev.vk.DestroyDescriptorSetLayout=[](VkDevice,VkDescriptorSetLayout h,const VkAllocationCallbacks *) VKAPI_CALL{CHECK(h==handle<VkDescriptorSetLayout>(0xc0));};
   dev.vk.DestroyPipelineLayout=[](VkDevice,VkPipelineLayout h,const VkAllocationCallbacks *) VKAPI_CALL{CHECK(h==handle<VkPipelineLayout>(0xc1));};
   dev.vk.DestroyShaderEXT=[](VkDevice,VkShaderEXT h,const VkAllocationCallbacks *) VKAPI_CALL{CHECK(h==handle<VkShaderEXT>(0xc2));};
   D3D11_1DDI_DEVICEFUNCS t{};device_fill_table11(&t);
   struct Case { const char *source, *profile, *file; UINT bindings; };
   const Case cases[] = {
      {compute_produce, "cs_5_0", "tgd3d-cs-produce.spv", 11},
      {compute_consume, "cs_5_0", "tgd3d-cs-consume.spv", 6},
      {compute_downlevel, "cs_4_0", "tgd3d-cs40.spv", 4},
      {compute_downlevel, "cs_4_1", "tgd3d-cs41.spv", 4},
   };
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll"); CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile")));
   CHECK(compile);
   for (const auto &item : cases) {
      ID3DBlob *blob = nullptr, *error = nullptr;
      HRESULT hr = compile(item.source, strlen(item.source), nullptr, nullptr, nullptr, "main",
                           item.profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &error);
      if (error) {
         std::fwrite(error->GetBufferPointer(), 1, error->GetBufferSize(), stderr);
         error->Release();
      }
      CHECK(SUCCEEDED(hr) && blob);
      dxbc_spv::dxbc::Container container(blob->GetBufferPointer(), blob->GetBufferSize());
      auto program = container.getCodeChunk();
      CHECK(program && program.getSize() >= 16);
      shaderOutput=item.file;
      alignas(Shader) BYTE storage[sizeof(Shader)], duplicate[sizeof(Shader)];
      D3D10DDI_HSHADER handle{storage};
      shaderBackendCalls = 0;
      t.pfnCreateComputeShader({&dev}, static_cast<const UINT *>(program.getData(8)), handle, {});
      t.pfnCreateComputeShader({&dev}, static_cast<const UINT *>(program.getData(8)), {duplicate}, {});
      blob->Release();
      auto *sh=reinterpret_cast<Shader *>(storage);
      CHECK(SUCCEEDED(lastError) && sh->stage==STAGE_CS && sh->variants.size()==1 &&
            sh->bindings.size()==item.bindings);
      auto *other = reinterpret_cast<Shader *>(duplicate);
      CHECK(other->variants.size() == 1 && sh->variants[0].program &&
            sh->variants[0].program == other->variants[0].program && shaderBackendCalls == 1);
      t.pfnCsSetShader({&dev},handle);
      CHECK(dev.stage[STAGE_CS].shader==sh && !dev.stage[STAGE_PS].shader);
      t.pfnDestroyShader({&dev},handle);
      CHECK(!dev.stage[STAGE_CS].shader);
      retire(&dev,true);
      CHECK(shader_variant(other, 0) == (VkShaderEXT)(uintptr_t)0xc2);
      t.pfnDestroyShader({&dev}, {duplicate});
      retire(&dev,true);
   }
   FreeLibrary(module);
   std::puts("PASS: four compute shader translations, typed register layouts, independent stage binding and retired shader/layout objects");
}

static void sampled_shader_contract(const char *source, const char *outputPath)
{
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll"); CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile")));
   CHECK(compile);
   ID3DBlob *code = nullptr, *error = nullptr;
   HRESULT hr = compile(source, strlen(source), "tgd3d-control", nullptr, nullptr,
                        "main", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error);
   if (error) { std::fwrite(error->GetBufferPointer(), 1, error->GetBufferSize(), stderr); error->Release(); }
   CHECK(SUCCEEDED(hr) && code);
   shader_contract(static_cast<const BYTE *>(code->GetBufferPointer()), false, outputPath, true);
   code->Release(); FreeLibrary(module);
   std::puts("PASS: SM4 sampled image, sampler and constant buffer 13 reflection and SPIR-V");
}

static void msaa_shader_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   adapter.vk.shaderProgramInterning = adapter.vk.graphicsShaderShortcut = false;
   static UINT expected, calls;
   expected = 1; calls = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT n, const VkShaderCreateInfoEXT *info,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(n == 1 && info->stage == VK_SHADER_STAGE_FRAGMENT_BIT);
      const auto *p = static_cast<const UINT *>(info->pCode);
      const size_t words = info->codeSize / 4;
      float fp = float(expected); UINT bits;memcpy(&bits, &fp, sizeof(bits));
      bool constant = false;
      for (size_t i = 5; i < words;) {
         const UINT length = p[i] >> 16, op = p[i] & 0xffff;
         CHECK(length && i + length <= words);
         if (op == 43 && length == 4 && (p[i + 3] == expected || p[i + 3] == bits)) constant = true;
         // MSAA high key bits must not accidentally turn SV_Target1 into
         // dual-source Index1 at Location0.
         if (op == 71 && length == 4 && p[i + 2] == 32) CHECK(p[i + 3] != 1);
         i += length;
      }
      CHECK(constant);*out = handle<VkShaderEXT>(1200 + ++calls);return VK_SUCCESS;
   };
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll");CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile")));CHECK(compile);
   const char *source = "struct O{float4 a:SV_Target0;float4 b:SV_Target1;};"
      "O main(){O o;o.a=(float)GetRenderTargetSampleCount();o.b=float4(.2,.3,.6,.7);return o;}";
   ID3DBlob *code = nullptr, *errors = nullptr;
   HRESULT hr = compile(source, strlen(source), nullptr, nullptr, nullptr, "main", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
   if(errors){std::fwrite(errors->GetBufferPointer(),1,errors->GetBufferSize(),stderr);errors->Release();}
   CHECK(SUCCEEDED(hr) && code);
   Signature sig(static_cast<const UINT *>(code->GetBufferPointer()), code->GetBufferSize()/4);
   D3D11_1DDI_DEVICEFUNCS t;device_fill_table11(&t);
   alignas(Shader) BYTE memory[sizeof(Shader)];t.pfnCreatePixelShader({&dev},sig.code,{memory},{},&sig.io);
   CHECK(!setErrorCalls && calls == 1);auto *shader = reinterpret_cast<Shader *>(memory);
   VkShaderEXT four = VK_NULL_HANDLE;
   for (UINT samples : {4u,8u,4u,1u}) {
      expected = samples;auto handle = shader_variant(shader, UINT64_C(1) * (samples-1) << 32);CHECK(handle);
      if(samples==4){if(four)CHECK(handle==four);else four=handle;}
   }
   CHECK(calls == 3 && shader->variants.size() == 3 && !setErrorCalls);
   expected = 4;
   CHECK(shader_variant(shader, (UINT64_C(3) << 32) | PS_FORCED_SINGLE_COVERAGE_BIT));
   CHECK(calls == 4 && shader->variants.size() == 4 && !setErrorCalls);
   t.pfnDestroyShader({&dev},{memory});retire(&dev,true);code->Release();FreeLibrary(module);
   std::puts("PASS: PS storage sample-count1/4/8 specialization, full high-bit variant reuse and independent MRT output decoration (CPU translation)");
}

/* Check the emitted shader's data flow, not just the presence of an opcode:
 * output color is either the raw input mask or (mask != 0 ? 1 : 0), while
 * output SV_Coverage remains the explicitly requested mask2 in both modes. */
static void check_coverage_spirv(const UINT *p, size_t words, bool single)
{
   CHECK(words >= 5 && p[0] == SpvMagicNumber && p[3] && p[3] < 65536);
   const UINT bound = p[3];
   std::vector<UINT> literal(bound), base(bound), storage(bound, UINT_MAX);
   std::vector<bool> constant(bound), maskBuiltin(bound), location0(bound);
   for (size_t i = 5; i < words;) {
      const UINT n = p[i] >> 16, op = p[i] & 0xffff; CHECK(n && i + n <= words);
      if (op == SpvOpConstant && n == 4) { constant[p[i+2]] = true; literal[p[i+2]] = p[i+3]; }
      if (op == SpvOpVariable && n >= 4) { base[p[i+2]] = p[i+2]; storage[p[i+2]] = p[i+3]; }
      if (op == SpvOpDecorate && n == 4) {
         if (p[i+2] == SpvDecorationBuiltIn && p[i+3] == SpvBuiltInSampleMask) maskBuiltin[p[i+1]] = true;
         if (p[i+2] == SpvDecorationLocation && p[i+3] == 0) location0[p[i+1]] = true;
      }
      i += n;
   }
   UINT input = 0, output = 0, target = 0;
   for (UINT i = 1; i < bound; ++i) {
      if (maskBuiltin[i] && storage[i] == SpvStorageClassInput) input = i;
      if (maskBuiltin[i] && storage[i] == SpvStorageClassOutput) output = i;
      if (location0[i] && storage[i] == SpvStorageClassOutput) target = i;
   }
   CHECK(input && output && target);
   std::vector<bool> raw(bound), nonzero(bound), normalized(bound);
   bool targetStored = false, maskStored = false;
   auto isConstant = [&](UINT id, UINT value) { return id < bound && constant[id] && literal[id] == value; };
   for (size_t i = 5; i < words;) {
      const UINT n = p[i] >> 16, op = p[i] & 0xffff;
      if ((op == SpvOpAccessChain || op == SpvOpInBoundsAccessChain) && n >= 5)
         base[p[i+2]] = base[p[i+3]];
      if (op == SpvOpLoad && n >= 4 && base[p[i+3]] == input) raw[p[i+2]] = true;
      if (op == SpvOpINotEqual && n == 5)
         nonzero[p[i+2]] = (raw[p[i+3]] && isConstant(p[i+4], 0)) ||
                           (raw[p[i+4]] && isConstant(p[i+3], 0));
      if (op == SpvOpSelect && n == 6)
         normalized[p[i+2]] = nonzero[p[i+3]] && isConstant(p[i+4], 1) && isConstant(p[i+5], 0);
      if ((op == SpvOpBitcast || op == SpvOpCopyObject || op == SpvOpCompositeConstruct) && n >= 4) {
         raw[p[i+2]] = raw[p[i+3]]; normalized[p[i+2]] = normalized[p[i+3]];
         if (op != SpvOpCompositeConstruct) {
            constant[p[i+2]] = constant[p[i+3]]; literal[p[i+2]] = literal[p[i+3]];
            base[p[i+2]] = base[p[i+3]];
         }
      }
      if (op == SpvOpStore && n >= 3) {
         if (base[p[i+1]] == output) { CHECK(isConstant(p[i+2], 2)); maskStored = true; }
         if (base[p[i+1]] == target) {
            CHECK(single ? normalized[p[i+2]] : raw[p[i+2]]); targetStored = true;
         }
      }
      i += n;
   }
   CHECK(targetStored && maskStored);
}

static void forced1_coverage_shader_contract()
{
   reset(); Adapter adapter; Device dev; init_device(dev, &adapter);
   adapter.vk.shaderProgramInterning = true; adapter.vk.graphicsShaderShortcut = false;
   static bool single;
   static UINT calls;
   single = false; calls = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT n, const VkShaderCreateInfoEXT *info,
                               const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(n == 1 && info->stage == VK_SHADER_STAGE_FRAGMENT_BIT && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT);
      check_coverage_spirv(static_cast<const UINT *>(info->pCode), info->codeSize / 4, single);
      *out = handle<VkShaderEXT>(1500 + ++calls); return VK_SUCCESS;
   };
   HMODULE module = LoadLibraryW(L"d3dcompiler_47.dll"); CHECK(module);
   auto compile = reinterpret_cast<pD3DCompile>(reinterpret_cast<void *>(GetProcAddress(module, "D3DCompile"))); CHECK(compile);
   const char *source = "struct O{uint value:SV_Target0;uint mask:SV_Coverage;};"
      "O main(uint coverage:SV_Coverage){O o;o.value=coverage;o.mask=2;return o;}";
   ID3DBlob *code = nullptr, *errors = nullptr;
   HRESULT hr = compile(source, strlen(source), nullptr, nullptr, nullptr, "main", "ps_5_0",
                        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
   if (errors) { std::fwrite(errors->GetBufferPointer(), 1, errors->GetBufferSize(), stderr); errors->Release(); }
   CHECK(SUCCEEDED(hr) && code);
   Signature sig(static_cast<const UINT *>(code->GetBufferPointer()), code->GetBufferSize() / 4);
   D3D11_1DDI_DEVICEFUNCS t; device_fill_table11(&t);
   alignas(Shader) BYTE a[sizeof(Shader)], b[sizeof(Shader)];
   t.pfnCreatePixelShader({&dev}, sig.code, {a}, {}, &sig.io);
   t.pfnCreatePixelShader({&dev}, sig.code, {b}, {}, &sig.io);
   CHECK(!setErrorCalls && calls == 1);
   auto *first = reinterpret_cast<Shader *>(a), *second = reinterpret_cast<Shader *>(b);
   const uint64_t ordinaryKey = (UINT64_C(3) << 32) | 1;
   VkShaderEXT ordinary = shader_variant(first, ordinaryKey); CHECK(ordinary && calls == 2);
   CHECK(shader_variant(second, ordinaryKey) == ordinary && calls == 2);
   single = true;
   VkShaderEXT forced = shader_variant(first, ordinaryKey | PS_FORCED_SINGLE_COVERAGE_BIT);
   CHECK(forced && forced != ordinary && calls == 3);
   CHECK(shader_variant(second, ordinaryKey | PS_FORCED_SINGLE_COVERAGE_BIT) == forced && calls == 3);
   CHECK(shader_variant(first, ordinaryKey) == ordinary && calls == 3);
   t.pfnDestroyShader({&dev}, {a}); t.pfnDestroyShader({&dev}, {b}); retire(&dev, true);
   code->Release(); FreeLibrary(module);
   CHECK(!setErrorCalls);
   std::puts("PASS: Forced1 input coverage nonzero normalization/helper zero, unchanged output mask2, distinct full-key programs and duplicate reuse (CPU translation)");
}

static void presentation_rotation_contract()
{
#ifdef TGD3D_RED_PRIMARY_CONTROL
   Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
   static unsigned clears, redViews;
   clears = redViews = 0;
   dev.vk.CreateShadersEXT = [](VkDevice, UINT, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *) {
      CHECK(false); return VK_ERROR_UNKNOWN;
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT, UINT, UINT, UINT) { CHECK(false); };
   dev.vk.UpdateDescriptorSets = [](VkDevice, UINT, const VkWriteDescriptorSet *,
                                    UINT, const VkCopyDescriptorSet *) { CHECK(false); };
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                               const VkAllocationCallbacks *, VkImageView *view) {
      CHECK(info->image == handle<VkImage>(0x200) && info->format == VK_FORMAT_B8G8R8A8_UNORM);
      CHECK(!info->subresourceRange.baseMipLevel && !info->subresourceRange.baseArrayLayer &&
            info->subresourceRange.levelCount == 1 && info->subresourceRange.layerCount == 1);
      ++redViews; *view = handle<VkImageView>(0x400); return VK_SUCCESS;
   };
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) {
      CHECK(info->colorAttachmentCount == 1 && info->layerCount == 1);
      CHECK(!info->renderArea.offset.x && !info->renderArea.offset.y &&
            info->renderArea.extent.width == 720 && info->renderArea.extent.height == 1280);
      const auto &a = info->pColorAttachments[0];
      CHECK(a.imageLayout == VK_IMAGE_LAYOUT_GENERAL && a.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR &&
            a.storeOp == VK_ATTACHMENT_STORE_OP_STORE);
      CHECK(a.clearValue.color.float32[0] == 1 && a.clearValue.color.float32[1] == 0 &&
            a.clearValue.color.float32[2] == 0 && a.clearValue.color.float32[3] == 1);
      ++clears;
   };
   Resource src, dst;
   src.dev = dst.dev = &dev; src.kind = dst.kind = ResKind::Image;
   src.bind = dst.bind = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT;
   src.format = dst.format = DXGI_FORMAT_B8G8R8A8_UNORM;
   src.width = dst.height = 1280; src.height = dst.width = 720;
   src.storage.image = handle<VkImage>(0x100); dst.storage.image = handle<VkImage>(0x200);
   src.aspects = dst.aspects = src.storage.aspects = dst.storage.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   DXGI1_1_DDI_BASE_FUNCTIONS table = {}; dxgi_fill_table(&table, true);
   DXGI_DDI_ARG_BLT args = {};
   args.hDevice = (DXGI_DDI_HDEVICE)&dev; args.hSrcResource = (DXGI_DDI_HRESOURCE)&src;
   args.hDstResource = (DXGI_DDI_HRESOURCE)&dst; args.DstRight = 720; args.DstBottom = 1280;
   for (UINT angle : {1u, 2u, 3u}) {
      args.Rotate = (DXGI_DDI_MODE_ROTATION)(DXGI_DDI_MODE_ROTATION_IDENTITY + angle);
      CHECK(table.pfnBlt(&args) == S_OK && clears == angle);
   }
   CHECK(redViews == 1 && !src.storage.lastUse && dst.storage.lastUse == dev.recordingSeq());
   CHECK(!cpuWaits && !cpuSignals && !submissions && !descriptorSets);
   DXGI_DDI_ARG_SETDISPLAYMODE mode = {};
   mode.hDevice = args.hDevice; mode.hResource = args.hDstResource;
   /* No runtime owner in this fixture: only the final callback rejects it.
    * The clear must still be submitted and actually waited before that call. */
   CHECK(table.pfnSetDisplayMode(&mode) == DXGI_ERROR_UNSUPPORTED);
   CHECK(clears == 4 && submissions == 1 && cpuWaits == 1 && completedValue == 1 && !cpuSignals);
   dst.width = 1280;
   CHECK(red_primary_clear(&dev, &dst, 0) == DXGI_ERROR_UNSUPPORTED && clears == 4);
   dst.width = 720;
   CHECK(red_primary_clear(&dev, &dst, 1) == DXGI_ERROR_UNSUPPORTED && clears == 4);
   dev.lost = D3DDDIERR_DEVICEREMOVED;
   CHECK(red_primary_clear(&dev, &dst, 0) == dev.lost && clears == 4);
   storage_destroy(&dev, dst.storage, true); cmd_destroy(&dev);
   std::puts("PASS: diagnostic portrait red clear, no rotation shader/source sampling/draw, real wait before modeset (CPU control; not display acceptance)");
#else
   Adapter adapter; reset(); Device dev; init_device(dev, &adapter);
   for (UINT i = 0; i < SET_COUNT; ++i) dev.setLayouts[i] = handle<VkDescriptorSetLayout>(0x10+i);
   dev.pipelineLayout = handle<VkPipelineLayout>(0x20);
   dev.defaultSampler = handle<VkSampler>(0x30);
   static struct {
      UINT shaderCalls, viewCalls, draws, angle, width, height, layoutCalls, copies;
      float uv[4]; bool scaled;
   } observed;
   observed = {};
   dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *info,
                                    const VkAllocationCallbacks *, VkPipelineLayout *out) VKAPI_CALL {
      CHECK(info->setLayoutCount == SET_COUNT && info->pushConstantRangeCount == 1 &&
            info->pPushConstantRanges[0].stageFlags == VK_SHADER_STAGE_VERTEX_BIT &&
            !info->pPushConstantRanges[0].offset && info->pPushConstantRanges[0].size == 16);
      ++observed.layoutCalls; *out = handle<VkPipelineLayout>(0x21); return VK_SUCCESS;
   };
   dev.vk.CmdPushConstants = [](VkCommandBuffer, VkPipelineLayout layout,
                                 VkShaderStageFlags stages, UINT offset, UINT size, const void *data) VKAPI_CALL {
      CHECK(layout == handle<VkPipelineLayout>(0x21) && stages == VK_SHADER_STAGE_VERTEX_BIT &&
            !offset && size == sizeof(observed.uv));
      std::memcpy(observed.uv, data, size);
   };
   dev.vk.CreateShadersEXT = [](VkDevice, UINT count, const VkShaderCreateInfoEXT *info,
                              const VkAllocationCallbacks *, VkShaderEXT *shader) VKAPI_CALL {
      CHECK(count == 1 && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT &&
            info->setLayoutCount == SET_COUNT && info->codeSize > 20);
      CHECK(info->pushConstantRangeCount == 1 && info->pPushConstantRanges[0].size == 16 &&
            info->pPushConstantRanges[0].stageFlags == VK_SHADER_STAGE_VERTEX_BIT);
      ++observed.shaderCalls;
      if (info->stage == VK_SHADER_STAGE_VERTEX_BIT) {
         const auto *c = info->pSpecializationInfo;
         CHECK(c && c->mapEntryCount == 1 && c->dataSize == sizeof(UINT));
         CHECK(c->pMapEntries[0].constantID == 0 && !c->pMapEntries[0].offset);
         const UINT angle = *static_cast<const UINT *>(c->pData);
         CHECK(angle >= 1 && angle <= 3);
         *shader = handle<VkShaderEXT>(0x1000+angle);
      } else {
         CHECK(info->stage == VK_SHADER_STAGE_FRAGMENT_BIT);
         *shader = handle<VkShaderEXT>(0x2000);
      }
      return VK_SUCCESS;
   };
   dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *info,
                             const VkAllocationCallbacks *, VkSampler *sampler) VKAPI_CALL {
      CHECK(info->minFilter == VK_FILTER_NEAREST && info->magFilter == VK_FILTER_NEAREST);
      *sampler = handle<VkSampler>(0x31); return VK_SUCCESS;
   };
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info,
                               const VkAllocationCallbacks *, VkImageView *view) VKAPI_CALL {
      ++observed.viewCalls;
      CHECK(info->viewType == VK_IMAGE_VIEW_TYPE_2D && info->subresourceRange.layerCount == 1);
      if (info->image == handle<VkImage>(0x100)) {
         CHECK(info->format == VK_FORMAT_B8G8R8A8_UNORM && info->components.a == VK_COMPONENT_SWIZZLE_ONE);
         CHECK(info->subresourceRange.baseMipLevel == 1 && info->subresourceRange.baseArrayLayer == 1);
      } else {
         CHECK(info->image == handle<VkImage>(0x200) && info->format == VK_FORMAT_R8G8B8A8_UNORM);
         CHECK(!info->subresourceRange.baseMipLevel && !info->subresourceRange.baseArrayLayer);
      }
      *view = handle<VkImageView>(0x400+observed.viewCalls); return VK_SUCCESS;
   };
   dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *,
                                    const VkAllocationCallbacks *, VkDescriptorPool *pool) VKAPI_CALL {
      *pool = handle<VkDescriptorPool>(0x500); return VK_SUCCESS;
   };
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *set) VKAPI_CALL {
      *set = handle<VkDescriptorSet>(0x600); return VK_SUCCESS;
   };
   dev.vk.UpdateDescriptorSets = [](VkDevice, UINT count, const VkWriteDescriptorSet *write,
                                   UINT, const VkCopyDescriptorSet *) VKAPI_CALL {
      CHECK(count == 2 && write[0].dstBinding == 288 && write[1].dstBinding == 304);
      CHECK(write[0].pImageInfo->sampler == handle<VkSampler>(observed.scaled ? 0x30 : 0x31));
      CHECK(write[1].pImageInfo->imageLayout == VK_IMAGE_LAYOUT_GENERAL);
   };
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
      CHECK(info->colorAttachmentCount == 1 && info->layerCount == 1);
      CHECK(info->renderArea.offset.x == 7 && info->renderArea.offset.y == 11);
      CHECK(info->renderArea.extent.width == observed.width && info->renderArea.extent.height == observed.height);
      CHECK(info->pColorAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD &&
            info->pColorAttachments[0].storeOp == VK_ATTACHMENT_STORE_OP_STORE);
   };
   dev.vk.CmdBindShadersEXT = [](VkCommandBuffer, UINT count, const VkShaderStageFlagBits *stages,
                                 const VkShaderEXT *shaders) VKAPI_CALL {
      CHECK(count == 3 && stages[0] == VK_SHADER_STAGE_VERTEX_BIT &&
            stages[1] == VK_SHADER_STAGE_FRAGMENT_BIT && stages[2] == VK_SHADER_STAGE_GEOMETRY_BIT);
      CHECK(shaders[0] == handle<VkShaderEXT>(0x1000+observed.angle) &&
            shaders[1] == handle<VkShaderEXT>(0x2000) && !shaders[2]);
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, UINT vertices, UINT instances, UINT first, UINT base) VKAPI_CALL {
      CHECK(vertices == 3 && instances == 1 && !first && !base); ++observed.draws;
   };
   Resource src, dst;
   src.dev = dst.dev = &dev; src.kind = dst.kind = ResKind::Image;
   src.bind = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_PRESENT;
   dst.bind = D3D10_DDI_BIND_RENDER_TARGET;
   src.format = DXGI_FORMAT_B8G8R8X8_UNORM; dst.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
   src.vkFormat = VK_FORMAT_B8G8R8A8_UNORM;
   dst.vkFormat = VK_FORMAT_R8G8B8A8_SRGB;
   adapter.vk.vk.GetPhysicalDeviceFormatProperties =
      [](VkPhysicalDevice, VkFormat, VkFormatProperties *p) VKAPI_CALL {
         *p = {};
         p->optimalTilingFeatures = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
      };
   src.width = 34; src.height = 18; src.mips = src.arraySize = 2;
   dst.width = dst.height = 64;
   src.storage.image = handle<VkImage>(0x100); dst.storage.image = handle<VkImage>(0x200);
   src.storage.memory = handle<VkDeviceMemory>(0x700); dst.storage.memory = handle<VkDeviceMemory>(0x800);
   src.aspects = dst.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   DXGI1_1_DDI_BASE_FUNCTIONS table = {}; dxgi_fill_table(&table, true);
   DXGI_DDI_ARG_BLT args = {};
   args.hDevice = (DXGI_DDI_HDEVICE)&dev; args.hSrcResource = (DXGI_DDI_HRESOURCE)&src;
   args.hDstResource = (DXGI_DDI_HRESOURCE)&dst; args.SrcSubresource = 3;
   args.DstLeft = 7; args.DstTop = 11;
   for (UINT angle : {1u, 2u, 3u, 1u}) {
      observed.angle = angle; observed.scaled = false;
      observed.width = angle & 1 ? 9 : 17; observed.height = angle & 1 ? 17 : 9;
      args.DstRight = 7+observed.width; args.DstBottom = 11+observed.height;
      args.Rotate = (DXGI_DDI_MODE_ROTATION)(DXGI_DDI_MODE_ROTATION_IDENTITY+angle);
      CHECK(table.pfnBlt(&args) == S_OK && dev.dirty == DIRTY_ALL && !dev.rendering);
      CHECK(src.storage.lastUse == dev.recordingSeq() && dst.storage.lastUse == dev.recordingSeq());
      CHECK(observed.uv[0] == 0 && observed.uv[1] == 0 && observed.uv[2] == 1 && observed.uv[3] == 1);
   }
   CHECK(observed.shaderCalls == 4 && observed.viewCalls == 2 && observed.draws == 4);
   observed.angle = 1; observed.scaled = true; observed.width = 13; observed.height = 7;
   args.DstRight = 20; args.DstBottom = 18;
   CHECK(table.pfnBlt(&args) == S_OK && observed.draws == 5);
   args.Rotate = (DXGI_DDI_MODE_ROTATION)99;
   CHECK(table.pfnBlt(&args) == E_INVALIDARG && observed.draws == 5);
   DXGI1_3_DDI_BASE_FUNCTIONS modern = {}; dxgi_fill_presentation13(&modern);
   DXGI_DDI_ARG_BLT1 sub = {};
   sub.hDevice = args.hDevice; sub.hSrcResource = args.hSrcResource; sub.hDstResource = args.hDstResource;
   sub.SrcSubresource = 3; sub.SrcLeft = 3; sub.SrcTop = 1; sub.SrcRight = 15; sub.SrcBottom = 7;
   sub.DstLeft = 7; sub.DstTop = 11;
   for (UINT angle : {1u, 2u, 3u}) {
      observed.angle = angle; observed.scaled = false;
      observed.width = angle & 1 ? 6 : 12; observed.height = angle & 1 ? 12 : 6;
      sub.DstRight = sub.DstLeft + observed.width; sub.DstBottom = sub.DstTop + observed.height;
      sub.Rotate = (DXGI_DDI_MODE_ROTATION)(DXGI_DDI_MODE_ROTATION_IDENTITY + angle);
      CHECK(modern.pfnBlt1(&sub) == S_OK);
      CHECK(observed.uv[0] == 3.0f / 17 && observed.uv[1] == 1.0f / 9 &&
            observed.uv[2] == 12.0f / 17 && observed.uv[3] == 6.0f / 9);
   }
   CHECK(observed.draws == 8 && observed.shaderCalls == 4 && observed.layoutCalls == 1);
   dev.vk.CmdBlitImage = [](VkCommandBuffer, VkImage src, VkImageLayout sl, VkImage dst,
                            VkImageLayout dl, UINT count, const VkImageBlit *blit, VkFilter filter) VKAPI_CALL {
      CHECK(src == handle<VkImage>(0x100) && dst == handle<VkImage>(0x200) &&
            sl == VK_IMAGE_LAYOUT_GENERAL && dl == VK_IMAGE_LAYOUT_GENERAL && count == 1);
      CHECK(blit->srcSubresource.mipLevel == 1 && blit->srcSubresource.baseArrayLayer == 1);
      CHECK(blit->srcOffsets[0].x == 3 && blit->srcOffsets[0].y == 1 &&
            blit->srcOffsets[1].x == 15 && blit->srcOffsets[1].y == 7);
      CHECK(blit->dstOffsets[0].x == 7 && blit->dstOffsets[0].y == 11 &&
            blit->dstOffsets[1].x == 19 && blit->dstOffsets[1].y == 17 && filter == VK_FILTER_NEAREST);
      ++observed.copies;
   };
   sub.Rotate = DXGI_DDI_MODE_ROTATION_IDENTITY; sub.DstRight = 19; sub.DstBottom = 17;
   CHECK(modern.pfnBlt1(&sub) == S_OK && observed.copies == 1);
   const unsigned beforeInvalid = barriers;
   sub.SrcRight = 18; CHECK(modern.pfnBlt1(&sub) == E_INVALIDARG);
   sub.SrcRight = UINT_MAX; CHECK(modern.pfnBlt1(&sub) == E_INVALIDARG);
   sub.SrcRight = sub.SrcLeft; CHECK(modern.pfnBlt1(&sub) == E_INVALIDARG);
   CHECK(barriers == beforeInvalid && observed.draws == 8 && observed.copies == 1);
   CHECK(!cpuWaits && !cpuSignals && !submissions); // copy only records GPU work
   storage_destroy(&dev, src.storage, false); storage_destroy(&dev, dst.storage, false);
   CHECK(!viewsDestroyed);
   retire(&dev); CHECK(!viewsDestroyed); // unfinished draw keeps its views/backing
   completedValue = dev.recordingSeq(); retire(&dev);
   CHECK(viewsDestroyed == 2);
   blit_destroy(&dev); cmd_destroy(&dev);

   reset(); reset_device(dev, &adapter);
   dev.vk.CreateShadersEXT = [](VkDevice, UINT, const VkShaderCreateInfoEXT *,
                               const VkAllocationCallbacks *, VkShaderEXT *) VKAPI_CALL { return VK_ERROR_OUT_OF_DEVICE_MEMORY; };
   src.dev = dst.dev = &dev; src.storage.image = handle<VkImage>(1); dst.storage.image = handle<VkImage>(2);
   args.Rotate = DXGI_DDI_MODE_ROTATION_ROTATE90;
   CHECK(table.pfnBlt(&args) == E_OUTOFMEMORY && setErrorCalls == 1 && !dev.cmdHasWork);
   std::puts("PASS: GPU rotated-Blt command/state, nonzero rectangle, subresources, sRGB/XRGB views, caching, OOM and in-flight retirement (CPU control; no pixels rendered)");
#endif
}

void runtime_contracts();
void runtime_queue_contracts();
void resource_creation_contracts();
void shader_cache_contracts(bool child);
void shader_program_contracts();

/* Reproduce compiler issues with real application shaders without executing
 * them or installing a driver. This D3D10 control accepts standalone SM4.0
 * VS/PS containers with the corresponding D3D10 signature chunks. */
static void export_dxbc(const char *inputPath, const char *outputPath)
{
   FILE *file = std::fopen(inputPath, "rb"); CHECK(file);
   CHECK(!std::fseek(file, 0, SEEK_END));
   const long size = std::ftell(file); CHECK(size >= 32);
   std::rewind(file);
   std::vector<BYTE> bytes((size_t)size);
   CHECK(std::fread(bytes.data(), 1, bytes.size(), file) == bytes.size());
   CHECK(!std::fclose(file));
   const BYTE *data = bytes.data();
   CHECK(!std::memcmp(data, "DXBC", 4) && read32(data + 20) == 1);
   CHECK(read32(data + 24) == bytes.size());
   const UINT chunks = read32(data + 28);
   CHECK(chunks && chunks <= (bytes.size() - 32) / 4);
   unsigned programs = 0, inputs = 0, outputs = 0;
   UINT stage = ~0u;
   for (UINT i = 0; i < chunks; ++i) {
      const UINT offset = read32(data + 32 + 4 * i);
      CHECK(offset >= 32 + 4 * chunks && offset <= bytes.size() - 8);
      const BYTE *chunk = data + offset;
      const UINT length = read32(chunk + 4);
      CHECK(length <= bytes.size() - offset - 8);
      if (!std::memcmp(chunk, "SHDR", 4) || !std::memcmp(chunk, "SHEX", 4)) {
         CHECK(length >= 8 && !(length & 3) && read32(chunk + 12) == length / 4);
         const UINT version = read32(chunk + 8);
         CHECK((version & 0xffff) == 0x40 && (version >> 16) <= 1);
         stage = version >> 16;
         ++programs;
      } else if (!std::memcmp(chunk, "ISGN", 4) || !std::memcmp(chunk, "OSGN", 4)) {
         CHECK(length >= 8 && read32(chunk + 8) <= (length - 8) / 24);
         (chunk[0] == 'I' ? inputs : outputs)++;
      }
   }
   CHECK(programs == 1 && inputs == 1 && outputs == 1);
   shader_contract(data, stage == 1, outputPath, false, true);
}

void ddi11_contracts();
void device_contracts();
void legacy9_blend_contracts();
void legacy9_blend_ddi_contracts();
void legacy9_shader_contracts();
void legacy9_shader_ddi_contracts();
void native_contracts();
void overlap_contracts();
void offer_contracts();
void memory_contracts();
void submit_contracts();
void video_contracts();
void frame_pacing_contracts();
void call_queue_contracts();

int main(int argc, char **argv)
{
   if (argc == 2 && !strcmp(argv[1], "--legacy9-integration-only")) {
      legacy9_shader_ddi_contracts();
      runtime_contracts();
      return 0;
   }
   if (argc == 2 && !strcmp(argv[1], "--legacy9-shader-only")) {
      legacy9_shader_contracts();
      legacy9_shader_ddi_contracts();
      return 0;
   }
   device_contracts();
   video_contracts();
   clear_view_dimensions_contract();
   legacy_depth_rect_clear_contract();
   if (argc == 4 && !strcmp(argv[1], "--export-dxbc")) {
      export_dxbc(argv[2], argv[3]);
      return 0;
   }
   if (argc == 2 && !strcmp(argv[1], "--shader-cache-child")) {
      shader_cache_contracts(true);
      return 0;
   }
   legacy9_blend_contracts();
   legacy9_blend_ddi_contracts();
   legacy9_shader_contracts();
   legacy9_shader_ddi_contracts();
   frame_pacing_contracts();
   call_queue_contracts();
   submission_record_contract();
   recycle_failure_contract();
   residency_use_contract();
   ambiguous_submit_idle_contract();
   final_quiesce_contract();
   recording_and_frame_boundaries();
   submission_contract(); nonblocking_map(); incomplete_fence_keeps_resources();
   amortized_processing_contract();
   retirement_oom_contract();
   completion_failure_propagates(); removed_fence_never_completes(); displayable_write_batches();
   shared_ownership_contract();
   ddi11_contracts();
   overlap_contracts();
   clear_view_contract();
   device_error_contract();
   device_creation_contract();
   memory_failure_contract();
   rotated_views(); lost_rotation_contract(); view_lifetime_contract(); bound_views_contract(); graphics_storage_layout(); state_rebind_contract(); descriptor_contract(); descriptor_scratch_contract(); direct_binding_contract(); gm20b_draw_contract(); gm20b_request::contract(); native_contracts(); repeated_draw_contract(); input_buffers_contract(); draw_error_contract(); empty_box_contract();
   packed_raster_contract(); immutable_raster_contract(); immutable_depth_contract(); immutable_blend_contract(); packed_additional_contract(); indirect_draw_contract(); readonly_depth_contract(); readonly_depth_contract(true); sampled_depth_contract(); sampled_depth_contract(true);
   color_tir_contract();
   independent_blend_contract();
   msaa_draw_resolve_contract();
   msaa_resolve_write_batches();
   msaa_srv_binding_contract();
   msaa_shader_contract();
   forced1_coverage_shader_contract();
   query_contract();
   query_failure_contract(); query_recording_contract(); query_recording_contract(true);
   stream_output_contract();
   so_producer_contract();
   compute_shader_contract();
   tess_shader_contract();
   shader_contract(g_VS, true, "tgd3d-vs.spv"); shader_contract(g_PS, false, "tgd3d-ps.spv");
   created_variant_contract(); created_variant_contract(true);
   sampled_shader_contract(
      "Texture2D<float4> tex:register(t0); SamplerState samp:register(s0);"
      "cbuffer C:register(b13){float4 color;}"
      "float4 main(float4 p:SV_Position,float2 uv:TEXCOORD0):SV_Target {"
      "return tex.Sample(samp,uv)*color;}", "tgd3d-sample.spv");
   /* Exercise uniform-controlled loop bounds and dynamic constant-buffer
    * indexing in a sampled pixel shader. A simple triangle omits both. */
   sampled_shader_contract(
      "Texture2D<float4> tex:register(t0); SamplerState samp:register(s0);"
      "cbuffer C:register(b13){uint taps; float threshold; float2 step; float4 weights[16];}"
      "float4 main(float4 p:SV_Position,float2 uv:TEXCOORD0):SV_Target {"
      "float4 sum=0; [loop] for(uint i=0;i<min(taps,16u);++i)"
      "sum+=tex.SampleLevel(samp,uv+step*i,0)*weights[i];"
      "clip(sum.a-threshold); return sum;}", "tgd3d-loop.spv");
   presentation_rotation_contract();
   runtime_contracts();
   runtime_queue_contracts();
   resource_creation_contracts();
   offer_contracts();
   memory_contracts();
   submit_contracts();
   shader_cache_contracts(false);
   shader_program_contracts();
   std::puts("CPU controls passed; no GPU execution, WDDM runtime or physical display tested.");
}
