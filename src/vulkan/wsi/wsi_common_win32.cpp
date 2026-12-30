/*
 * Copyright © 2015 Intel Corporation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include <assert.h>
#include <inttypes.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "util/cnd_monotonic.h"
#include "util/format/u_format.h"
#include "util/timespec.h"
#include "util/u_debug.h"
#include "util/u_thread.h"
#include "vk_format.h"
#include "vk_instance.h"
#include "vk_physical_device.h"
#include "vk_util.h"
#include "wsi_common_entrypoints.h"
#include "wsi_common_private.h"
#include "wsi_win32_d3d11_sync.h"
#include "wsi_win32_direct_dib.h"
#include "wsi_win32_pacing.h"
#include "wsi_win32_present_overlap.h"

#include <dxgi1_4.h>
#include <d3d11_4.h>
#include <directx/d3d12.h>
#include <dxguids/dxguids.h>

#include <dcomp.h>
#include <dwmapi.h>

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wint-to-pointer-cast"      // warning: cast to pointer from integer of different size
#endif

struct wsi_win32;

struct wsi_win32 {
   struct wsi_interface                     base;

   struct wsi_device *wsi;

   const VkAllocationCallbacks *alloc;
   VkPhysicalDevice physical_device;
   struct {
      uint64_t d3d11_luid;
      PFN_vkImportSemaphoreWin32HandleKHR import_fence;
      IDXGIFactory4 *factory;
      IDCompositionDevice *dcomp;
   } dxgi;
};

enum wsi_win32_image_state {
   WSI_IMAGE_IDLE,
   WSI_IMAGE_DRAWING,
   WSI_IMAGE_QUEUED,
};

struct wsi_win32_image {
   struct wsi_image base;
   enum wsi_win32_image_state state;
   struct wsi_win32_swapchain *chain;
   struct {
      ID3D12Resource *swapchain_res;
      ID3D11Texture2D *texture;
      ID3D11Fence *fence;
   } dxgi;
   struct {
      HDC dc;
      HBITMAP bmp;
      int bmp_row_pitch;
      void *ppvBits;
   } sw;
};

struct wsi_win32_surface {
   VkIcdSurfaceWin32 base;

   /* The first time a swapchain is created against this surface, a DComp
    * target/visual will be created for it and that swapchain will be bound.
    * When a new swapchain is created, we delay changing the visual's content
    * until that swapchain has completed its first present once, otherwise the
    * window will flash white. When the currently-bound swapchain is destroyed,
    * the visual's content is unset.
    */
   /* Retain the composition device across swapchain recreation. */
   HMODULE composition_module;
   HMODULE dxgi_module;
   HMODULE d3d_module;
   IDCompositionDevice *composition;
   SRWLOCK visual_lock;
   struct wsi_d3d11_visual_order visual_order;
   bool content_uncertain;
   bool d3d11_failed;
   IDCompositionTarget *target;
   IDCompositionVisual *visual;
   struct wsi_win32_swapchain *current_swapchain;
};

/* Presents the frames which overlap, see wsi_win32_present_overlap.h.
 * The swapchain's acquire_mutex protects everything but running, which only
 * matters to vkQueuePresentKHR() and other callers with the same external
 * synchronization. */
struct wsi_win32_presenter {
   bool running;
   bool stop;
   thrd_t thread;
   cnd_t work;
   /* What it works on, NULL if nothing.  The swapchain's acquire_cond tells
    * when it's done. */
   struct wsi_win32_image *image;
   /* It works on behalf of the thread which called vkQueuePresentKHR(). */
   DPI_AWARENESS_CONTEXT dpi_context;
   int priority;
};

struct wsi_win32_swapchain {
   struct wsi_swapchain         base;
   IDXGISwapChain3            *dxgi;
   struct wsi_win32           *wsi;
   wsi_win32_surface          *surface;
   mtx_t                      acquire_mutex;
   struct u_cnd_monotonic     acquire_cond;
   uint64_t                     flip_sequence;
   VkResult                     status;
   VkExtent2D                 extent;
   HWND wnd;
   uint64_t gdi_present_count;
   uint64_t visual_generation;
   LONG trace_id;
   struct {
      bool active;
      HMODULE dxgi_module;
      HMODULE d3d_module;
      ID3D11Device5 *device;
      ID3D11DeviceContext4 *context;
      DXGI_FORMAT format;
      uint64_t presents;
      uint32_t cursor;
   } d3d11;
   struct wsi_win32_pacer pacer;
   struct wsi_win32_present_overlap overlap;
   struct wsi_win32_presenter presenter;
   /* Submit eligible mapped BGRA rows with StretchDIBits() instead of the
    * CPU row copy into the DIB section (MESA_WSI_WIN32_DIRECT_DIB). */
   bool direct_dib;
   struct wsi_win32_image     images[0];
};

#include "wsi_win32_d3d11.h"

DEBUG_GET_ONCE_BOOL_OPTION(mesa_wsi_win32_direct_dib,
                           "MESA_WSI_WIN32_DIRECT_DIB", true)

/* Without it, vkQueuePresentKHR() always returns after the composition. */
DEBUG_GET_ONCE_BOOL_OPTION(mesa_wsi_win32_present_overlap,
                           "MESA_WSI_WIN32_PRESENT_OVERLAP", true)

VKAPI_ATTR VkBool32 VKAPI_CALL
wsi_GetPhysicalDeviceWin32PresentationSupportKHR(VkPhysicalDevice physicalDevice,
                                                 uint32_t queueFamilyIndex)
{
   VK_FROM_HANDLE(vk_physical_device, pdevice, physicalDevice);
   struct wsi_device *wsi_device = pdevice->wsi_device;
   return (wsi_device->queue_supports_blit & BITFIELD64_BIT(queueFamilyIndex)) != 0;
}

