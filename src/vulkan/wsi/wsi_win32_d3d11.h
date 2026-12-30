/* SPDX-License-Identifier: MIT */
/* Private Win32 WSI implementation, included after the platform types.
 * Shared textures decouple Vulkan image acquisition from the D3D11
 * back-buffer rotation. Neither device maps the pixels on the CPU. */
#ifndef WSI_WIN32_D3D11_H
#define WSI_WIN32_D3D11_H

#include "vk_wsi_win32_memory.h"
#include "wsi_win32_d3d11_sync.h"

DEBUG_GET_ONCE_BOOL_OPTION(mesa_wsi_win32_d3d11,
                           "MESA_WSI_WIN32_D3D11", false)

/* The old chain can be destroyed while its replacement is presenting.
 * Protect the visual and its binding as a unit. Never wait for GPU work
 * or hold a swapchain's acquire_mutex under this lock. */
class wsi_visual_guard {
   SRWLOCK *lock;
public:
   explicit wsi_visual_guard(wsi_win32_surface *s) : lock(&s->visual_lock)
   {
      AcquireSRWLockExclusive(lock);
   }
   ~wsi_visual_guard() { ReleaseSRWLockExclusive(lock); }
   wsi_visual_guard(const wsi_visual_guard &) = delete;
   wsi_visual_guard &operator=(const wsi_visual_guard &) = delete;
};

static thread_local bool wsi_d3d11_creating;

void
wsi_win32_enable_shared_texture(struct wsi_device *wsi, uint64_t luid,
                               WSI_FN_GetPhysicalDeviceProcAddr proc_addr)
{
   auto *win = (wsi_win32 *)wsi->wsi[VK_ICD_WSI_PLATFORM_WIN32];
   if (!win || !luid || wsi->sw || wsi->win32.get_d3d12_command_queue ||
       !wsi->has_timeline_semaphore || !debug_get_option_mesa_wsi_win32_d3d11())
      return;
   /* Resolve driver entrypoints before swapchain creation. This must work
    * even if the application never enabled Win32 semaphore imports. */
   win->dxgi.import_fence = (PFN_vkImportSemaphoreWin32HandleKHR)
      proc_addr(wsi->pdevice, "vkImportSemaphoreWin32HandleKHR");
   if (!wsi->WaitSemaphores)
      wsi->WaitSemaphores = (PFN_vkWaitSemaphores)proc_addr(wsi->pdevice, "vkWaitSemaphores");
   if (win->dxgi.import_fence && wsi->WaitSemaphores)
      win->dxgi.d3d11_luid = luid;
}

template <typename T>
static void
wsi_d3d11_release(T *&p)
{
   if (p) {
      p->Release();
      p = nullptr;
   }
}

template <typename T>
struct wsi_d3d11_temp {
   T *p = nullptr;
   wsi_d3d11_temp() = default;
   wsi_d3d11_temp(const wsi_d3d11_temp &) = delete;
   wsi_d3d11_temp &operator=(const wsi_d3d11_temp &) = delete;
   ~wsi_d3d11_temp() { wsi_d3d11_release(p); }
};

static HMODULE
wsi_d3d11_system_library(const wchar_t *name)
{
   /* A DXVK game commonly has both DLLs beside the application. */
   wchar_t path[MAX_PATH];
   const UINT n = GetSystemDirectoryW(path, ARRAY_SIZE(path));
   if (!n || n >= ARRAY_SIZE(path) || n + 2 + wcslen(name) > ARRAY_SIZE(path))
      return nullptr;
   path[n] = L'\\';
   memcpy(path + n + 1, name, (wcslen(name) + 1) * sizeof(*path));
   return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

static void
wsi_d3d11_report(const wsi_win32_swapchain *chain, const char *event, int32_t code)
{
   if (!(WSI_DEBUG & WSI_DEBUG_WIN32))
      return;
   char line[256];
   snprintf(line, sizeof(line),
            "Win32 WSI pid=%lu chain=%lu path=%s event=%s code=%08x "
            "extent=%ux%u dxgi=%" PRIu64 " gdi=%" PRIu64 "\n",
            (unsigned long)GetCurrentProcessId(), (unsigned long)chain->trace_id,
            chain->d3d11.active ? "d3d11" : "gdi", event, (unsigned)code,
            chain->extent.width, chain->extent.height, chain->d3d11.presents,
            chain->gdi_present_count);
   OutputDebugStringA(line);
   fputs(line, stderr);
}

static DXGI_FORMAT
wsi_d3d11_format(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_B8G8R8A8_SRGB:
      return DXGI_FORMAT_B8G8R8A8_UNORM;
   case VK_FORMAT_R8G8B8A8_UNORM:
      return DXGI_FORMAT_R8G8B8A8_UNORM;
   default: return DXGI_FORMAT_UNKNOWN;
   }
}

