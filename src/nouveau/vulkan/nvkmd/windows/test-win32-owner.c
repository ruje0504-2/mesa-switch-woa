/* SPDX-License-Identifier: MIT */
/* The production memory owner implementation, with KMT transport substitutes.
 * No adapter, Vulkan device or GPU is created by this control. */
#include "nvkmd_windows.c"
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static struct {
   unsigned refs, aliases, opens, closes, maps, frees;
   unsigned failure;
   bool fail_close, fail_device;
} seen;
static char backing[8192];

#define OWNER_CEILING (UINT64_C(1784) << 20)
LONG tg_kmt_open_device(struct tg_kmt_device *dev, const struct tg_gpu_adapter_info *info)
{
   /* The device counter is the KMD's ordinary ceiling, not the base 512 MiB. */
   CHECK(info->luid_low == 0x55 && info->memory_budget_bytes == OWNER_CEILING);
   *dev = (struct tg_kmt_device){.handle = 2, .adapter = 1, .paging_queue = 3};
   InitializeSRWLock(&dev->memory_lock); return 0;
}
LONG tg_kmt_close_device(struct tg_kmt_device *dev)
{
   CHECK(dev->handle == 2);
   if (seen.fail_device) return TG_KMT_DEVICE_REMOVED;
   seen.aliases = 0; *dev = (struct tg_kmt_device){0}; return 0;
}
LONG tg_kmt_open_runtime_alias(struct tg_kmt_device *dev, uint32_t resource,
                              uint64_t bytes, struct tg_kmt_runtime_alias *alias)
{
   CHECK(dev->handle == 2 && resource == 90 && bytes == sizeof(backing) && !seen.aliases);
   ++seen.opens;
   *alias = (struct tg_kmt_runtime_alias){2, 101, 201}; ++seen.aliases;
   return seen.failure == 1 ? TG_KMT_DEVICE_REMOVED : 0;
}
static bool texture_mode;
LONG tg_kmt_open_texture(struct tg_kmt_device *dev, uint32_t share, uint32_t format,
                         uint32_t width, uint32_t height, uint32_t pitch, uint64_t bytes,
                         struct tg_kmt_runtime_alias *alias)
{
   CHECK(texture_mode && share == 11 && format == 87 && width == 33 && height == 29 && pitch == 256);
   return tg_kmt_open_runtime_alias(dev, 90, bytes, alias);
}
LONG tg_kmt_close_runtime_alias(const struct tg_kmt_device *dev, struct tg_kmt_runtime_alias *alias)
{
   if (!alias->resource && !alias->allocation) return 0;
   CHECK(dev->handle == 2 && alias->device == 2 && alias->resource == 101 && alias->allocation == 201);
   ++seen.closes;
   if (seen.fail_close) return TG_KMT_DEVICE_REMOVED;
   CHECK(seen.aliases); --seen.aliases; *alias = (struct tg_kmt_runtime_alias){0}; return 0;
}
LONG tg_kmt_reserve(const struct tg_kmt_device *dev, uint64_t size, uint64_t alignment,
                    uint64_t fixed, struct tg_kmt_va *va)
{
   CHECK(dev->handle == 2 && size == sizeof(backing) && alignment == 4096 && !fixed);
   if (seen.failure == 2) return TG_KMT_NO_MEMORY;
   *va = (struct tg_kmt_va){0x100000, size, 0x100000, size}; return 0;
}
LONG tg_kmt_free_va(const struct tg_kmt_device *dev, struct tg_kmt_va *va)
{
   CHECK(texture_mode && dev->handle == 2 && va->address == 0x100000 && seen.aliases);
   ++seen.frees;
   return 0;
}
#define UNEXPECTED() do { CHECK(false); return TG_KMT_INVALID_PARAMETER; } while (0)
LONG tg_kmt_free(struct tg_kmt_device *d, struct tg_kmt_allocation *a) { UNEXPECTED(); }
LONG tg_kmt_lock(const struct tg_kmt_device *d, const struct tg_kmt_allocation *a, void **p) { UNEXPECTED(); }
LONG tg_kmt_unlock(const struct tg_kmt_device *d, const struct tg_kmt_allocation *a) { UNEXPECTED(); }
LONG tg_kmt_allocate(struct tg_kmt_device *d, uint64_t s, bool c, struct tg_kmt_allocation *a) { UNEXPECTED(); }
LONG tg_kmt_allocate_shared(struct tg_kmt_device *d, uint64_t s, bool c, struct tg_kmt_allocation *a) { UNEXPECTED(); }
static LONG cached_status;
static unsigned cached_calls;
LONG tg_kmt_allocate_cached(struct tg_kmt_device *d, uint64_t s, struct tg_kmt_allocation *a)
{
   CHECK(d->handle == 2 && s == sizeof(backing) && cached_status < 0);
   *a = (struct tg_kmt_allocation){0}; ++cached_calls; return cached_status;
}
LONG tg_kmt_invalidate_cache(const struct tg_kmt_device *d, const struct tg_kmt_allocation *a,
                             uint64_t o, uint64_t s) { UNEXPECTED(); }
