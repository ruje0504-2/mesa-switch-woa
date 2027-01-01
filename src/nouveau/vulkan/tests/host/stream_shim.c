/* SPDX-License-Identifier: MIT
 *
 * DRM shim for checking the command streams of the real NVK driver.
 *
 * Behaves like nouveau_noop.c but identifies as the Tegra X1, follows VM_BIND
 * so GPU addresses can be read back, and hands every EXEC to a callback in
 * the test process.  Nothing here is part of a product build.
 */
#define drm_shim_driver_init nouveau_noop_driver_init
#include "nouveau/drm-shim/nouveau_noop.c"
#undef drm_shim_driver_init

#include "stream_shim.h"

#include <sys/mman.h>

void drm_shim_driver_init(void);

struct mapping {
   uint64_t va, end;
   uint8_t *cpu;
};

static struct {
   mtx_t lock;
   struct mapping *maps;
   uint32_t count, capacity;
   nvk_stream_exec_fn exec;
   void *data;
   uint32_t failure;
} stream;

static uint32_t
lower_bound(uint64_t va)
{
   uint32_t lo = 0, hi = stream.count;
   while (lo < hi) {
      const uint32_t mid = (lo + hi) / 2;
      if (stream.maps[mid].end <= va)
         lo = mid + 1;
      else
         hi = mid;
   }
   return lo;
}

static void
insert_map(uint64_t va, uint64_t end, uint8_t *cpu)
{
   if (stream.count == stream.capacity) {
      stream.capacity = stream.capacity ? stream.capacity * 2 : 256;
      stream.maps = realloc(stream.maps, stream.capacity * sizeof(*stream.maps));
      if (!stream.maps)
         abort();
   }
   const uint32_t at = lower_bound(va);
   memmove(&stream.maps[at + 1], &stream.maps[at], (stream.count - at) * sizeof(*stream.maps));
   stream.maps[at] = (struct mapping) {va, end, cpu};
   stream.count++;
}

static void
remove_range(uint64_t va, uint64_t end)
{
   for (uint32_t i = lower_bound(va); i < stream.count && stream.maps[i].va < end;) {
      const struct mapping old = stream.maps[i];
      memmove(&stream.maps[i], &stream.maps[i + 1], (stream.count - i - 1) * sizeof(*stream.maps));
      stream.count--;
      if (old.va < va)
         insert_map(old.va, va, old.cpu);
      if (old.end > end)
         insert_map(end, old.end, old.cpu + (end - old.va));
      i = lower_bound(va);
      while (i < stream.count && stream.maps[i].end <= va)
         i++;
   }
}

static int
stream_ioctl_vm_bind(int fd, unsigned long request, void *arg)
{
   const struct drm_nouveau_vm_bind *bind = arg;
   const struct drm_nouveau_vm_bind_op *ops = (const void *)(uintptr_t)bind->op_ptr;
   struct shim_fd *shim_fd = drm_shim_fd_lookup(fd);

   mtx_lock(&stream.lock);
   for (uint32_t i = 0; i < bind->op_count; i++) {
      const uint64_t end = ops[i].addr + ops[i].range;
      remove_range(ops[i].addr, end);
      if (ops[i].op != DRM_NOUVEAU_VM_BIND_OP_MAP || (ops[i].flags & DRM_NOUVEAU_VM_BIND_SPARSE))
         continue;
      struct shim_bo *bo = drm_shim_bo_lookup(shim_fd, ops[i].handle);
      if (!bo || ops[i].bo_offset + ops[i].range > bo->size) {
         stream.failure++;
         if (bo)
            drm_shim_bo_put(bo);
         continue;
      }
      uint8_t *cpu = mmap(NULL, ops[i].range, PROT_READ | PROT_WRITE, MAP_SHARED,
                          shim_device.mem_fd, bo->mem_addr + ops[i].bo_offset);
      drm_shim_bo_put(bo);
      if (cpu == MAP_FAILED) {
         stream.failure++;
         continue;
      }
      insert_map(ops[i].addr, end, cpu);
   }
   mtx_unlock(&stream.lock);
   return 0;
}

static void *
map_locked(uint64_t va, uint64_t bytes)
{
   const uint32_t i = lower_bound(va);
   if (i == stream.count || stream.maps[i].va > va || bytes > stream.maps[i].end - va)
      return NULL;
   return stream.maps[i].cpu + (va - stream.maps[i].va);
}

PUBLIC void *
nvk_stream_map(uint64_t va, uint64_t bytes)
{
   mtx_lock(&stream.lock);
   void *cpu = map_locked(va, bytes);
   mtx_unlock(&stream.lock);
   return cpu;
}

