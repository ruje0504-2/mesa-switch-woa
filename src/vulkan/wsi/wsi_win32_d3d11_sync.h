/* SPDX-License-Identifier: MIT */
#ifndef WSI_WIN32_D3D11_SYNC_H
#define WSI_WIN32_D3D11_SYNC_H

#include <vulkan/vulkan_core.h>
#include <stdbool.h>
#include <stdint.h>

#define WSI_D3D11_MAX_IMAGES 8u

/* Protected by the surface visual lock. oldSwapchain can still present
 * acquired images until a newer chain takes over. Destroying a chain
 * must not let an older generation reattach to the window. */
struct wsi_d3d11_visual_order {
   uint64_t created;
   uint64_t visible;
};

static inline uint64_t
wsi_d3d11_new_generation(struct wsi_d3d11_visual_order *order)
{
   return order->created == UINT64_MAX ? 0 : ++order->created;
}

static inline bool
wsi_d3d11_can_show(const struct wsi_d3d11_visual_order *order, uint64_t serial)
{
   return serial && serial <= order->created && serial >= order->visible;
}

/* Mesa absolute deadlines use signed nanoseconds, including -1 for
 * infinity. Keep Vulkan timeouts unsigned and measure elapsed time. Cap
 * each finite wait so the Win32 DWORD millisecond timeout cannot wrap. */
static inline uint64_t
wsi_d3d11_wait_ns(uint64_t timeout, uint64_t elapsed, bool *last)
{
   const uint64_t window = UINT64_C(3600000000000);
   *last = true;
   if (timeout == UINT64_MAX)
      return UINT64_MAX;
   if (elapsed >= timeout)
      return 0;
   if (timeout - elapsed <= window)
      return timeout - elapsed;
   *last = false;
   return window;
}

static inline bool
wsi_d3d11_supported(const VkSwapchainCreateInfoKHR *ci)
{
   return ci->minImageCount >= 2 && ci->minImageCount <= WSI_D3D11_MAX_IMAGES &&
          ci->imageArrayLayers == 1 && ci->imageExtent.width && ci->imageExtent.height &&
          ci->imageExtent.width <= 16384 && ci->imageExtent.height <= 16384 &&
          !(ci->flags & ~(VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR |
                          VK_SWAPCHAIN_CREATE_DEFERRED_MEMORY_ALLOCATION_BIT_EXT)) &&
          ci->compositeAlpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR &&
          ci->preTransform == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR &&
          ci->imageColorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
          ci->presentMode == VK_PRESENT_MODE_FIFO_KHR &&
          (ci->imageFormat == VK_FORMAT_B8G8R8A8_UNORM ||
           ci->imageFormat == VK_FORMAT_B8G8R8A8_SRGB ||
           ci->imageFormat == VK_FORMAT_R8G8B8A8_UNORM);
}

/* A slot has its own fence. A signal by a faster image must never allow
 * this image's storage to be overwritten early. UINT64_MAX means removal. */
static inline bool
wsi_d3d11_next_values(uint64_t released, uint64_t *ready, uint64_t *next)
{
   if ((released & 1) || released >= UINT64_MAX - 2)
      return false;
   *ready = released + 1;
   *next = released + 2;
   return true;
}

static inline bool
wsi_d3d11_submit_sync(VkSemaphore fence, uint64_t released,
                      VkSemaphoreSubmitInfo *waits, uint32_t *wait_count,
                      VkSemaphoreSubmitInfo *signals, uint32_t *signal_count)
{
   uint64_t ready, next;
   if (fence == VK_NULL_HANDLE || !wsi_d3d11_next_values(released, &ready, &next))
      return false;
   VkSemaphoreSubmitInfo sync = { VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
   sync.semaphore = fence;
   sync.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
   if (released) {
      sync.value = released;
      waits[(*wait_count)++] = sync;
   }
   sync.value = ready;
   signals[(*signal_count)++] = sync;
   return true;
}

#endif