static bool
wsi_d3d11_eligible(const wsi_device *wsi, const VkSwapchainCreateInfoKHR *ci)
{
   const auto *win = (const wsi_win32 *)wsi->wsi[VK_ICD_WSI_PLATFORM_WIN32];
   return win && win->dxgi.d3d11_luid && !wsi_d3d11_creating &&
          wsi_d3d11_supported(ci);
}

static HRESULT
wsi_d3d11_prepare_target(wsi_win32_surface *surface)
{
   if (surface->composition)
      return S_OK;
   if (surface->visual || surface->target)
      return E_UNEXPECTED;

   HMODULE module = wsi_d3d11_system_library(L"dcomp.dll");
   if (!module)
      return E_NOINTERFACE;
   using create_fn = HRESULT (WINAPI *)(IDXGIDevice *, REFIID, void **);
   auto create = (create_fn)GetProcAddress(module, "DCompositionCreateDevice");
   IDCompositionDevice *device = nullptr;
   IDCompositionTarget *target = nullptr;
   IDCompositionVisual *visual = nullptr;
   HRESULT hr = create ? create(nullptr, IID_PPV_ARGS(&device)) : E_NOINTERFACE;
   if (SUCCEEDED(hr))
      hr = device->CreateTargetForHwnd(surface->base.hwnd, false, &target);
   if (SUCCEEDED(hr))
      hr = device->CreateVisual(&visual);
   if (SUCCEEDED(hr))
      hr = target->SetRoot(visual);
   if (SUCCEEDED(hr))
      hr = device->Commit();
   if (FAILED(hr)) {
      wsi_d3d11_release(visual);
      wsi_d3d11_release(target);
      wsi_d3d11_release(device);
      FreeLibrary(module);
      return hr;
   }
   surface->composition_module = module;
   surface->composition = device;
   surface->target = target;
   surface->visual = visual;
   return S_OK;
}

/* Called with the visual lock held. After a failed Commit, the visual
 * might still refer to either chain. Retain the DLLs, never a stale chain
 * pointer. Require a fresh commit before rendering into a GDI replacement. */
static HRESULT
wsi_d3d11_set_content_locked(wsi_win32_surface *surface, wsi_win32_swapchain *chain)
{
   if (surface->current_swapchain == chain && !surface->content_uncertain)
      return S_OK;
   if (!surface->composition || !surface->visual)
      return E_UNEXPECTED;
   HRESULT hr = surface->visual->SetContent(chain ? chain->dxgi : nullptr);
   if (SUCCEEDED(hr))
      hr = surface->composition->Commit();
   surface->content_uncertain = FAILED(hr);
   surface->current_swapchain = SUCCEEDED(hr) ? chain : nullptr;
   return hr;
}

/* Serialize the GDI write and flush with handover. Wait for Vulkan,
 * acquire the DC and pace the compositor outside the visual lock. */
template <typename Draw>
static VkResult
wsi_d3d11_show_gdi(wsi_win32_swapchain *chain, Draw draw)
{
   if (!chain->visual_generation) {
      draw();
      return VK_SUCCESS;
   }
   auto *surface = chain->surface;
   wsi_visual_guard guard(surface);
   if (!wsi_d3d11_can_show(&surface->visual_order, chain->visual_generation))
      return VK_ERROR_OUT_OF_DATE_KHR;
   if (surface->composition &&
       FAILED(wsi_d3d11_set_content_locked(surface, nullptr)))
      return VK_ERROR_SURFACE_LOST_KHR;
   surface->visual_order.visible = chain->visual_generation;
   draw();
   return VK_SUCCESS;
}