LONG tg_kmt_import_memory(struct tg_kmt_device *d, HANDLE h, struct tg_kmt_allocation *a) { UNEXPECTED(); }
LONG tg_kmt_export_memory(const struct tg_kmt_allocation *a, HANDLE *h) { UNEXPECTED(); }
LONG tg_kmt_export_memory_win32(const struct tg_kmt_allocation *a, const SECURITY_ATTRIBUTES *s,
                               DWORD access, LPCWSTR name, HANDLE *h) { UNEXPECTED(); }
LONG tg_kmt_map(const struct tg_kmt_device *d, const struct tg_kmt_va *v, uint64_t vo,
                const struct tg_kmt_allocation *a, uint64_t o, uint64_t s, uint8_t k, bool r)
{
   CHECK(texture_mode && d->handle == 2 && v->address == 0x100000 && !vo &&
         a->handle == 201 && !o && s == sizeof(backing) && !k && !r);
   ++seen.maps;
   return seen.failure == 3 ? TG_KMT_NO_MEMORY : 0;
}
LONG tg_kmt_query_video_memory(const struct tg_gpu_adapter_info *adapter,
                               struct tg_kmt_video_memory groups[TG_KMT_MEMORY_GROUPS])
{ UNEXPECTED(); }
LONG tg_kmt_query_memory(const struct tg_gpu_adapter_info *adapter,
                         struct tg_gpu_memory_info *memory)
{ UNEXPECTED(); }
LONG tg_gpu_kmt_scan_system(struct tg_kmt_scan *scan) { UNEXPECTED(); }
VkResult nvkmd_windows_create_ctx(struct nvkmd_dev *dev, struct vk_object_base *log,
                                 enum nvkmd_engines engines, struct nvkmd_ctx **out)
{
   CHECK(false); return VK_ERROR_FEATURE_NOT_PRESENT;
}
static void retain(void *context) { CHECK(context == &seen.refs); ++seen.refs; }
static void release(void *context)
{
   CHECK(context == &seen.refs && seen.refs);
   if (seen.refs == 1) CHECK(!seen.aliases);
   --seen.refs;
}
static VkResult map_gpu(void *context, uint64_t address, uint64_t offset, uint64_t bytes,
                        uint8_t kind, bool read_only, uint64_t reserved, uint64_t reserved_bytes)
{
   CHECK(context == &seen.refs && address == 0x100000 && !offset && bytes == sizeof(backing) &&
         kind == 0xfe && !read_only && reserved == address && reserved_bytes == bytes);
   ++seen.maps; return seen.failure == 3 ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}
static VkResult free_gpu(void *context, uint64_t address, uint64_t bytes)
{
   CHECK(context == &seen.refs && address == 0x100000 && bytes == sizeof(backing)); ++seen.frees;
   return VK_SUCCESS;
}
static VkResult map_cpu(void *context, void **cpu) { CHECK(context == &seen.refs); *cpu = backing; return VK_SUCCESS; }
static void unmap_cpu(void *context) { CHECK(context == &seen.refs); }