PUBLIC bool
nvk_stream_mapped(uint64_t va, uint64_t end)
{
   bool mapped = va < end;
   mtx_lock(&stream.lock);
   while (mapped && va < end) {
      const uint32_t i = lower_bound(va);
      mapped = i < stream.count && stream.maps[i].va <= va;
      if (mapped)
         va = stream.maps[i].end;
   }
   mtx_unlock(&stream.lock);
   return mapped;
}

PUBLIC void
nvk_stream_bind(uint64_t va, uint64_t bytes, void *cpu)
{
   mtx_lock(&stream.lock);
   remove_range(va, va + bytes);
   if (cpu)
      insert_map(va, va + bytes, cpu);
   mtx_unlock(&stream.lock);
}

PUBLIC void
nvk_stream_set_exec(nvk_stream_exec_fn exec, void *data)
{
   mtx_lock(&stream.lock);
   stream.exec = exec;
   stream.data = data;
   mtx_unlock(&stream.lock);
}

PUBLIC uint32_t
nvk_stream_failures(void)
{
   return stream.failure;
}

static int
stream_ioctl_exec(int fd, unsigned long request, void *arg)
{
   const struct drm_nouveau_exec *exec = arg;
   const struct drm_nouveau_exec_push *pushes = (const void *)(uintptr_t)exec->push_ptr;
   if (!exec->push_count)
      return 0;

   struct nvk_stream_push *out = calloc(exec->push_count, sizeof(*out));
   if (!out)
      abort();
   mtx_lock(&stream.lock);
   for (uint32_t i = 0; i < exec->push_count; i++) {
      const uint32_t bytes = pushes[i].va_len;
      out[i] = (struct nvk_stream_push) {
         .va = pushes[i].va,
         .bytes = bytes,
         .no_prefetch = pushes[i].flags & DRM_NOUVEAU_EXEC_PUSH_NO_PREFETCH,
         .words = map_locked(pushes[i].va, bytes),
      };
      if (!out[i].words)
         stream.failure++;
   }
   nvk_stream_exec_fn fn = stream.exec;
   void *data = stream.data;
   mtx_unlock(&stream.lock);
   if (fn)
      fn(data, exec->channel, out, exec->push_count);
   free(out);
   return 0;
}

static int
stream_ioctl_nvif(int fd, unsigned long request, void *arg)
{
   int ret = nouveau_ioctl_nvif(fd, request, arg);
   struct {
      struct nvif_ioctl_v0 ioctl;
      struct nvif_ioctl_mthd_v0 mthd;
   } *mthd = arg;
   if (!ret && mthd->ioctl.type == NVIF_IOCTL_V0_MTHD && mthd->mthd.method == NV_DEVICE_V0_INFO) {
      struct nv_device_info_v0 *info = (void *)&mthd->mthd.data;
      info->platform = NV_DEVICE_INFO_V0_SOC;
      info->ram_size = info->ram_user = 0;
   }
   return ret;
}

/* The kernel's side on Windows cannot tell what ZCULL needs, and NVK then does
 * without. This is the same if the environment asks for it. */
static int
stream_ioctl_get_zcull_info(int fd, unsigned long request, void *arg)
{
   return getenv("NVK_STREAM_WITHOUT_ZCULL") ? -EINVAL : nouveau_ioctl_get_zcull_info(fd, request, arg);
}

static int
stream_ioctl_get_param(int fd, unsigned long request, void *arg)
{
   struct drm_nouveau_getparam *param = arg;
   if (param->param != NOUVEAU_GETPARAM_GRAPH_UNITS)
      return nouveau_ioctl_get_param(fd, request, arg);
   param->value = 2 << 8 | 1; /* TPCs and GPCs */
   return 0;
}

void
drm_shim_driver_init(void)
{
   mtx_init(&stream.lock, mtx_plain);
   nouveau_noop_driver_init();
   driver_ioctls[DRM_NOUVEAU_VM_BIND] = stream_ioctl_vm_bind;
   driver_ioctls[DRM_NOUVEAU_EXEC] = stream_ioctl_exec;
   driver_ioctls[DRM_NOUVEAU_NVIF] = stream_ioctl_nvif;
   driver_ioctls[DRM_NOUVEAU_GETPARAM] = stream_ioctl_get_param;
   driver_ioctls[DRM_NOUVEAU_GET_ZCULL_INFO] = stream_ioctl_get_zcull_info;
   if (!os_get_option("NOUVEAU_CHIPSET"))
      device_info.chip_id = 0x12b;
}