static HRESULT
wsi_d3d11_detach(wsi_win32_swapchain *chain)
{
   auto *surface = chain->surface;
   wsi_visual_guard guard(surface);
   if (surface->current_swapchain != chain && !surface->content_uncertain)
      return S_OK;
   const HRESULT hr = wsi_d3d11_set_content_locked(surface, nullptr);
   surface->current_swapchain = nullptr;
   if (FAILED(hr))
      surface->content_uncertain = true;
   return hr;
}

static bool
wsi_d3d11_back_matches(const wsi_win32_swapchain *chain, const D3D11_TEXTURE2D_DESC &desc)
{
   return desc.Width == chain->extent.width && desc.Height == chain->extent.height &&
          desc.Format == chain->d3d11.format && desc.MipLevels == 1 && desc.ArraySize == 1 &&
          desc.SampleDesc.Count == 1 && !desc.SampleDesc.Quality;
}

static HRESULT
wsi_d3d11_init(wsi_win32_swapchain *chain, const VkSwapchainCreateInfoKHR *ci)
{
   auto &d = chain->d3d11;
   d.dxgi_module = wsi_d3d11_system_library(L"dxgi.dll");
   d.d3d_module = wsi_d3d11_system_library(L"d3d11.dll");
   if (!d.dxgi_module || !d.d3d_module)
      return E_NOINTERFACE;
   using factory_fn = HRESULT (WINAPI *)(UINT, REFIID, void **);
   auto factory_fn_ptr = (factory_fn)GetProcAddress(d.dxgi_module, "CreateDXGIFactory2");
   auto create = (PFN_D3D11_CREATE_DEVICE)GetProcAddress(d.d3d_module, "D3D11CreateDevice");
   if (!factory_fn_ptr || !create)
      return E_NOINTERFACE;

   wsi_d3d11_temp<IDXGIFactory4> factory;
   HRESULT hr = factory_fn_ptr(0, IID_PPV_ARGS(&factory.p));
   if (FAILED(hr))
      return hr;

   const uint64_t expected = chain->wsi->dxgi.d3d11_luid;
   LUID luid;
   static_assert(sizeof(luid) == sizeof(expected), "LUID");
   memcpy(&luid, &expected, sizeof(luid));
   wsi_d3d11_temp<IDXGIAdapter1> adapter;
   hr = factory.p->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter.p));
   if (FAILED(hr))
      return hr;
   DXGI_ADAPTER_DESC1 desc = {};
   hr = adapter.p->GetDesc1(&desc);
   if (FAILED(hr) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
       memcmp(&desc.AdapterLuid, &luid, sizeof(luid)))
      return DXGI_ERROR_UNSUPPORTED;

   wsi_d3d11_temp<ID3D11Device> device;
   wsi_d3d11_temp<ID3D11DeviceContext> context;
   const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
   hr = create(adapter.p, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
               levels, ARRAY_SIZE(levels), D3D11_SDK_VERSION, &device.p, nullptr, &context.p);
   if (FAILED(hr))
      return hr;

   wsi_d3d11_temp<IDXGIDevice> actual;
   wsi_d3d11_temp<IDXGIAdapter> actual_adapter;
   DXGI_ADAPTER_DESC actual_desc = {};
   if (FAILED(device.p->QueryInterface(IID_PPV_ARGS(&actual.p))) ||
       FAILED(actual.p->GetAdapter(&actual_adapter.p)) ||
       FAILED(actual_adapter.p->GetDesc(&actual_desc)) ||
       memcmp(&actual_desc.AdapterLuid, &luid, sizeof(luid)) ||
       FAILED(device.p->QueryInterface(IID_PPV_ARGS(&d.device))) ||
       FAILED(context.p->QueryInterface(IID_PPV_ARGS(&d.context))))
      return DXGI_ERROR_UNSUPPORTED;

   d.format = wsi_d3d11_format(ci->imageFormat);
   DXGI_SWAP_CHAIN_DESC1 sc = {};
   sc.Width = ci->imageExtent.width;
   sc.Height = ci->imageExtent.height;
   sc.Format = d.format;
   sc.SampleDesc.Count = 1;
   sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
   sc.BufferCount = ci->minImageCount;
   sc.Scaling = DXGI_SCALING_STRETCH;
   sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
   sc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

   wsi_d3d11_temp<IDXGISwapChain1> swapchain;
   hr = factory.p->CreateSwapChainForComposition(device.p, &sc, nullptr, &swapchain.p);
   if (FAILED(hr))
      return hr;
   hr = swapchain.p->QueryInterface(IID_PPV_ARGS(&chain->dxgi));
   if (FAILED(hr))
      return hr;
   /* Validate the back buffer before the first Vulkan submit. */
   wsi_d3d11_temp<ID3D11Texture2D> back;
   hr = chain->dxgi->GetBuffer(0, IID_PPV_ARGS(&back.p));
   if (FAILED(hr))
      return hr;
   D3D11_TEXTURE2D_DESC back_desc = {};
   back.p->GetDesc(&back_desc);
   return wsi_d3d11_back_matches(chain, back_desc) ? S_OK : DXGI_ERROR_UNSUPPORTED;
}

