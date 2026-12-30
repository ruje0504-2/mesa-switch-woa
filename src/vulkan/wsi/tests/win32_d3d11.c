/* SPDX-License-Identifier: MIT */
#include "../wsi_win32_d3d11_sync.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static void
check_eligibility(void)
{
   VkSwapchainCreateInfoKHR ci = {
      .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
      .minImageCount = 3,
      .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
      .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      .imageExtent = {1280, 720},
      .imageArrayLayers = 1,
      .preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
      .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      .presentMode = VK_PRESENT_MODE_FIFO_KHR,
   };
   CHECK(wsi_d3d11_supported(&ci));
   ci.flags = VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR |
              VK_SWAPCHAIN_CREATE_DEFERRED_MEMORY_ALLOCATION_BIT_EXT;
   ci.imageFormat = VK_FORMAT_B8G8R8A8_SRGB;
   CHECK(wsi_d3d11_supported(&ci));
   ci.imageFormat = VK_FORMAT_R8G8B8A8_UNORM;
   for (unsigned i = 0; i <= WSI_D3D11_MAX_IMAGES + 1; ++i) {
      ci.minImageCount = i;
      CHECK(wsi_d3d11_supported(&ci) == (i >= 2 && i <= WSI_D3D11_MAX_IMAGES));
   }
   ci.minImageCount = 2;
#define REJECT(field, value) do { \
   VkSwapchainCreateInfoKHR bad = ci; \
   bad.field = value; \
   CHECK(!wsi_d3d11_supported(&bad)); \
} while (0)
   REJECT(imageExtent.width, 0);
   REJECT(imageExtent.height, 16385);
   REJECT(imageArrayLayers, 2);
   REJECT(imageColorSpace, VK_COLOR_SPACE_HDR10_ST2084_EXT);
   REJECT(imageFormat, VK_FORMAT_A2B10G10R10_UNORM_PACK32);
   REJECT(preTransform, VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR);
   REJECT(compositeAlpha, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR);
   REJECT(presentMode, VK_PRESENT_MODE_IMMEDIATE_KHR);
   REJECT(presentMode, VK_PRESENT_MODE_MAILBOX_KHR);
   REJECT(flags, VK_SWAPCHAIN_CREATE_PROTECTED_BIT_KHR);
#undef REJECT
}