VKAPI_ATTR VkResult VKAPI_CALL
wsi_CreateWin32SurfaceKHR(VkInstance _instance,
                          const VkWin32SurfaceCreateInfoKHR *pCreateInfo,
                          const VkAllocationCallbacks *pAllocator,
                          VkSurfaceKHR *pSurface)
{
   VK_FROM_HANDLE(vk_instance, instance, _instance);
   wsi_win32_surface *surface;

   assert(pCreateInfo->sType == VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR);

   surface = (wsi_win32_surface *)vk_zalloc2(&instance->alloc, pAllocator, sizeof(*surface), 8,
                        VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);

   if (surface == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   InitializeSRWLock(&surface->visual_lock);
   surface->base.base.platform = VK_ICD_WSI_PLATFORM_WIN32;

   surface->base.hinstance = pCreateInfo->hinstance;
   surface->base.hwnd = pCreateInfo->hwnd;

   *pSurface = VkIcdSurfaceBase_to_handle(&surface->base.base);

   return VK_SUCCESS;
}

void
wsi_win32_surface_destroy(VkIcdSurfaceBase *icd_surface, VkInstance _instance,
                          const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(vk_instance, instance, _instance);
   wsi_win32_surface *surface = (wsi_win32_surface *)icd_surface;
   if (surface->visual)
      surface->visual->Release();
   if (surface->target)
      surface->target->Release();
   wsi_d3d11_release(surface->composition);
   if (surface->composition_module)
      FreeLibrary(surface->composition_module);
   if (surface->d3d_module)
      FreeLibrary(surface->d3d_module);
   if (surface->dxgi_module)
      FreeLibrary(surface->dxgi_module);
   vk_free2(&instance->alloc, pAllocator, icd_surface);
}

static VkResult
wsi_win32_surface_get_support(VkIcdSurfaceBase *surface,
                              struct wsi_device *wsi_device,
                              uint32_t queueFamilyIndex,
                              VkBool32* pSupported)
{
   *pSupported = true;

   return VK_SUCCESS;
}

static VkResult
wsi_win32_surface_get_capabilities(VkIcdSurfaceBase *surf,
                                   struct wsi_device *wsi_device,
                                   VkSurfaceCapabilities2KHR* caps)
{
   VkIcdSurfaceWin32 *surface = (VkIcdSurfaceWin32 *)surf;

   RECT win_rect;
   if (!GetClientRect(surface->hwnd, &win_rect))
      return VK_ERROR_SURFACE_LOST_KHR;

   wsi_win32_get_surface_image_count_bounds(
      wsi_device->sw,
      wsi_device->win32.get_d3d12_command_queue != NULL,
      &caps->surfaceCapabilities.minImageCount,
      &caps->surfaceCapabilities.maxImageCount);

   caps->surfaceCapabilities.currentExtent = {
      (uint32_t)win_rect.right - (uint32_t)win_rect.left,
      (uint32_t)win_rect.bottom - (uint32_t)win_rect.top
   };
   caps->surfaceCapabilities.minImageExtent = { 1u, 1u };
   caps->surfaceCapabilities.maxImageExtent = {
      wsi_device->maxImageDimension2D,
      wsi_device->maxImageDimension2D,
   };

   caps->surfaceCapabilities.supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
   caps->surfaceCapabilities.currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
   caps->surfaceCapabilities.maxImageArrayLayers = 1;

   caps->surfaceCapabilities.supportedCompositeAlpha =
      VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR |
      VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR |
      VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR;

   VkImageUsageFlags image_usage = wsi_caps_get_image_usage();

   VK_FROM_HANDLE(vk_physical_device, pdevice, wsi_device->pdevice);
   if (pdevice->supported_extensions.EXT_attachment_feedback_loop_layout)
      image_usage |= VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;

   VkSwapchainFlagsSurfaceCapabilitiesEXT *surface_caps = vk_find_struct(caps, SWAPCHAIN_FLAGS_SURFACE_CAPABILITIES_EXT);
   if (surface_caps && pdevice->supported_extensions.EXT_multisampled_render_to_swapchain)
      surface_caps->swapchainSupportedFlags |= VK_SWAPCHAIN_CREATE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_BIT_EXT;

   VkImageUsageFlags2CreateInfoKHR *usage2 =
      vk_find_struct(caps->pNext, IMAGE_USAGE_FLAGS_2_CREATE_INFO_KHR);
   if (usage2) {
      usage2->usage = image_usage;
   } else {
      caps->surfaceCapabilities.supportedUsageFlags = image_usage;
   }

   return VK_SUCCESS;
}

static VkResult
wsi_win32_surface_get_capabilities2(VkIcdSurfaceBase *surface,
                                    struct wsi_device *wsi_device,
                                    const void *info_next,
                                    VkSurfaceCapabilities2KHR* caps)
{
   assert(caps->sType == VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR);

   const VkSurfacePresentModeKHR *present_mode =
      (const VkSurfacePresentModeKHR *)vk_find_struct_const(info_next, SURFACE_PRESENT_MODE_KHR);

   VkResult result =
      wsi_win32_surface_get_capabilities(surface, wsi_device,
                                         caps);

   vk_foreach_struct(ext, caps->pNext) {
      switch (ext->sType) {
      case VK_STRUCTURE_TYPE_SURFACE_PROTECTED_CAPABILITIES_KHR: {
         VkSurfaceProtectedCapabilitiesKHR *protected_cap = (VkSurfaceProtectedCapabilitiesKHR *)ext;
         protected_cap->supportsProtected = VK_FALSE;
         break;
      }

      case VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_KHR: {
         /* Unsupported. */
         VkSurfacePresentScalingCapabilitiesEXT *scaling =
            (VkSurfacePresentScalingCapabilitiesEXT *)ext;
         scaling->supportedPresentScaling = 0;
         scaling->supportedPresentGravityX = 0;
         scaling->supportedPresentGravityY = 0;
         scaling->minScaledImageExtent = caps->surfaceCapabilities.minImageExtent;
         scaling->maxScaledImageExtent = caps->surfaceCapabilities.maxImageExtent;
         break;
      }

      case VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_KHR: {
         /* Unsupported, just report the input present mode. */
         VkSurfacePresentModeCompatibilityKHR *compat =
            (VkSurfacePresentModeCompatibilityKHR *)ext;
         if (compat->pPresentModes) {
            if (compat->presentModeCount) {
               assert(present_mode);
               compat->pPresentModes[0] = present_mode->presentMode;
               compat->presentModeCount = 1;
            }
         } else {
            if (!present_mode)
               wsi_common_vk_warn_once("Use of VkSurfacePresentModeCompatibilityKHR "
                                       "without a VkSurfacePresentModeKHR set. This is an "
                                       "application bug.\n");
            compat->presentModeCount = 1;
         }
         break;
      }

      case VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT: {
         VkPresentTimingSurfaceCapabilitiesEXT *wait = (VkPresentTimingSurfaceCapabilitiesEXT *)ext;

         wait->presentStageQueries = 0;
         wait->presentTimingSupported = VK_FALSE;
         wait->presentAtAbsoluteTimeSupported = VK_FALSE;
         wait->presentAtRelativeTimeSupported = VK_FALSE;
         break;
      }

      default:
         /* Ignored */
         break;
      }
   }

   return result;
}


static const struct {
   VkFormat     format;
} available_surface_formats[] = {
   { VK_FORMAT_B8G8R8A8_UNORM },
   { VK_FORMAT_R8G8B8A8_UNORM },
   { VK_FORMAT_B8G8R8A8_SRGB },
};


static void
get_sorted_vk_formats(struct wsi_device *wsi_device, VkFormat *sorted_formats)
{
   for (unsigned i = 0; i < ARRAY_SIZE(available_surface_formats); i++)
      sorted_formats[i] = available_surface_formats[i].format;

   if (wsi_device->force_bgra8_unorm_first) {
      for (unsigned i = 0; i < ARRAY_SIZE(available_surface_formats); i++) {
         if (sorted_formats[i] == VK_FORMAT_B8G8R8A8_UNORM) {
            sorted_formats[i] = sorted_formats[0];
            sorted_formats[0] = VK_FORMAT_B8G8R8A8_UNORM;
            break;
         }
      }
   }
}

static VkResult
wsi_win32_surface_get_formats(VkIcdSurfaceBase *icd_surface,
                              struct wsi_device *wsi_device,
                              uint32_t* pSurfaceFormatCount,
                              VkSurfaceFormatKHR* pSurfaceFormats)
{
   VK_OUTARRAY_MAKE_TYPED(VkSurfaceFormatKHR, out, pSurfaceFormats, pSurfaceFormatCount);

   VkFormat sorted_formats[ARRAY_SIZE(available_surface_formats)];
   get_sorted_vk_formats(wsi_device, sorted_formats);

   for (unsigned i = 0; i < ARRAY_SIZE(sorted_formats); i++) {
      vk_outarray_append_typed(VkSurfaceFormatKHR, &out, f) {
         f->format = sorted_formats[i];
         f->colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
      }
   }

   return vk_outarray_status(&out);
}

static VkResult
wsi_win32_surface_get_formats2(VkIcdSurfaceBase *icd_surface,
                               struct wsi_device *wsi_device,
                               const void *info_next,
                               uint32_t* pSurfaceFormatCount,
                               VkSurfaceFormat2KHR* pSurfaceFormats)
{
   VK_OUTARRAY_MAKE_TYPED(VkSurfaceFormat2KHR, out, pSurfaceFormats, pSurfaceFormatCount);

   VkFormat sorted_formats[ARRAY_SIZE(available_surface_formats)];
   get_sorted_vk_formats(wsi_device, sorted_formats);

   for (unsigned i = 0; i < ARRAY_SIZE(sorted_formats); i++) {
      vk_outarray_append_typed(VkSurfaceFormat2KHR, &out, f) {
         assert(f->sType == VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR);
         f->surfaceFormat.format = sorted_formats[i];
         f->surfaceFormat.colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
      }
   }

   return vk_outarray_status(&out);
}

static const VkPresentModeKHR present_modes_gdi[] = {
   VK_PRESENT_MODE_FIFO_KHR,
};
static const VkPresentModeKHR present_modes_dxgi[] = {
   VK_PRESENT_MODE_IMMEDIATE_KHR,
   VK_PRESENT_MODE_MAILBOX_KHR,
   VK_PRESENT_MODE_FIFO_KHR,
};

static VkResult
wsi_win32_surface_get_present_modes(VkIcdSurfaceBase *surface,
                                    struct wsi_device *wsi_device,
                                    uint32_t* pPresentModeCount,
                                    VkPresentModeKHR* pPresentModes)
{
   const VkPresentModeKHR *array;
   size_t array_size;
   if (wsi_device->sw || !wsi_device->win32.get_d3d12_command_queue) {
      array = present_modes_gdi;
      array_size = ARRAY_SIZE(present_modes_gdi);
   } else {
      array = present_modes_dxgi;
      array_size = ARRAY_SIZE(present_modes_dxgi);
   }

   if (pPresentModes == NULL) {
      *pPresentModeCount = array_size;
      return VK_SUCCESS;
   }

   *pPresentModeCount = MIN2(*pPresentModeCount, array_size);
   typed_memcpy(pPresentModes, array, *pPresentModeCount);

   if (*pPresentModeCount < array_size)
      return VK_INCOMPLETE;
   else
      return VK_SUCCESS;
}

static VkResult
wsi_win32_surface_get_present_rectangles(VkIcdSurfaceBase *surface,
                                      struct wsi_device *wsi_device,
                                      uint32_t* pRectCount,
                                      VkRect2D* pRects)
{
   VK_OUTARRAY_MAKE_TYPED(VkRect2D, out, pRects, pRectCount);

   vk_outarray_append_typed(VkRect2D, &out, rect) {
      /* We don't know a size so just return the usual "I don't know." */
      *rect = {
         { 0, 0 },
         { UINT32_MAX, UINT32_MAX },
      };
   }

   return vk_outarray_status(&out);
}

static VkResult
wsi_create_dxgi_image_mem(const struct wsi_swapchain *drv_chain,
                          const struct wsi_image_info *info,
                          struct wsi_image *image)
{
   struct wsi_win32_swapchain *chain = (struct wsi_win32_swapchain *)drv_chain;
   const struct wsi_device *wsi = chain->base.wsi;

   assert(chain->base.blit.type != WSI_SWAPCHAIN_BUFFER_BLIT);

   struct wsi_win32_image *win32_image =
      container_of(image, struct wsi_win32_image, base);
   if (chain->d3d11.active)
      return wsi_d3d11_create_image(chain, info, win32_image);

   uint32_t image_idx =
      ((uintptr_t)win32_image - (uintptr_t)chain->images) /
      sizeof(*win32_image);
   if (FAILED(chain->dxgi->GetBuffer(image_idx,
                                     IID_PPV_ARGS(&win32_image->dxgi.swapchain_res))))
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;

   VkResult result =
      wsi->win32.create_image_memory(chain->base.device,
                                     win32_image->dxgi.swapchain_res,
                                     &chain->base.alloc,
                                     chain->base.blit.type == WSI_SWAPCHAIN_NO_BLIT ?
                                     &image->memory : &image->blit.memory);
   if (result != VK_SUCCESS)
      return result;

   if (chain->base.blit.type == WSI_SWAPCHAIN_NO_BLIT)
      return VK_SUCCESS;

   VkImageCreateInfo create = info->create;

   create.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
   create.initialLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

   result = wsi->CreateImage(chain->base.device, &create,
                             &chain->base.alloc, &image->blit.image);
   if (result != VK_SUCCESS)
      return result;

   result = wsi->BindImageMemory(chain->base.device, image->blit.image,
                                 image->blit.memory, 0);
   if (result != VK_SUCCESS)
      return result;

   VkMemoryRequirements reqs;
   wsi->GetImageMemoryRequirements(chain->base.device, image->image, &reqs);

   const VkMemoryDedicatedAllocateInfo memory_dedicated_info = {
      VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      nullptr,
      image->blit.image,
      VK_NULL_HANDLE,
   };
   const VkMemoryAllocateInfo memory_info = {
      VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      &memory_dedicated_info,
      reqs.size,
      info->select_image_memory_type(wsi, reqs.memoryTypeBits),
   };

   return wsi->AllocateMemory(chain->base.device, &memory_info,
                              &chain->base.alloc, &image->memory);
}

enum wsi_swapchain_blit_type
wsi_dxgi_image_needs_blit(const struct wsi_device *wsi,
                          const struct wsi_dxgi_image_params *params,
                          VkDevice device)
{
   if (wsi->win32.requires_blits && wsi->win32.requires_blits(device))
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   else if (params->storage_image)
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   return WSI_SWAPCHAIN_NO_BLIT;
}

VkResult
wsi_dxgi_configure_image(const struct wsi_swapchain *chain,
                         const VkSwapchainCreateInfoKHR *pCreateInfo,
                         const struct wsi_dxgi_image_params *params,
                         struct wsi_image_info *info)
{
   VkResult result =
      wsi_configure_image(chain, pCreateInfo, 0, info);
   if (result != VK_SUCCESS)
      return result;

   /* wsi_configure_image clears the pre-filled platform tags. The blit
    * recorder needs the DXGI tag even for the D3D11 shared texture. */
   info->image_type = params->base.image_type;
   info->color_space = pCreateInfo->imageColorSpace;
   info->create_mem = wsi_create_dxgi_image_mem;

   if (chain->blit.type != WSI_SWAPCHAIN_NO_BLIT) {
      wsi_configure_image_blit_image(chain, info);
      info->select_image_memory_type = wsi_select_device_memory_type;
      info->select_blit_dst_memory_type = wsi_select_device_memory_type;
   }

   return VK_SUCCESS;
}

static void
wsi_win32_image_finish(struct wsi_win32_swapchain *chain,
                       const VkAllocationCallbacks *allocator,
                       struct wsi_win32_image *image);

static VkResult
wsi_win32_image_init(VkDevice device_h,
                     struct wsi_win32_swapchain *chain,
                     const VkSwapchainCreateInfoKHR *create_info,
                     const VkAllocationCallbacks *allocator,
                     struct wsi_win32_image *image)
{
   VkResult result = wsi_create_image(&chain->base, &chain->base.image_info,
                                      &image->base);
   if (result != VK_SUCCESS) {
      if (chain->d3d11.active)
         wsi_d3d11_finish_image(chain, image);
      return result;
   }

   /* The caller counts only complete images. This image is ours to unwind
    * until initialization succeeds; wsi_create_image unwinds its own errors. */
   const auto fail = [&](VkResult error) {
      wsi_win32_image_finish(chain, allocator, image);
      return error;
   };

   VkIcdSurfaceWin32 *win32_surface = (VkIcdSurfaceWin32 *)create_info->surface;
   chain->wnd = win32_surface->hwnd;
   image->chain = chain;

   if (chain->dxgi)
      return VK_SUCCESS;

   HDC window_dc = GetDC(chain->wnd);
   if (!window_dc)
      return fail(VK_ERROR_SURFACE_LOST_KHR);
   image->sw.dc = CreateCompatibleDC(window_dc);
   ReleaseDC(chain->wnd, window_dc);
   if (!image->sw.dc)
      return fail(VK_ERROR_OUT_OF_HOST_MEMORY);

   BITMAPINFO info = {};
   info.bmiHeader.biSize = sizeof(info.bmiHeader);
   info.bmiHeader.biWidth = create_info->imageExtent.width;
   info.bmiHeader.biHeight = -create_info->imageExtent.height;
   info.bmiHeader.biPlanes = 1;
   info.bmiHeader.biBitCount = 32;
   info.bmiHeader.biCompression = BI_RGB;

   image->sw.bmp = CreateDIBSection(image->sw.dc, &info, DIB_RGB_COLORS,
                                    &image->sw.ppvBits, NULL, 0);
   if (!image->sw.bmp || !image->sw.ppvBits)
      return fail(VK_ERROR_OUT_OF_HOST_MEMORY);

   HGDIOBJ previous = SelectObject(image->sw.dc, image->sw.bmp);
   if (!previous || previous == HGDI_ERROR)
      return fail(VK_ERROR_OUT_OF_HOST_MEMORY);

   BITMAP header;
   if (GetObject(image->sw.bmp, sizeof(BITMAP), &header) != sizeof(BITMAP))
      return fail(VK_ERROR_OUT_OF_HOST_MEMORY);
   image->sw.bmp_row_pitch = header.bmWidthBytes;

   return VK_SUCCESS;
}

static void
wsi_win32_image_finish(struct wsi_win32_swapchain *chain,
                       const VkAllocationCallbacks *allocator,
                       struct wsi_win32_image *image)
{
   if (image->dxgi.swapchain_res)
      image->dxgi.swapchain_res->Release();

   if (image->sw.dc)
      DeleteDC(image->sw.dc);
   if(image->sw.bmp)
      DeleteObject(image->sw.bmp);
   wsi_destroy_image(&chain->base, &image->base);
   if (chain->d3d11.active)
      wsi_d3d11_finish_image(chain, image);
}

/* Waits until no frame is on its way to the window.  Returns whether there
 * was one. */
static bool
wsi_win32_presenter_wait(struct wsi_win32_swapchain *chain)
{
   struct wsi_win32_presenter *presenter = &chain->presenter;
   if (!presenter->running)
      return false;

   mtx_lock(&chain->acquire_mutex);
   const bool waited = presenter->image != NULL;
   while (presenter->image != NULL)
      u_cnd_monotonic_wait(&chain->acquire_cond, &chain->acquire_mutex);
   mtx_unlock(&chain->acquire_mutex);

   return waited;
}

static void
wsi_win32_presenter_finish(struct wsi_win32_swapchain *chain)
{
   struct wsi_win32_presenter *presenter = &chain->presenter;
   if (!presenter->running)
      return;

   /* What has been presented still gets to the window. */
   mtx_lock(&chain->acquire_mutex);
   presenter->stop = true;
   cnd_signal(&presenter->work);
   mtx_unlock(&chain->acquire_mutex);

   thrd_join(presenter->thread, NULL);
   cnd_destroy(&presenter->work);
   presenter->running = false;
}

static VkResult
wsi_win32_swapchain_destroy(struct wsi_swapchain *drv_chain,
                            const VkAllocationCallbacks *allocator)
{
   struct wsi_win32_swapchain *chain =
      (struct wsi_win32_swapchain *) drv_chain;

   wsi_win32_presenter_finish(chain);
   if (chain->d3d11.active) {
      wsi_d3d11_drain(chain);
      const HRESULT hr = wsi_d3d11_detach(chain);
      if (FAILED(hr))
         wsi_d3d11_report(chain, "detach", hr);
      wsi_d3d11_report(chain, "destroy", 0);
   }

   for (uint32_t i = 0; i < chain->base.image_count; i++)
      wsi_win32_image_finish(chain, allocator, &chain->images[i]);

   if (chain->dxgi && !chain->d3d11.active) {
      wsi_visual_guard guard(chain->surface);
      if (chain->surface->current_swapchain == chain)
         chain->surface->current_swapchain = NULL;
   }

   if (chain->dxgi)
      chain->dxgi->Release();
   if (chain->d3d11.active)
      wsi_d3d11_finish(chain);

   wsi_win32_pacer_finish(&chain->pacer);

   wsi_swapchain_finish(&chain->base);

   u_cnd_monotonic_destroy(&chain->acquire_cond);
   mtx_destroy(&chain->acquire_mutex);

   vk_free(allocator, chain);
   return VK_SUCCESS;
}

static struct wsi_image *
wsi_win32_get_wsi_image(struct wsi_swapchain *drv_chain,
                        uint32_t image_index)
{
   struct wsi_win32_swapchain *chain =
      (struct wsi_win32_swapchain *) drv_chain;

   return &chain->images[image_index].base;
}

static VkResult
wsi_win32_get_status(struct wsi_win32_swapchain *chain)
{
   mtx_lock(&chain->acquire_mutex);
   const VkResult status = chain->status;
   mtx_unlock(&chain->acquire_mutex);
   return status;
}

static void
wsi_win32_set_image_idle(struct wsi_win32_swapchain *chain,
                         struct wsi_win32_image *image)
{
   if (!chain->dxgi || chain->d3d11.active)
      mtx_lock(&chain->acquire_mutex);

   image->state = WSI_IMAGE_IDLE;

   if (!chain->dxgi || chain->d3d11.active) {
      u_cnd_monotonic_broadcast(&chain->acquire_cond);
      mtx_unlock(&chain->acquire_mutex);
   }
}

static VkResult
wsi_win32_release_images(struct wsi_swapchain *drv_chain,
                         uint32_t count, const uint32_t *indices)
{
   struct wsi_win32_swapchain *chain =
      (struct wsi_win32_swapchain *)drv_chain;

   const VkResult status = wsi_win32_get_status(chain);
   if (status == VK_ERROR_SURFACE_LOST_KHR)
      return status;

   for (uint32_t i = 0; i < count; i++) {
      uint32_t index = indices[i];
      assert(index < chain->base.image_count);
      assert(chain->images[index].state == WSI_IMAGE_DRAWING);
      wsi_win32_set_image_idle(chain, &chain->images[index]);
   }

   return VK_SUCCESS;
}

static bool
wsi_win32_find_idle_image(struct wsi_win32_swapchain *chain,
                          uint32_t *out_image_index)
{
   for (uint32_t i = 0; i < chain->base.image_count; i++) {
      if (chain->images[i].state == WSI_IMAGE_IDLE) {
         *out_image_index = i;
         chain->images[i].state = WSI_IMAGE_DRAWING;
         return true;
      }
   }
   return false;
}

static VkResult
wsi_win32_acquire_idle_cpu_image_locked(struct wsi_win32_swapchain *chain,
                                        const VkAcquireNextImageInfoKHR *info,
                                        uint32_t *out_image_index)
{
   /* A queued present may fail just as it returns the image. Check
    * both the status and the image under the same acquire_mutex.
    */
   if (chain->status != VK_SUCCESS)
      return chain->status;

   if (wsi_win32_find_idle_image(chain, out_image_index))
      return VK_SUCCESS;

   if (info->timeout == 0)
      return VK_NOT_READY;

   const uint64_t abs_timeout = os_time_get_absolute_timeout(info->timeout);
   struct timespec abs_timespec;
   timespec_from_nsec(&abs_timespec, abs_timeout);
   do {
      int ret = u_cnd_monotonic_timedwait(
         &chain->acquire_cond, &chain->acquire_mutex, &abs_timespec);
      if (ret == thrd_timedout)
         return VK_TIMEOUT;
      else if (ret != thrd_success)
         return VK_ERROR_OUT_OF_DATE_KHR;
      if (chain->status != VK_SUCCESS)
         return chain->status;
   } while (!wsi_win32_find_idle_image(chain, out_image_index));

   return VK_SUCCESS;
}

static inline VkResult
wsi_win32_acquire_idle_cpu_image(struct wsi_win32_swapchain *chain,
                                 const VkAcquireNextImageInfoKHR *info,
                                 uint32_t *out_image_index)
{
   mtx_lock(&chain->acquire_mutex);
   VkResult result = wsi_win32_acquire_idle_cpu_image_locked(chain, info,
                                                             out_image_index);
   mtx_unlock(&chain->acquire_mutex);
   return result;
}

static VkResult
wsi_win32_acquire_next_image(struct wsi_swapchain *drv_chain,
                             const VkAcquireNextImageInfoKHR *info,
                             uint32_t *image_index)
{
   struct wsi_win32_swapchain *chain =
      (struct wsi_win32_swapchain *)drv_chain;

   if (chain->d3d11.active)
      return wsi_d3d11_acquire(chain, info->timeout, image_index);

   /* acquire timeout has to be explicitly handled for sw wsi */
   if (!chain->dxgi)
      return wsi_win32_acquire_idle_cpu_image(chain, info, image_index);

   /* Bail early if the swapchain is broken */
   const VkResult status = wsi_win32_get_status(chain);
   if (status != VK_SUCCESS)
      return status;

   if (wsi_win32_find_idle_image(chain, image_index))
      return VK_SUCCESS;

   assert(chain->dxgi);
   uint32_t index = chain->dxgi->GetCurrentBackBufferIndex();
   if (chain->images[index].state == WSI_IMAGE_DRAWING) {
      index = (index + 1) % chain->base.image_count;
      assert(chain->images[index].state == WSI_IMAGE_QUEUED);
   }
   if (chain->wsi->wsi->WaitForFences(chain->base.device, 1,
                                      &chain->base.fences[index],
                                      false, info->timeout) != VK_SUCCESS)
      return VK_TIMEOUT;

   *image_index = index;
   chain->images[index].state = WSI_IMAGE_DRAWING;
   return VK_SUCCESS;
}

static VkResult
wsi_win32_queue_present_dxgi(struct wsi_win32_swapchain *chain,
                             struct wsi_win32_image *image,
                             const VkPresentRegionKHR *damage)
{
   uint32_t rect_count = damage ? damage->rectangleCount : 0;
   STACK_ARRAY(RECT, rects, rect_count);

   for (uint32_t r = 0; r < rect_count; r++) {
      rects[r].left = damage->pRectangles[r].offset.x;
      rects[r].top = damage->pRectangles[r].offset.y;
      rects[r].right = damage->pRectangles[r].offset.x + damage->pRectangles[r].extent.width;
      rects[r].bottom = damage->pRectangles[r].offset.y + damage->pRectangles[r].extent.height;
   }

   DXGI_PRESENT_PARAMETERS params = {
      rect_count,
      rects,
   };

   image->state = WSI_IMAGE_QUEUED;
   UINT sync_interval = chain->base.present_mode == VK_PRESENT_MODE_FIFO_KHR ? 1 : 0;
   UINT present_flags = chain->base.present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ?
      DXGI_PRESENT_ALLOW_TEARING : 0;

   HRESULT hres = chain->dxgi->Present1(sync_interval, present_flags, &params);
   switch (hres) {
   case DXGI_ERROR_DEVICE_REMOVED: return VK_ERROR_DEVICE_LOST;
   case E_OUTOFMEMORY: return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   default:
      if (FAILED(hres))
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      break;
   }

   wsi_visual_guard guard(chain->surface);
   if (chain->surface->current_swapchain != chain) {
      chain->surface->visual->SetContent(chain->dxgi);
      chain->wsi->dxgi.dcomp->Commit();
      chain->surface->current_swapchain = chain;
   }

   /* Mark the other image idle */
   chain->status = VK_SUCCESS;
   return VK_SUCCESS;
}

/* Windows of some classes have a DC of their own, which GetDC() always
 * returns and which must not be used by two threads at a time.  Nobody tells
 * the application when the presenter works, so this one takes another DC. */
static HDC
wsi_win32_presenter_get_dc(HWND wnd)
{
   if (!(GetClassLongW(wnd, GCL_STYLE) & (CS_OWNDC | CS_CLASSDC)))
      return GetDC(wnd);

   const LONG style = GetWindowLongW(wnd, GWL_STYLE);
   DWORD flags = DCX_CACHE;
   if (style & WS_CLIPCHILDREN)
      flags |= DCX_CLIPCHILDREN;
   if (style & WS_CLIPSIBLINGS)
      flags |= DCX_CLIPSIBLINGS;
   return GetDCEx(wnd, NULL, flags);
}

/* Gets a frame from the GPU to the screen, either in vkQueuePresentKHR() or
 * in the presenter.  Only one thread at a time may do that for a swapchain.
 * Returns its new status and leaves the state of the image to the caller. */
static VkResult
wsi_win32_present_cpu_image(struct wsi_win32_swapchain *chain,
                            struct wsi_win32_image *image,
                            bool presenter)
{
   const struct wsi_swapchain *drv_chain = &chain->base;
   VkResult status = chain->status;

   /* Common WSI waits before CPU presentation for software devices. For a
    * hardware device using GDI, wait for this image's GPU copy here. */
   if (!drv_chain->wsi->sw) {
      const VkResult result = drv_chain->wsi->WaitForFences(
         drv_chain->device, 1, &drv_chain->fences[image - chain->images],
         true, UINT64_MAX);
      if (result != VK_SUCCESS)
         return result;

      /* The driver may have chosen memory which has to be invalidated, see
       * wsi_memory_allocate_info::win32_cpu_reads. If that fails, there is
       * nothing to show. The driver does not choose it for the next chain. */
      VkMappedMemoryRange range = {};
      range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
      range.memory = drv_chain->blit.type == WSI_SWAPCHAIN_NO_BLIT ?
                     image->base.memory : image->base.blit.memory;
      range.size = VK_WHOLE_SIZE;
      const VkResult seen = drv_chain->wsi->InvalidateMappedMemoryRanges(
         drv_chain->device, 1, &range);
      if (seen != VK_SUCCESS)
         return seen == VK_ERROR_DEVICE_LOST ? seen : VK_ERROR_OUT_OF_DATE_KHR;
   }

   const uint8_t *ptr = (const uint8_t *)image->base.cpu_map;
   /* A 32-bit BI_RGB DIB stores B, G, R, X bytes on Windows. */
   const VkFormat format = drv_chain->image_info.create.format;
   const auto *pack = format == VK_FORMAT_R8G8B8A8_UNORM
      ? util_format_pack_description(PIPE_FORMAT_B8G8R8A8_UNORM) : nullptr;
   uint32_t hash = 2166136261u;
   uint64_t nonzero_rgb = 0;
   const uint32_t width = chain->extent.width, height = chain->extent.height;

   /* Eligible BGRA frames skip the CPU row copy: GDI reads the mapped rows
    * in place. Everything else (other formats, padded strides, the debug
    * pixel walk) keeps the generic swizzle path. Note that enabling
    * WSI_DEBUG=win32 forces the generic path, so pixel-level debugging
    * changes the submission route; compare against
    * MESA_WSI_WIN32_DIRECT_DIB=false when triaging visuals. */
   const bool direct_dib = chain->direct_dib && !(WSI_DEBUG & WSI_DEBUG_WIN32) &&
      (format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB) &&
      wsi_win32_direct_dib_tight_stride(width, height,
                                        image->base.row_pitches[0]);

   const auto copy_rows_to_dib = [&]() {
      const uint8_t *src = ptr;
      uint8_t *dst = (uint8_t *)image->sw.ppvBits;
      for (unsigned h = 0; h < height; h++) {
         if (pack) {
            pack->pack_rgba_8unorm(dst, image->sw.bmp_row_pitch,
                                   src, image->base.row_pitches[0],
                                   width, 1);
         } else {
            memcpy(dst, src, (size_t)width * 4);
         }
         if (WSI_DEBUG & WSI_DEBUG_WIN32) {
            for (unsigned x = 0; x < width; x++) {
               uint32_t pixel;
               memcpy(&pixel, src + (uint64_t)x * 4, sizeof(pixel));
               nonzero_rgb += (pixel & 0xffffffu) != 0;
               hash = (hash ^ pixel) * 16777619u;
            }
         }
         dst += image->sw.bmp_row_pitch;
         src += image->base.row_pitches[0];
      }
   };

   if (!direct_dib)
      copy_rows_to_dib();

   /* A common window DC must be acquired and released on the same thread.
    * Swapchain creation, presentation and destruction may use different
    * threads, so keep its lifetime within this present call. */
   HDC window_dc = presenter ? wsi_win32_presenter_get_dc(chain->wnd) :
                               GetDC(chain->wnd);
   BOOL copied = FALSE, flushed = FALSE;
   COLORREF window_center = CLR_INVALID;
   if (window_dc) {
      const VkResult show = wsi_d3d11_show_gdi(chain, [&]() {
         if (direct_dib && wsi_win32_direct_dib_dc_ready(window_dc, width, height))
            copied = wsi_win32_direct_dib_submit(window_dc, ptr, width, height);
         if (!copied) {
            /* Clipped target, unusual DC state, or a failed fast path: fill
             * the DIB section and use the reference blit. SRCCOPY overwrites
             * any partial direct transfer, so the retry is idempotent. */
            if (direct_dib)
               copy_rows_to_dib();
            copied = StretchBlt(window_dc, 0, 0, width, height,
                                image->sw.dc, 0, 0, width, height, SRCCOPY);
         }
         /* Complete this thread's GDI batch before another present can write
          * the mapped image storage (direct path) or the DIB section, or a
          * different thread can destroy its objects. */
         flushed = GdiFlush();
         if (WSI_DEBUG & WSI_DEBUG_WIN32)
            window_center = GetPixel(window_dc, width / 2, height / 2);
      });
      ReleaseDC(chain->wnd, window_dc);
      if (show != VK_SUCCESS)
         return show;
   }
   if (!copied || !flushed)
      status = VK_ERROR_SURFACE_LOST_KHR;

   /* GdiFlush only drains GDI commands. Join the compositor's presentation
    * before releasing the image, and measure that wait: when it blocked at
    * all and this present completed a full display period after the previous
    * one, the compositor is already pacing this swapchain. Otherwise (the
    * call returned immediately because the window is occluded or the
    * desktop is idle, or the desktop refreshes faster than the cap) the
    * private timer caps the producer below, so queueing stays bounded
    * either way and the two waits never chain into a fixed double period.
    * A paced present also re-anchors the fallback deadline to the completed
    * composition, keeping the timer phase-locked to the display. */
   bool compositor_paced = false;
   bool compositor_resumed = false;
   if (chain->pacer.timer && status == VK_SUCCESS) {
      LARGE_INTEGER before, after;
      if (QueryPerformanceCounter(&before)) {
         if (FAILED(DwmFlush())) {
            status = VK_ERROR_SURFACE_LOST_KHR;
         } else if (QueryPerformanceCounter(&after)) {
            const int64_t dwm_elapsed = after.QuadPart - before.QuadPart;
            /* Resume detection must see the previous frame's blocked
             * state, so it runs before wsi_win32_pacer_presented(). */
            compositor_resumed =
               wsi_win32_pacer_compositor_resumed(&chain->pacer, dwm_elapsed);
            compositor_paced =
               wsi_win32_pacer_compositor_paced(&chain->pacer,
                                                dwm_elapsed, after.QuadPart);
            wsi_win32_pacer_presented(&chain->pacer,
                                      dwm_elapsed, after.QuadPart);
            if (compositor_paced)
               wsi_win32_pacer_sync_compositor(&chain->pacer, after.QuadPart);
         }
      } else if (FAILED(DwmFlush())) {
         status = VK_ERROR_SURFACE_LOST_KHR;
      }
   }

   /* Producer cap for frames the compositor did not pace. A resumed frame
    * is released immediately: its deadline was just re-anchored to the
    * composition it already waited for, so the remaining wait is zero and
    * skipping it is equivalent. Running after the compositor join keeps a
    * single phase reference and leaves the VBlank wait as the only pacing
    * on a display-locked desktop; a late frame still resets the deadline
    * instead of accumulating catch-up slots. */
   if (!compositor_paced && !compositor_resumed && chain->pacer.timer &&
       status == VK_SUCCESS &&
       !wsi_win32_pacer_wait(&chain->pacer,
                             wsi_win32_pacer_min_block(&chain->pacer))) {
      status = VK_ERROR_SURFACE_LOST_KHR;
   }

   if (WSI_DEBUG & WSI_DEBUG_WIN32) {
      uint32_t cpu_center;
      const char *center = (const char *)image->base.cpu_map +
         (uint64_t)(chain->extent.height / 2) * image->base.row_pitches[0] +
         (chain->extent.width / 2) * 4;
      memcpy(&cpu_center, center, sizeof(cpu_center));
      fprintf(stderr, "Win32 WSI present %" PRIu64 ": %ux%u gpu_pitch=%u dib_pitch=%d "
                   "nonzero_rgb=%" PRIu64 " pixel_hash=%08x cpu_center=%08x "
                   "window_center=%08lx blit=%d flush=%d status=%d\n",
                   ++chain->gdi_present_count, chain->extent.width, chain->extent.height,
                   image->base.row_pitches[0], image->sw.bmp_row_pitch, nonzero_rgb,
                   hash, cpu_center, window_center, copied, flushed, status);
      fflush(stderr);
      if (debug_get_option_mesa_wsi_win32_d3d11())
         wsi_d3d11_report(chain, "present", status);
   }

   return status;
}

/* Whoever has presented an image gives it back. */
static void
wsi_win32_finish_present_locked(struct wsi_win32_swapchain *chain,
                                struct wsi_win32_image *image,
                                VkResult status)
{
   chain->status = status;
   image->state = WSI_IMAGE_IDLE;
   u_cnd_monotonic_broadcast(&chain->acquire_cond);
}

static int
wsi_win32_presenter_main(void *data)
{
   struct wsi_win32_swapchain *chain = (struct wsi_win32_swapchain *)data;
   struct wsi_win32_presenter *presenter = &chain->presenter;
   int priority = THREAD_PRIORITY_NORMAL;

   u_thread_setname("vk present");

   mtx_lock(&chain->acquire_mutex);
   for (;;) {
      while (presenter->image == NULL && !presenter->stop)
         cnd_wait(&presenter->work, &chain->acquire_mutex);

      struct wsi_win32_image *image = presenter->image;
      if (image == NULL)
         break;
      mtx_unlock(&chain->acquire_mutex);

      /* These decide about the scale of the window's DC and about who gets
       * a processor first.  They are supposed to be the caller's. */
      SetThreadDpiAwarenessContext(presenter->dpi_context);
      if (presenter->priority != priority &&
          SetThreadPriority(GetCurrentThread(), presenter->priority))
         priority = presenter->priority;

      const VkResult status = wsi_win32_present_cpu_image(chain, image, true);

      mtx_lock(&chain->acquire_mutex);
      presenter->image = NULL;
      wsi_win32_finish_present_locked(chain, image, status);
   }
   mtx_unlock(&chain->acquire_mutex);

   return 0;
}

static bool
wsi_win32_presenter_start(struct wsi_win32_swapchain *chain)
{
   struct wsi_win32_presenter *presenter = &chain->presenter;
   if (presenter->running)
      return true;

   if (cnd_init(&presenter->work) == thrd_success) {
      if (u_thread_create(&presenter->thread, wsi_win32_presenter_main,
                          chain) == thrd_success) {
         presenter->running = true;
         return true;
      }
      cnd_destroy(&presenter->work);
   }

   /* It works without. */
   wsi_win32_present_overlap_init(&chain->overlap, 0);
   return false;
}

static VkResult
wsi_win32_queue_present(struct wsi_swapchain *drv_chain,
                        uint32_t image_index,
                        uint64_t present_id,
                        const VkPresentRegionKHR *damage)
{
   struct wsi_win32_swapchain *chain = (struct wsi_win32_swapchain *) drv_chain;
   struct wsi_win32_presenter *presenter = &chain->presenter;
   assert(image_index < chain->base.image_count);
   struct wsi_win32_image *image = &chain->images[image_index];

   assert(image->state == WSI_IMAGE_DRAWING);

   if (chain->d3d11.active)
      return wsi_d3d11_queue_present(chain, image);

   if (chain->dxgi)
      return wsi_win32_queue_present_dxgi(chain, image, damage);

   /* From here on nobody else touches the status, the window or the pacer. */
   const bool waited = wsi_win32_presenter_wait(chain);

   /* A broken swapchain has to say so.  If it only broke while the frame
    * before was on its way, this is the first chance. */
   if (chain->overlap.active && chain->status == VK_SUCCESS &&
       wsi_win32_presenter_start(chain)) {
      const bool ready = waited &&
         drv_chain->wsi->WaitForFences(drv_chain->device, 1,
                                       &drv_chain->fences[image_index],
                                       true, 0) == VK_SUCCESS;
      wsi_win32_present_overlap_queued(&chain->overlap, ready);

      mtx_lock(&chain->acquire_mutex);
      image->state = WSI_IMAGE_QUEUED;
      presenter->image = image;
      presenter->dpi_context = GetThreadDpiAwarenessContext();
      presenter->priority = GetThreadPriority(GetCurrentThread());
      cnd_signal(&presenter->work);
      mtx_unlock(&chain->acquire_mutex);
      return VK_SUCCESS;
   }

   const VkResult status = wsi_win32_present_cpu_image(chain, image, false);

   mtx_lock(&chain->acquire_mutex);
   wsi_win32_finish_present_locked(chain, image, status);
   mtx_unlock(&chain->acquire_mutex);

   LARGE_INTEGER now;
   if (QueryPerformanceCounter(&now))
      wsi_win32_present_overlap_shown(&chain->overlap, now.QuadPart);

   return status;
}

/* How long a frame is on the screen at least */
static int64_t
wsi_win32_frame_period(const struct wsi_win32_pacer *pacer)
{
   DWM_TIMING_INFO info = {};
   info.cbSize = sizeof(info);
   if (FAILED(DwmGetCompositionTimingInfo(NULL, &info)))
      return pacer->period;

   /* The producer cap may be slower than the display, and vice versa. */
   const int64_t slowest = pacer->frequency / 20;
   return MAX2(pacer->period, MIN2((int64_t)info.qpcRefreshPeriod, slowest));
}

static VkResult
wsi_win32_surface_create_swapchain_dxgi(
   wsi_win32_surface *surface,
   VkDevice device,
   struct wsi_win32 *wsi,
   const VkSwapchainCreateInfoKHR *create_info,
   struct wsi_win32_swapchain *chain)
{
   IDXGIFactory4 *factory = wsi->dxgi.factory;
   ID3D12CommandQueue *queue =
      (ID3D12CommandQueue *)wsi->wsi->win32.get_d3d12_command_queue(device);

   DXGI_ALPHA_MODE alpha_mode;
   switch (create_info->compositeAlpha) {
   case VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR:
      alpha_mode = DXGI_ALPHA_MODE_IGNORE;
      break;
   case VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR:
      alpha_mode = DXGI_ALPHA_MODE_PREMULTIPLIED;
      break;
   case VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR:
      alpha_mode = DXGI_ALPHA_MODE_STRAIGHT;
      break;
   default:
      alpha_mode = DXGI_ALPHA_MODE_UNSPECIFIED;
      break;
   }

   DXGI_SWAP_CHAIN_DESC1 desc = {
      create_info->imageExtent.width,
      create_info->imageExtent.height,
      DXGI_FORMAT_B8G8R8A8_UNORM,
      create_info->imageArrayLayers > 1,  // Stereo
      { 1 },                              // SampleDesc
      0,                                  // Usage (filled in below)
      create_info->minImageCount,
      DXGI_SCALING_STRETCH,
      DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL,
      alpha_mode,
      chain->base.present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ?
         DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u
   };

   const VkImageUsageFlags2KHR image_usage = vk_swapchain_usage_flags(create_info);

   if (image_usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))
      desc.BufferUsage |= DXGI_USAGE_SHADER_INPUT;

   if (image_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
      desc.BufferUsage |= DXGI_USAGE_RENDER_TARGET_OUTPUT;

   IDXGISwapChain1 *swapchain1;
   if (FAILED(factory->CreateSwapChainForComposition(queue, &desc, NULL, &swapchain1)) ||
       FAILED(swapchain1->QueryInterface(&chain->dxgi)))
      return VK_ERROR_INITIALIZATION_FAILED;

   swapchain1->Release();

   wsi_visual_guard guard(surface);
   if (surface->composition || !wsi->dxgi.dcomp)
      return VK_ERROR_INITIALIZATION_FAILED;
   if (!surface->target &&
       FAILED(wsi->dxgi.dcomp->CreateTargetForHwnd(surface->base.hwnd, false, &surface->target)))
      return VK_ERROR_INITIALIZATION_FAILED;

   if (!surface->visual) {
      if (FAILED(wsi->dxgi.dcomp->CreateVisual(&surface->visual)) ||
          FAILED(surface->target->SetRoot(surface->visual)) ||
          FAILED(surface->visual->SetContent(chain->dxgi)) ||
          FAILED(wsi->dxgi.dcomp->Commit()))
         return VK_ERROR_INITIALIZATION_FAILED;

      surface->current_swapchain = chain;
   }
   return VK_SUCCESS;
}

static VkResult
wsi_win32_try_create_swapchain(
   bool d3d11,
   VkIcdSurfaceBase *icd_surface,
   VkDevice device,
   struct wsi_device *wsi_device,
   const VkSwapchainCreateInfoKHR *create_info,
   const VkAllocationCallbacks *allocator,
   struct wsi_swapchain **swapchain_out)
{
   wsi_win32_surface *surface = (wsi_win32_surface *)icd_surface;
   struct wsi_win32 *wsi =
      (struct wsi_win32 *) wsi_device->wsi[VK_ICD_WSI_PLATFORM_WIN32];

   assert(create_info->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);

   const unsigned num_images = create_info->minImageCount;
   struct wsi_win32_swapchain *chain;
   size_t size = sizeof(*chain) + num_images * sizeof(chain->images[0]);

   chain = (wsi_win32_swapchain *)vk_zalloc(allocator, size,
                     8, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);

   if (chain == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   int ret = mtx_init(&chain->acquire_mutex, mtx_plain);
   if (ret != thrd_success) {
      vk_free(allocator, chain);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   ret = u_cnd_monotonic_init(&chain->acquire_cond);
   if (ret != thrd_success) {
      mtx_destroy(&chain->acquire_mutex);
      vk_free(allocator, chain);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   const VkImageUsageFlags2KHR image_usage = vk_swapchain_usage_flags(create_info);

   struct wsi_dxgi_image_params dxgi_image_params = {
      { WSI_IMAGE_TYPE_DXGI },
   };
   /* D3D11 always blits to an independent shared texture, even when the
    * application has not requested storage usage. */
   dxgi_image_params.storage_image = d3d11 || (image_usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;

   struct wsi_cpu_image_params cpu_image_params = {
      { WSI_IMAGE_TYPE_CPU },
   };

   bool supports_dxgi = d3d11 || (wsi->dxgi.factory && wsi->dxgi.dcomp &&
                                   wsi->wsi->win32.get_d3d12_command_queue);
   struct wsi_base_image_params *image_params = supports_dxgi ?
      &dxgi_image_params.base : &cpu_image_params.base;

   VkResult result = wsi_swapchain_init(wsi_device, &chain->base, device,
                                        create_info, image_params,
                                        allocator);
   if (result != VK_SUCCESS) {
      u_cnd_monotonic_destroy(&chain->acquire_cond);
      mtx_destroy(&chain->acquire_mutex);
      vk_free(allocator, chain);
      return result;
   }

   chain->base.destroy = wsi_win32_swapchain_destroy;
   chain->base.get_wsi_image = wsi_win32_get_wsi_image;
   chain->base.acquire_next_image = wsi_win32_acquire_next_image;
   chain->base.release_images = wsi_win32_release_images;
   chain->base.queue_present = wsi_win32_queue_present;
   chain->base.present_mode = wsi_swapchain_get_present_mode(wsi_device, create_info);
   chain->extent = create_info->imageExtent;
   chain->direct_dib = !supports_dxgi && debug_get_option_mesa_wsi_win32_direct_dib();

   chain->wsi = wsi;
   chain->status = VK_SUCCESS;

   chain->surface = surface;
   chain->d3d11.active = d3d11;
   if (WSI_DEBUG & WSI_DEBUG_WIN32) {
      static LONG sequence;
      chain->trace_id = InterlockedIncrement(&sequence);
   }

   if (!supports_dxgi &&
       !wsi_win32_pacer_init(&chain->pacer, wsi_device->win32.cpu_present_fps)) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto fail;
   }
   if (chain->pacer.timer && debug_get_option_mesa_wsi_win32_present_overlap()) {
      wsi_win32_present_overlap_init(&chain->overlap,
                                     wsi_win32_frame_period(&chain->pacer));
   }

   /* The last frame of the swapchain before must not replace one of ours. */
   if (create_info->oldSwapchain != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(wsi_swapchain, drv_old, create_info->oldSwapchain);
      struct wsi_win32_swapchain *old = (struct wsi_win32_swapchain *)drv_old;
      wsi_win32_presenter_wait(old);
      wsi_win32_present_overlap_init(&old->overlap, 0);
   }

   if (d3d11) {
      if (chain->base.blit.queue || chain->base.blit.type != WSI_SWAPCHAIN_IMAGE_BLIT ||
          chain->base.present_mode != VK_PRESENT_MODE_FIFO_KHR) {
         result = VK_ERROR_FEATURE_NOT_PRESENT;
         goto fail;
      }
      const HRESULT hr = wsi_d3d11_init(chain, create_info);
      if (FAILED(hr)) {
         wsi_d3d11_report(chain, "device", hr);
         result = VK_ERROR_INITIALIZATION_FAILED;
         goto fail;
      }
   } else if (image_params->image_type == WSI_IMAGE_TYPE_DXGI) {
      result = wsi_win32_surface_create_swapchain_dxgi(surface, device, wsi, create_info, chain);
      if (result != VK_SUCCESS)
         goto fail;
   }

   for (uint32_t image = 0; image < num_images; image++) {
      result = wsi_win32_image_init(device, chain,
                                    create_info, allocator,
                                    &chain->images[image]);
      if (result != VK_SUCCESS)
         goto fail;

      chain->base.image_count++;
   }

   if (d3d11) {
      wsi_visual_guard guard(surface);
      const HRESULT hr = wsi_d3d11_prepare_target(surface);
      if (FAILED(hr)) {
         wsi_d3d11_report(chain, "composition", hr);
         result = VK_ERROR_INITIALIZATION_FAILED;
         goto fail;
      }
      /* A visual can retain its contents past a failed commit. Keep the
       * first module references alive through composition teardown. */
      if (!surface->d3d_module) {
         surface->d3d_module = chain->d3d11.d3d_module;
         surface->dxgi_module = chain->d3d11.dxgi_module;
         chain->d3d11.d3d_module = chain->d3d11.dxgi_module = nullptr;
      }
      wsi_d3d11_report(chain, "created", 0);
   }

   /* Do not cut off an old chain during construction. Common WSI may
    * still fail (e.g. allocating per-image fences). Handover happens
    * when the replacement actually presents. */
   if (d3d11 || !chain->dxgi) {
      wsi_visual_guard guard(surface);
      /* The first chain may use GDI before DirectComposition exists,
       * including when a replacement uses a different adapter. */
      if (surface->composition || debug_get_option_mesa_wsi_win32_d3d11()) {
         chain->visual_generation = wsi_d3d11_new_generation(&surface->visual_order);
         if (!chain->visual_generation) {
            result = VK_ERROR_SURFACE_LOST_KHR;
            goto fail;
         }
      }
   }

   *swapchain_out = &chain->base;
   return VK_SUCCESS;

fail:
   if (d3d11)
      wsi_d3d11_report(chain, "create-failed", result);
   if (!d3d11 && chain->dxgi && wsi->dxgi.dcomp) {
      wsi_visual_guard guard(surface);
      if (!surface->composition && surface->visual &&
          (!surface->current_swapchain || surface->current_swapchain == chain)) {
         surface->visual->SetContent(NULL);
         surface->current_swapchain = NULL;
         wsi->dxgi.dcomp->Commit();
      }
   }
   wsi_win32_swapchain_destroy(&chain->base, allocator);
   return result;
}

static VkResult
wsi_win32_surface_create_swapchain(
   VkIcdSurfaceBase *icd_surface,
   VkDevice device,
   struct wsi_device *wsi_device,
   const VkSwapchainCreateInfoKHR *create_info,
   const VkAllocationCallbacks *allocator,
   struct wsi_swapchain **swapchain_out)
{
   auto *surface = (wsi_win32_surface *)icd_surface;
   bool try_d3d11 = wsi_d3d11_eligible(wsi_device, create_info);
   if (try_d3d11) {
      wsi_visual_guard guard(surface);
      try_d3d11 = !surface->d3d11_failed;
   }
   if (try_d3d11) {
      wsi_d3d11_creating = true;
      VkResult result = wsi_win32_try_create_swapchain(true, icd_surface, device, wsi_device,
                                                       create_info, allocator, swapchain_out);
      wsi_d3d11_creating = false;
      if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST ||
          result == VK_ERROR_SURFACE_LOST_KHR)
         return result;
      if (WSI_DEBUG & WSI_DEBUG_WIN32)
         fprintf(stderr, "Win32 WSI D3D11 setup failed (%d), retrying with GDI\n", result);
   }
   return wsi_win32_try_create_swapchain(false, icd_surface, device, wsi_device,
                                         create_info, allocator, swapchain_out);
}

static IDXGIFactory4 *
dxgi_get_factory(bool debug)
{
   HMODULE dxgi_mod = LoadLibraryA("DXGI.DLL");
   if (!dxgi_mod) {
      return NULL;
   }

   typedef HRESULT(WINAPI *PFN_CREATE_DXGI_FACTORY2)(UINT flags, REFIID riid, void **ppFactory);
   PFN_CREATE_DXGI_FACTORY2 CreateDXGIFactory2;

   CreateDXGIFactory2 = (PFN_CREATE_DXGI_FACTORY2)GetProcAddress(dxgi_mod, "CreateDXGIFactory2");
   if (!CreateDXGIFactory2) {
      return NULL;
   }

   UINT flags = 0;
   if (debug)
      flags |= DXGI_CREATE_FACTORY_DEBUG;

   IDXGIFactory4 *factory;
   HRESULT hr = CreateDXGIFactory2(flags, IID_PPV_ARGS(&factory));
   if (FAILED(hr)) {
      return NULL;
   }

   return factory;
}

static IDCompositionDevice *
dcomp_get_device()
{
   HMODULE dcomp_mod = LoadLibraryA("DComp.DLL");
   if (!dcomp_mod) {
      return NULL;
   }

   typedef HRESULT (STDAPICALLTYPE *PFN_DCOMP_CREATE_DEVICE)(IDXGIDevice *, REFIID, void **);
   PFN_DCOMP_CREATE_DEVICE DCompositionCreateDevice;

   DCompositionCreateDevice = (PFN_DCOMP_CREATE_DEVICE)GetProcAddress(dcomp_mod, "DCompositionCreateDevice");
   if (!DCompositionCreateDevice) {
      return NULL;
   }

   IDCompositionDevice *device;
   HRESULT hr = DCompositionCreateDevice(NULL, IID_PPV_ARGS(&device));
   if (FAILED(hr)) {
      return NULL;
   }

   return device;
}

VkResult
wsi_win32_init_wsi(struct wsi_device *wsi_device,
                   const VkAllocationCallbacks *alloc,
                   VkPhysicalDevice physical_device)
{
   struct wsi_win32 *wsi;
   VkResult result;

   wsi = (wsi_win32 *)vk_zalloc(alloc, sizeof(*wsi), 8,
                   VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!wsi) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      goto fail;
   }

   wsi->physical_device = physical_device;
   wsi->alloc = alloc;
   wsi->wsi = wsi_device;

   if (!wsi_device->sw && wsi_device->win32.get_d3d12_command_queue) {
      wsi->dxgi.factory = dxgi_get_factory(WSI_DEBUG & WSI_DEBUG_DXGI);
      if (!wsi->dxgi.factory) {
         vk_free(alloc, wsi);
         result = VK_ERROR_INITIALIZATION_FAILED;
         goto fail;
      }
      wsi->dxgi.dcomp = dcomp_get_device();
      if (!wsi->dxgi.dcomp) {
         wsi->dxgi.factory->Release();
         vk_free(alloc, wsi);
         result = VK_ERROR_INITIALIZATION_FAILED;
         goto fail;
      }
   }

   wsi->base.get_support = wsi_win32_surface_get_support;
   wsi->base.get_capabilities2 = wsi_win32_surface_get_capabilities2;
   wsi->base.get_formats = wsi_win32_surface_get_formats;
   wsi->base.get_formats2 = wsi_win32_surface_get_formats2;
   wsi->base.get_present_modes = wsi_win32_surface_get_present_modes;
   wsi->base.get_present_rectangles = wsi_win32_surface_get_present_rectangles;
   wsi->base.create_swapchain = wsi_win32_surface_create_swapchain;

   wsi_device->wsi[VK_ICD_WSI_PLATFORM_WIN32] = &wsi->base;

   return VK_SUCCESS;

fail:
   wsi_device->wsi[VK_ICD_WSI_PLATFORM_WIN32] = NULL;

   return result;
}

void
wsi_win32_finish_wsi(struct wsi_device *wsi_device,
                  const VkAllocationCallbacks *alloc)
{
   struct wsi_win32 *wsi =
      (struct wsi_win32 *)wsi_device->wsi[VK_ICD_WSI_PLATFORM_WIN32];
   if (!wsi)
      return;

   if (wsi->dxgi.factory)
      wsi->dxgi.factory->Release();
   if (wsi->dxgi.dcomp)
      wsi->dxgi.dcomp->Release();

   vk_free(alloc, wsi);
}