int main(void)
{
   struct nvkmd_windows_pdev pdev = {.adapter.luid_low = 0x55,
                                     .adapter.memory_budget_bytes = UINT64_C(512) << 20,
                                     .memory_ceiling = OWNER_CEILING, .memory_trailer = true};
   for (unsigned mode = 0; mode < 8; ++mode) {
      CHECK(!seen.refs && !seen.aliases); memset(&seen, 0, sizeof(seen));
      struct nvkmd_dev *base = NULL;
      CHECK(win_create_device(&pdev.base, NULL, &base) == VK_SUCCESS);
      struct nvkmd_windows_dev *dev = nvkmd_windows_dev(base);
      struct wsi_win32_memory owner = {
         .version = mode ? WSI_WIN32_MEMORY_DISPLAYABLE_VERSION : WSI_WIN32_MEMORY_VERSION,
         .allocation = 60, .adapter_luid = 0x55, .size = sizeof(backing),
         .context = &seen.refs, .retain = retain, .release = release,
         .map_gpu = map_gpu, .free_gpu = free_gpu, .map_cpu = map_cpu, .unmap_cpu = unmap_cpu,
         .kernel_resource = 90,
      };
      seen.failure = mode >= 2 && mode <= 4 ? mode - 1 : 0;
      if (mode == 5) owner.kernel_resource = 0;
      struct nvkmd_mem *memory = NULL;
      VkResult result = nvkmd_dev_import_wsi_win32_memory(base, NULL, &owner, sizeof(backing),
                                                        4096, 0xfe, NVKMD_MEM_CAN_MAP, &memory);
      if (mode >= 2 && mode <= 5) {
         CHECK(result != VK_SUCCESS && !memory && !seen.refs && !seen.aliases);
         if (mode == 5) CHECK(!seen.opens);
      } else {
         CHECK(result == VK_SUCCESS && memory && seen.refs == 2);
         CHECK(nvkmd_windows_written_allocation(memory) == (mode ? 201u : 0u));
         void *cpu = NULL;
         CHECK(nvkmd_mem_map(memory, NULL, NVKMD_MEM_MAP_RD, NULL, &cpu) == VK_SUCCESS && cpu == backing);
         nvkmd_mem_unmap(memory, 0);
         seen.fail_close = mode >= 6;
         nvkmd_mem_unref(memory);
         if (mode >= 6) {
            CHECK(seen.refs == 1 && seen.aliases == 1 && dev->pending_aliases);
            seen.fail_device = mode == 7;
            if (seen.fail_device) {
               win_destroy_device(base);
               CHECK(seen.refs == 1 && dev->kmt.handle == 2 && dev->pending_aliases);
               seen.fail_device = false;
            }
            /* With close still failing, successful device teardown releases
             * the remaining kernel aliases before the retained source owner. */
         } else CHECK(!seen.refs && !seen.aliases);
      }
      win_destroy_device(base);
      CHECK(!seen.refs && !seen.aliases);
   }
   texture_mode = true;
   for (unsigned mode = 0; mode < 9; ++mode) {
      memset(&seen, 0, sizeof(seen));
      struct nvkmd_dev *base = NULL;
      CHECK(win_create_device(&pdev.base, NULL, &base) == VK_SUCCESS);
      struct nvkmd_windows_dev *dev = nvkmd_windows_dev(base);
      struct wsi_win32_shared_texture texture = {
         .base = {.version = WSI_WIN32_MEMORY_SHARED_TEXTURE_VERSION,
                  .adapter_luid = 0x55, .size = sizeof(backing)},
         .global_share = 11, .dxgi_format = 87, .width = 33, .height = 29, .pitch = 256,
      };
      seen.failure = mode;
      if (mode == 4) texture.base.adapter_luid++;
      if (mode == 5) texture.base.size--;
      if (mode == 6) dev->runtime.version = WSI_WIN32_RUNTIME_VERSION;
      struct nvkmd_mem *memory = NULL;
      VkResult result = nvkmd_dev_import_wsi_win32_memory(base, NULL, &texture.base,
         sizeof(backing), 4096, mode == 7 ? 0xfe : 0, NVKMD_MEM_CAN_MAP, &memory);
      if (mode == 0 || mode == 8) {
         CHECK(result == VK_SUCCESS && memory && seen.maps == 1 && seen.aliases == 1);
         seen.fail_close = mode == 8;
         nvkmd_mem_unref(memory);
         CHECK(seen.frees == 1 && !!dev->pending_aliases == seen.fail_close);
         seen.fail_close = false;
      } else {
         CHECK(result != VK_SUCCESS && !memory && !seen.aliases);
         CHECK(seen.opens == (mode < 4));
         CHECK(seen.frees == (mode == 3));
      }
      dev->runtime.version = 0;
      win_destroy_device(base);
      CHECK(!seen.refs && !seen.aliases);
   }
   texture_mode = false;
   puts("PASS: shared D3D11 texture uses the local KMT alias, VA and deferred close");
   /* Runtime-owned submission must use the original allocation, without
    * calling ShareObjects or reopening an NT resource on the allocator. */
   for (unsigned mode = 0; mode < 4; ++mode) {
      memset(&seen, 0, sizeof(seen));
      struct nvkmd_dev *base = NULL;
      CHECK(win_create_device(&pdev.base, NULL, &base) == VK_SUCCESS);
      struct nvkmd_windows_dev *dev = nvkmd_windows_dev(base);
      dev->runtime.version = mode == 1 ? 0 : WSI_WIN32_RUNTIME_VERSION;
      dev->runtime.device_cookie = &seen;
      struct wsi_win32_memory owner = {
         .version = WSI_WIN32_MEMORY_RUNTIME_VERSION,
         .allocation = 60, .adapter_luid = 0x55, .size = sizeof(backing),
         .context = &seen.refs, .retain = retain, .release = release,
         .map_gpu = map_gpu, .free_gpu = free_gpu, .map_cpu = map_cpu, .unmap_cpu = unmap_cpu,
         .runtime_device = mode == 2 ? (void *)&pdev : (void *)&seen,
      };
      if (mode == 3) owner.kernel_resource = 90;
      struct nvkmd_mem *memory = NULL;
      VkResult result = nvkmd_dev_import_wsi_win32_memory(base, NULL, &owner, sizeof(backing),
                                                        4096, 0xfe, NVKMD_MEM_CAN_MAP, &memory);
      if (mode) CHECK(result == VK_ERROR_INVALID_EXTERNAL_HANDLE && !memory && !seen.refs);
      else {
         CHECK(result == VK_SUCCESS && nvkmd_windows_written_allocation(memory) == 60);
         CHECK(seen.refs == 2 && seen.maps == 1);
         nvkmd_mem_unref(memory);
      }
      CHECK(!seen.opens && !seen.aliases && !seen.refs);
      win_destroy_device(base);
   }
   /* Memory which the processor caches is mapped, private and never coherent:
    * anything else does not reach the kernel, and neither falls back to it. */
   {
      static const uint32_t others[] = {0, NVKMD_MEM_VRAM, NVKMD_MEM_CAN_MAP | NVKMD_MEM_VRAM,
         NVKMD_MEM_CAN_MAP | NVKMD_MEM_SHARED, NVKMD_MEM_CAN_MAP | NVKMD_MEM_COHERENT};
      static const struct { LONG status; VkResult result; } refusals[] = {
         {TG_KMT_NOT_SUPPORTED, VK_ERROR_UNKNOWN},
         {TG_KMT_INVALID_PARAMETER, VK_ERROR_UNKNOWN},
         {TG_KMT_NO_MEMORY, VK_ERROR_OUT_OF_HOST_MEMORY},
         {TG_KMT_NO_VIDEO_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY},
         {TG_KMT_DEVICE_REMOVED, VK_ERROR_DEVICE_LOST},
      };
      memset(&seen, 0, sizeof(seen));
      struct nvkmd_dev *base = NULL;
      CHECK(win_create_device(&pdev.base, NULL, &base) == VK_SUCCESS);
      struct nvkmd_mem *memory = NULL;
      for (unsigned i = 0; i < ARRAY_SIZE(others); ++i)
         CHECK(win_alloc_tiled_mem(base, NULL, sizeof(backing), 4096, 0, 0,
                                   NVKMD_MEM_CPU_CACHED | others[i], &memory) ==
               VK_ERROR_FEATURE_NOT_PRESENT && !memory && !cached_calls);
      for (unsigned i = 0; i < ARRAY_SIZE(refusals); ++i) {
         cached_status = refusals[i].status;
         CHECK(win_alloc_tiled_mem(base, NULL, sizeof(backing), 4096, 0, 0,
                                   NVKMD_MEM_CPU_CACHED | NVKMD_MEM_CAN_MAP, &memory) ==
               refusals[i].result && !memory && cached_calls == i + 1);
      }
      win_destroy_device(base);
   }
   puts("PASS: production NVK owner import v1/v2, alias acknowledgement, mapping failures, retained failed cleanup and device teardown (KMT mocked, no GPU)");
   puts("PASS: runtime owner v3 uses same-device allocation without NT export; absent/foreign transport and mixed ownership rejected (CPU control)");
   puts("PASS: cached memory only mapped, private and non-coherent; refusals of the kernel passed on (KMT mocked)");
   return 0;
}