static void
wsi_d3d11_finish(wsi_win32_swapchain *chain)
{
   auto &d = chain->d3d11;
   wsi_d3d11_release(d.context);
   wsi_d3d11_release(d.device);
   if (d.d3d_module)
      FreeLibrary(d.d3d_module);
   if (d.dxgi_module)
      FreeLibrary(d.dxgi_module);
}

static VkResult
wsi_d3d11_import_fence(wsi_win32_swapchain *chain, wsi_win32_image *image)
{
   const auto *wsi = chain->base.wsi;
   const VkDevice device = chain->base.device;
   auto &sem = image->base.blit.d3d11_fence;

   VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
   type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
   VkSemaphoreCreateInfo ci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   ci.pNext = &type;
   VkResult result = wsi->CreateSemaphore(device, &ci, &chain->base.alloc, &sem);
   if (result != VK_SUCCESS)
      return result;

   HRESULT hr = chain->d3d11.device->CreateFence(0, D3D11_FENCE_FLAG_SHARED,
                                                 IID_PPV_ARGS(&image->dxgi.fence));
   if (FAILED(hr))
      return VK_ERROR_FEATURE_NOT_PRESENT;
   HANDLE handle = nullptr;
   hr = image->dxgi.fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle);
   if (FAILED(hr) || !handle)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   /* D3D11 and D3D12 expose the same shared monitored fence handle.
    * The permanent import takes its own reference to the payload. */
   VkImportSemaphoreWin32HandleInfoKHR import = {
      VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR
   };
   import.semaphore = sem;
   import.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
   import.handle = handle;
   result = chain->wsi->dxgi.import_fence(device, &import);
   CloseHandle(handle);
   return result;
}