static void
check_timeline(void)
{
   uint64_t releases[WSI_D3D11_MAX_IMAGES] = {0};
   const VkSemaphore app = (VkSemaphore)(uintptr_t)123;
   for (uint32_t frame = 0; frame < 4096; ++frame) {
      VkSemaphoreSubmitInfo waits[4] = {{0}}, signals[4] = {{0}};
      waits[0].semaphore = signals[0].semaphore = app;
      uint32_t nw = 1, ns = 1;
      for (uint32_t i = 0; i < 3; ++i) {
         uint32_t slot = (frame * 5u + i) % WSI_D3D11_MAX_IMAGES;
         VkSemaphore fence = (VkSemaphore)(uintptr_t)(slot + 1);
         uint64_t previous = releases[slot], ready, next;
         CHECK(wsi_d3d11_next_values(previous, &ready, &next));
         const uint32_t old_count = nw;
         CHECK(wsi_d3d11_submit_sync(fence, previous, waits, &nw, signals, &ns));
         CHECK(ns == i + 2 && nw == old_count + !!previous);
         CHECK(signals[ns - 1].stageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
         CHECK(signals[ns - 1].semaphore == fence && signals[ns - 1].value == ready);
         if (previous) {
            CHECK(waits[nw - 1].semaphore == fence && waits[nw - 1].value == previous);
            CHECK(waits[nw - 1].stageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
         }
         CHECK(ready == previous + 1 && next == previous + 2);
         releases[slot] = next;
      }
      CHECK(waits[0].semaphore == app && signals[0].semaphore == app);
   }
   uint64_t ready, next;
   CHECK(wsi_d3d11_next_values(UINT64_MAX - 3, &ready, &next));
   CHECK(next == UINT64_MAX - 1);
   CHECK(!wsi_d3d11_next_values(next, &ready, &next));
   CHECK(!wsi_d3d11_next_values(UINT64_MAX, &ready, &next));
   CHECK(!wsi_d3d11_next_values(1, &ready, &next));
   uint32_t nw = 0, ns = 0;
   CHECK(!wsi_d3d11_submit_sync(VK_NULL_HANDLE, 0, NULL, &nw, NULL, &ns));
   CHECK(!wsi_d3d11_submit_sync(app, UINT64_MAX - 1, NULL, &nw, NULL, &ns));
   CHECK(nw == 0 && ns == 0);
}

static void
check_acquire_timeout(void)
{
   bool last;
   const uint64_t hour = UINT64_C(3600000000000);
   CHECK(wsi_d3d11_wait_ns(0, 0, &last) == 0 && last);
   CHECK(wsi_d3d11_wait_ns(80, 17, &last) == 63 && last);
   CHECK(wsi_d3d11_wait_ns(80, 81, &last) == 0 && last);
   CHECK(wsi_d3d11_wait_ns(UINT64_MAX, 17, &last) == UINT64_MAX && last);
   CHECK(wsi_d3d11_wait_ns(UINT64_MAX - 1, 0, &last) == hour && !last);
   CHECK(wsi_d3d11_wait_ns(UINT64_C(1) << 63, 0, &last) == hour && !last);
   CHECK(wsi_d3d11_wait_ns(UINT64_C(1) << 63, (UINT64_C(1) << 63) - 1, &last) == 1 && last);
   CHECK(wsi_d3d11_wait_ns(hour + 1, 1, &last) == hour && last);
}

static void
check_visual_order(void)
{
   struct wsi_d3d11_visual_order order = {0};
   const uint64_t first = wsi_d3d11_new_generation(&order);
   CHECK(!wsi_d3d11_can_show(&order, 0));
   CHECK(wsi_d3d11_can_show(&order, first));
   order.visible = first;
   (void)wsi_d3d11_new_generation(&order); /* Aborted creation */
   const uint64_t gdi = wsi_d3d11_new_generation(&order);
   CHECK(wsi_d3d11_can_show(&order, first));
   CHECK(wsi_d3d11_can_show(&order, gdi));
   order.visible = gdi;
   CHECK(!wsi_d3d11_can_show(&order, first));
   const uint64_t next = wsi_d3d11_new_generation(&order);
   CHECK(wsi_d3d11_can_show(&order, next));
   order.visible = next;
   CHECK(!wsi_d3d11_can_show(&order, gdi));
   CHECK(!wsi_d3d11_can_show(&order, first));
   CHECK(!wsi_d3d11_can_show(&order, next + 1));
   /* A first GDI chain can precede composition initialization.
    * A returning GDI chain must not be overwritten by that chain. */
   struct wsi_d3d11_visual_order fallback = {0};
   const uint64_t initial = wsi_d3d11_new_generation(&fallback);
   CHECK(wsi_d3d11_can_show(&fallback, initial));
   fallback.visible = wsi_d3d11_new_generation(&fallback);
   CHECK(!wsi_d3d11_can_show(&fallback, initial));
   const uint64_t retry = wsi_d3d11_new_generation(&fallback);
   fallback.visible = retry;
   CHECK(!wsi_d3d11_can_show(&fallback, initial));
   CHECK(wsi_d3d11_can_show(&fallback, retry));
   order.created = UINT64_MAX;
   CHECK(!wsi_d3d11_new_generation(&order));
}

int main(void)
{
   check_visual_order();
   check_acquire_timeout();
   check_eligibility();
   check_timeline();
   puts("PASS: D3D11 eligibility and 12288 per-image timeline transitions");
   return 0;
}