static VkResult
wsi_d3d11_create_image(wsi_win32_swapchain *chain, const wsi_image_info *info,
                       wsi_win32_image *image)
{
   const auto *wsi = chain->base.wsi;
   const auto *allocator = &chain->base.alloc;
   const VkDevice device = chain->base.device;
   auto &dst = image->base.blit;

   D3D11_TEXTURE2D_DESC td = {};
   td.Width = chain->extent.width;
   td.Height = chain->extent.height;
   td.Format = chain->d3d11.format;
   td.ArraySize = td.MipLevels = td.SampleDesc.Count = 1;
   td.Usage = D3D11_USAGE_DEFAULT;
   td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
   td.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
   HRESULT hr = chain->d3d11.device->CreateTexture2D(&td, nullptr, &image->dxgi.texture);
   if (FAILED(hr))
      return VK_ERROR_INITIALIZATION_FAILED;

   wsi_d3d11_temp<IDXGIResource> resource;
   HANDLE shared = nullptr;
   if (FAILED(image->dxgi.texture->QueryInterface(IID_PPV_ARGS(&resource.p))) ||
       FAILED(resource.p->GetSharedHandle(&shared)) || !shared)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   wsi_win32_shared_texture texture = {};
   texture.base.version = WSI_WIN32_MEMORY_SHARED_TEXTURE_VERSION;
   texture.base.adapter_luid = chain->wsi->dxgi.d3d11_luid;
   texture.global_share = (uint32_t)(uintptr_t)shared;
   texture.dxgi_format = td.Format;
   texture.width = td.Width;
   texture.height = td.Height;
   texture.pitch = (td.Width * 4u + 127u) & ~127u;
   texture.base.size =
      ((uint64_t)texture.pitch * ((td.Height + 3u) & ~3u) + 4095u) & ~UINT64_C(4095);

   /* The stored UNORM bytes are identical to the sRGB encoding. Copy
    * the bytes directly; neither device should apply a color transform. */
   wsi_image_create_info layout = {};
   layout.sType = VK_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA;
   layout.win32_row_pitch = texture.pitch;
   VkImageCreateInfo create = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
   create.pNext = &layout;
   create.imageType = VK_IMAGE_TYPE_2D;
   create.format = td.Format == DXGI_FORMAT_R8G8B8A8_UNORM ?
      VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
   create.extent = {td.Width, td.Height, 1};
   create.mipLevels = create.arrayLayers = 1;
   create.samples = VK_SAMPLE_COUNT_1_BIT;
   create.tiling = VK_IMAGE_TILING_LINEAR;
   create.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   create.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
   create.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
   VkResult result = wsi->CreateImage(device, &create, allocator, &dst.image);
   if (result != VK_SUCCESS)
      return result;

   const VkImageSubresource sub = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0};
   VkSubresourceLayout linear = {};
   wsi->GetImageSubresourceLayout(device, dst.image, &sub, &linear);
   VkMemoryRequirements req = {};
   wsi->GetImageMemoryRequirements(device, dst.image, &req);
   if (linear.offset || linear.rowPitch != texture.pitch || !req.size ||
       req.size > texture.base.size || !req.memoryTypeBits)
      return VK_ERROR_FORMAT_NOT_SUPPORTED;

   bool imported = false;
   wsi_memory_allocate_info shared_info = {};
   shared_info.sType = VK_STRUCTURE_TYPE_WSI_MEMORY_ALLOCATE_INFO_MESA;
   shared_info.win32_memory = &texture.base;
   shared_info.win32_imported = &imported;
   VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
   VkMemoryDedicatedAllocateInfo dedicated = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
   dedicated.image = dst.image;
   dedicated.pNext = &shared_info;
   alloc.pNext = &dedicated;
   alloc.allocationSize = req.size;
   alloc.memoryTypeIndex = info->select_blit_dst_memory_type(wsi, req.memoryTypeBits);
   result = wsi->AllocateMemory(device, &alloc, allocator, &dst.memory);
   if (result != VK_SUCCESS)
      return result;
   if (!imported)
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;
   result = wsi->BindImageMemory(device, dst.image, dst.memory, 0);
   if (result != VK_SUCCESS)
      return result;

   /* wsi_create_image allocates and binds eagerly, even for
    * DEFERRED_MEMORY_ALLOCATION. Complete the import before publishing
    * base.memory. On any failure wsi_win32_image_init unwinds the slot. */
   result = wsi_d3d11_import_fence(chain, image);
   if (result != VK_SUCCESS)
      return result;

   dedicated.pNext = nullptr;
   dedicated.image = image->base.image;
   wsi->GetImageMemoryRequirements(device, image->base.image, &req);
   alloc.allocationSize = req.size;
   alloc.memoryTypeIndex = info->select_image_memory_type(wsi, req.memoryTypeBits);
   return wsi->AllocateMemory(device, &alloc, allocator, &image->base.memory);
}

static void
wsi_d3d11_finish_image(wsi_win32_swapchain *chain, wsi_win32_image *image)
{
   auto &sem = image->base.blit.d3d11_fence;
   if (sem != VK_NULL_HANDLE) {
      chain->base.wsi->DestroySemaphore(chain->base.device, sem, &chain->base.alloc);
      sem = VK_NULL_HANDLE;
   }
   wsi_d3d11_release(image->dxgi.fence);
   wsi_d3d11_release(image->dxgi.texture);
}

/* Teardown is the only point where the host waits on D3D11. An opened
 * alias and the D3D runtime each own an independent reference. Never wait
 * for a release that was not submitted, nor fabricate one on removal. */
static void
wsi_d3d11_drain(wsi_win32_swapchain *chain)
{
   /* QueuePresent runs after the Vulkan submission. Even when GetBuffer,
    * Wait or Signal failed, that submission can still be using this image.
    * Only QUEUED slots have a live submitted fence. Reacquiring a slot
    * already waited for its fence, which may be reset before a failed
    * submission and must not be waited on in that case. */
   VkFence submitted[WSI_D3D11_MAX_IMAGES];
   uint32_t count = 0;
   for (uint32_t i = 0; i < chain->base.image_count; i++) {
      if (chain->images[i].state == WSI_IMAGE_QUEUED)
         submitted[count++] = chain->base.fences[i];
   }
   if (count) {
      VkResult result;
      do {
         result = chain->base.wsi->WaitForFences(chain->base.device, count,
                                                  submitted, true, UINT64_MAX);
      } while (result == VK_TIMEOUT);
      if (result != VK_SUCCESS)
         wsi_d3d11_report(chain, "drain-copy", result);
   }

   VkSemaphore fences[WSI_D3D11_MAX_IMAGES];
   uint64_t values[WSI_D3D11_MAX_IMAGES];
   VkSemaphoreWaitInfo wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
   wait.pSemaphores = fences;
   wait.pValues = values;
   for (uint32_t i = 0; i < chain->base.image_count; i++) {
      const auto &slot = chain->images[i].base.blit;
      if (slot.d3d11_release) {
         fences[wait.semaphoreCount] = slot.d3d11_fence;
         values[wait.semaphoreCount++] = slot.d3d11_release;
      }
   }
   if (wait.semaphoreCount) {
      const VkResult result =
         chain->base.wsi->WaitSemaphores(chain->base.device, &wait, UINT64_C(2000000000));
      if (result != VK_SUCCESS)
         wsi_d3d11_report(chain, "drain", result);
   }
}

/* Vulkan's images are unrelated to the DXGI rotation index. A queued
 * slot becomes available to the application after its Vulkan copy. The
 * private texture has its own GPU wait before the next copy into it. */
static VkResult
wsi_d3d11_acquire(wsi_win32_swapchain *chain, uint64_t timeout, uint32_t *index)
{
   const auto *wsi = chain->base.wsi;
   const uint64_t start = os_time_get_nano();
   mtx_lock(&chain->acquire_mutex);
   const auto finish = [&](VkResult result) {
      mtx_unlock(&chain->acquire_mutex);
      return result;
   };
   for (;;) {
      if (chain->status != VK_SUCCESS)
         return finish(chain->status);
      VkFence pending = VK_NULL_HANDLE;
      uint64_t oldest = UINT64_MAX;
      for (uint32_t n = 0; n < chain->base.image_count; n++) {
         const uint32_t i = (chain->d3d11.cursor + n) % chain->base.image_count;
         auto &image = chain->images[i];
         if (image.state == WSI_IMAGE_DRAWING)
            continue;
         if (image.state == WSI_IMAGE_QUEUED) {
            const VkFence fence = chain->base.fences[i];
            const VkResult status = wsi->GetFenceStatus(chain->base.device, fence);
            if (status == VK_NOT_READY) {
               /* Acquisition order can differ from submission order. */
               if (!pending || image.base.present_serial < oldest) {
                  pending = fence;
                  oldest = image.base.present_serial;
               }
               continue;
            }
            if (status != VK_SUCCESS)
               return finish(status);
         }
         chain->d3d11.cursor = (i + 1) % chain->base.image_count;
         *index = i;
         image.state = WSI_IMAGE_DRAWING;
         return finish(VK_SUCCESS);
      }
      if (!timeout)
         return finish(VK_NOT_READY);
      const uint64_t now = os_time_get_nano();
      bool last;
      const uint64_t ns = wsi_d3d11_wait_ns(timeout, now - start, &last);
      if (!ns)
         return finish(VK_TIMEOUT);
      if (pending) {
         /* NVK's Win32 sync has no native wait-any. Block on the oldest
          * submitted copy in this FIFO, then rescan. A competing acquire
          * must not recycle this fence during the wait. */
         const VkResult result = wsi->WaitForFences(chain->base.device, 1,
                                                     &pending, false, ns);
         if (result == VK_TIMEOUT && (!last || ns == UINT64_MAX))
            continue;
         if (result != VK_SUCCESS)
            return finish(result);
      } else {
         int ret;
         if (ns == UINT64_MAX) {
            ret = u_cnd_monotonic_wait(&chain->acquire_cond, &chain->acquire_mutex);
         } else {
            struct timespec deadline;
            /* The Win32 condition helper rounds down to milliseconds. */
            timespec_from_nsec(&deadline, now + ns + 999999);
            ret = u_cnd_monotonic_timedwait(&chain->acquire_cond,
                                             &chain->acquire_mutex, &deadline);
         }
         if (ret == thrd_timedout && !last)
            continue;
         if (ret != thrd_success)
            return finish(ret == thrd_timedout ? VK_TIMEOUT : VK_ERROR_OUT_OF_DATE_KHR);
      }
   }
}

static HRESULT
wsi_d3d11_present_frame(wsi_win32_swapchain *chain, wsi_win32_image *image,
                        bool *replaced)
{
   auto *surface = chain->surface;
   {
      wsi_visual_guard guard(surface);
      *replaced = !wsi_d3d11_can_show(&surface->visual_order, chain->visual_generation);
      if (*replaced)
         return S_OK;
   }
   auto &d = chain->d3d11;
   auto &released = image->base.blit.d3d11_release;
   uint64_t ready, next;
   if (!wsi_d3d11_next_values(released, &ready, &next))
      return DXGI_ERROR_INVALID_CALL;

   /* D3D11 rotates the identities for us after Present1. Always retrieve
    * logical buffer zero, independent of the Vulkan image selected. */
   wsi_d3d11_temp<ID3D11Texture2D> back;
   HRESULT hr = chain->dxgi->GetBuffer(0, IID_PPV_ARGS(&back.p));
   if (FAILED(hr))
      return hr;
   D3D11_TEXTURE2D_DESC desc = {};
   back.p->GetDesc(&desc);
   if (!wsi_d3d11_back_matches(chain, desc))
      return DXGI_ERROR_INVALID_CALL;

   hr = d.context->Wait(image->dxgi.fence, ready);
   if (FAILED(hr))
      return hr;
   d.context->CopyResource(back.p, image->dxgi.texture);
   hr = d.context->Signal(image->dxgi.fence, next);
   /* A failed signal does not cancel the copy already recorded. */
   d.context->Flush();
   if (FAILED(hr))
      return hr;
   released = next;
   wsi_d3d11_release(back.p);

   /* The whole back buffer was replaced, even for incremental present. */
   DXGI_PRESENT_PARAMETERS params = {};
   hr = chain->dxgi->Present1(1, 0, &params);
   if (FAILED(hr))
      return hr;
   /* A concurrent replacement may have presented during Present1. */
   wsi_visual_guard guard(surface);
   *replaced = !wsi_d3d11_can_show(&surface->visual_order, chain->visual_generation);
   if (*replaced)
      return S_OK;
   hr = wsi_d3d11_set_content_locked(surface, chain);
   if (SUCCEEDED(hr)) {
      surface->visual_order.visible = chain->visual_generation;
      d.presents++;
   }
   return hr;
}

static VkResult
wsi_d3d11_queue_present(wsi_win32_swapchain *chain, wsi_win32_image *image)
{
   /* A submitted frame cannot be replayed via the CPU on any error. */
   bool replaced = false;
   const HRESULT hr = wsi_d3d11_present_frame(chain, image, &replaced);
   VkResult result = replaced ? VK_ERROR_OUT_OF_DATE_KHR : VK_SUCCESS;
   if (FAILED(hr)) {
      result = (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
                hr == DXGI_ERROR_DEVICE_HUNG ||
                FAILED(chain->d3d11.device->GetDeviceRemovedReason())) ?
               VK_ERROR_DEVICE_LOST : VK_ERROR_OUT_OF_DATE_KHR;
   }
   if (result == VK_ERROR_OUT_OF_DATE_KHR && !replaced) {
      wsi_visual_guard guard(chain->surface);
      if (wsi_d3d11_can_show(&chain->surface->visual_order, chain->visual_generation))
         chain->surface->d3d11_failed = true;
   }
   wsi_d3d11_report(chain, replaced ? "replaced" : FAILED(hr) ? "failed" : "present", hr);
   mtx_lock(&chain->acquire_mutex);
   if (chain->status == VK_SUCCESS)
      chain->status = result;
   image->state = WSI_IMAGE_QUEUED;
   u_cnd_monotonic_broadcast(&chain->acquire_cond);
   result = chain->status;
   mtx_unlock(&chain->acquire_mutex);
   return result;
}

#endif
