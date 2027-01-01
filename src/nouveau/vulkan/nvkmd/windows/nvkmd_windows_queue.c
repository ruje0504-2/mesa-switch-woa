/* SPDX-License-Identifier: MIT */
#include "nvkmd_windows.h"
#include "exec_transport.h"
#include "native_payload.h"
#include "nvk_device.h"
#include "util/os_time.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "vk_log.h"
#include "vk_sync_binary.h"
#include "vk_semaphore.h"
#include "vk_common_entrypoints.h"
#include "vk_internal_exts.h"
#include "nvk_entrypoints.h"

struct windows_sync {
   struct vk_sync base;
   struct tg_kmt_fence fence;
   HANDLE export_handle;
   bool export_inherit;
   bool d3d12_fence; /* UINT64_MAX is removal only for this external contract. */
   struct wsi_win32_runtime_fence runtime_fence;
};

struct windows_ctx {
   struct nvkmd_ctx base;
   uint32_t context;
   struct tg_kmt_fence idle;
   uint64_t idle_value;
   void *runtime_context;
   struct wsi_win32_runtime_fence runtime_idle;
   /* Pushes which are submitted together, behind room for the header */
   uint8_t *payload;
};

static_assert(TG_GPU_INDIRECT_HEADER_BYTES == NVKMD_EXEC_HEADER_SIZE_B, "Space in front of pushes");

static const struct wsi_win32_runtime *
ctx_runtime(struct nvkmd_dev *dev)
{
   const struct wsi_win32_runtime *runtime = &nvkmd_windows_dev(dev)->runtime;
   return runtime->version ? runtime : NULL;
}

static const struct wsi_win32_runtime *
sync_runtime(struct vk_device *device)
{
   struct nvk_device *nvk = container_of(device, struct nvk_device, vk);
   return ctx_runtime(nvk->nvkmd);
}

static struct tg_kmt_device *
sync_device(struct vk_device *device)
{
   struct nvk_device *nvk = container_of(device, struct nvk_device, vk);
   return &nvkmd_windows_dev(nvk->nvkmd)->kmt;
}

static struct tg_kmt_fence *
sync_fence(struct vk_sync *sync)
{
   assert(sync->type == &nvkmd_windows_sync_type);
   return &container_of(sync, struct windows_sync, base)->fence;
}

static VkResult
win_sync_init(struct vk_device *device, struct vk_sync *sync, uint64_t initial)
{
   const struct wsi_win32_runtime *runtime = sync_runtime(device);
   if (runtime) {
      struct windows_sync *win = container_of(sync, struct windows_sync, base);
      VkResult result = runtime->create_fence(runtime->context, initial, &win->runtime_fence);
      if (result == VK_SUCCESS)
         win->fence = (struct tg_kmt_fence){win->runtime_fence.handle, win->runtime_fence.value};
      return result;
   }
   LONG status = sync->flags & VK_SYNC_IS_SHAREABLE ?
      tg_kmt_create_shared_fence(sync_device(device), initial, sync_fence(sync)) :
      tg_kmt_create_fence(sync_device(device), initial, sync_fence(sync));
   return nvkmd_windows_status(&device->base, "create monitored fence", status,
                               VK_ERROR_OUT_OF_DEVICE_MEMORY);
}

static void
win_sync_finish(struct vk_device *device, struct vk_sync *sync)
{
   (void)device;
   struct windows_sync *win = container_of(sync, struct windows_sync, base);
   if (win->export_handle) {
      CloseHandle(win->export_handle);
      win->export_handle = NULL;
   }
   win->d3d12_fence = false;
   const struct wsi_win32_runtime *runtime = sync_runtime(device);
   if (win->runtime_fence.token) {
      runtime->release_fence(runtime->context, win->runtime_fence.token);
      win->runtime_fence = (struct wsi_win32_runtime_fence){0};
      win->fence = (struct tg_kmt_fence){0};
   } else {
      tg_kmt_destroy_fence(sync_fence(sync));
   }
}

static VkResult
win_sync_import(struct vk_device *device, struct vk_sync *sync,
                 void *handle, const wchar_t *name)
{
   if (sync_runtime(device))
      return vk_error(device, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   struct tg_kmt_fence imported;
   LONG status = tg_kmt_import_fence(sync_device(device), handle, name, &imported);
   if (status < 0)
      return nvkmd_windows_status(&device->base, "import monitored fence", status,
                                  VK_ERROR_INVALID_EXTERNAL_HANDLE);
   /* A failed import must not discard the existing payload. The new KMT
    * reference survives the application's CloseHandle after import. */
   win_sync_finish(device, sync);
   *sync_fence(sync) = imported;
   return VK_SUCCESS;
}

static VkResult
win_sync_export(struct vk_device *device, struct vk_sync *sync, void **handle)
{
   struct windows_sync *win = container_of(sync, struct windows_sync, base);
   *handle = NULL;
   if (win->export_handle) {
      if (!DuplicateHandle(GetCurrentProcess(), win->export_handle,
                           GetCurrentProcess(), handle, 0, win->export_inherit,
                            DUPLICATE_SAME_ACCESS)) {
         const DWORD error = GetLastError();
         return nvkmd_windows_status(&device->base, "duplicate monitored fence handle",
                                      util_win32_error_to_ntstatus(error), VK_ERROR_UNKNOWN);
      }
      return VK_SUCCESS;
   }
   LONG status = tg_kmt_export_fence_win32(&win->fence, NULL, GENERIC_ALL,
                                           NULL, handle);
   return nvkmd_windows_status(&device->base, "export monitored fence", status,
                               VK_ERROR_OUT_OF_HOST_MEMORY);
}

static VkResult
win_sync_export_params(struct vk_device *device, struct vk_sync *sync,
                        const void *security_attributes, uint32_t access,
                        const wchar_t *name)
{
   struct windows_sync *win = container_of(sync, struct windows_sync, base);
   const SECURITY_ATTRIBUTES *security = security_attributes;
   /* Materialize the named/security-qualified handle during creation. Do not
    * retain caller-owned SECURITY_DESCRIPTOR or UTF-16 pointers. */
   HANDLE handle;
   LONG status = tg_kmt_export_fence_win32(&win->fence, security, access, name, &handle);
   if (status < 0)
      return nvkmd_windows_status(&device->base, "prepare monitored fence export", status,
                                  VK_ERROR_OUT_OF_HOST_MEMORY);
   win->export_handle = handle;
   win->export_inherit = security && security->bInheritHandle;
   return VK_SUCCESS;
}

static VkResult
win_sync_signal(struct vk_device *device, struct vk_sync *sync, uint64_t value)
{
   const struct wsi_win32_runtime *runtime = sync_runtime(device);
   if (runtime) {
      struct windows_sync *win = container_of(sync, struct windows_sync, base);
      return runtime->signal_cpu(runtime->context, win->runtime_fence.token, value);
   }
   LONG status = tg_kmt_signal_cpu(sync_device(device), sync_fence(sync)->handle, value);
   return nvkmd_windows_status(&device->base, "CPU signal monitored fence", status,
                               VK_ERROR_DEVICE_LOST);
}

static VkResult
win_sync_value(struct vk_device *device, struct vk_sync *sync, uint64_t *value)
{
   (void)device;
   *value = p_atomic_read(sync_fence(sync)->value);
   const struct windows_sync *win = container_of(sync, struct windows_sync, base);
   if ((sync_runtime(device) || win->d3d12_fence) && *value == UINT64_MAX)
      return VK_ERROR_DEVICE_LOST;
   return VK_SUCCESS;
}

static VkResult
win_sync_wait(struct vk_device *device, struct vk_sync *sync, uint64_t value,
              enum vk_sync_wait_flags flags, uint64_t deadline)
{
   assert(!(flags & VK_SYNC_WAIT_PENDING));
   struct tg_kmt_fence *fence = sync_fence(sync);
   const struct wsi_win32_runtime *runtime = sync_runtime(device);
   const struct windows_sync *win = container_of(sync, struct windows_sync, base);
   const bool removal_sentinel = runtime || win->d3d12_fence;
   /* D3D12 fence imports (including tgd3d's runtime fences) use all ones
    * for device removal. Ordinary Vulkan timelines retain the full uint64
    * value domain; a maximum value alone must not remove those devices. */
   if (removal_sentinel && p_atomic_read(fence->value) == UINT64_MAX)
      return VK_ERROR_DEVICE_LOST;
   if (runtime) {
      DWORD timeout = INFINITE;
      if (deadline != OS_TIMEOUT_INFINITE) {
         uint64_t now = os_time_get_nano();
         uint64_t remaining = deadline > now ? deadline - now : 0;
         timeout = MIN2(remaining / 1000000 + (remaining % 1000000 != 0), INFINITE - 1);
      }
      struct windows_sync *win = container_of(sync, struct windows_sync, base);
      VkResult result = runtime->wait_cpu(runtime->context, win->runtime_fence.token, value, timeout);
      if (result == VK_SUCCESS && p_atomic_read(fence->value) == UINT64_MAX)
         return VK_ERROR_DEVICE_LOST;
      return result;
   }
   for (;;) {
      const uint64_t completed = p_atomic_read(fence->value);
      if (removal_sentinel && completed == UINT64_MAX)
         return VK_ERROR_DEVICE_LOST;
      if (completed >= value)
         return VK_SUCCESS;
      DWORD timeout = INFINITE;
      if (deadline != OS_TIMEOUT_INFINITE) {
         uint64_t now = os_time_get_nano();
         if (now >= deadline)
            return VK_TIMEOUT;
         uint64_t remaining = deadline - now;
         timeout = MIN2(remaining / 1000000 + (remaining % 1000000 != 0),
                        INFINITE - 1);
      }
      LONG status = tg_kmt_wait_fences(sync_device(device), 1, &fence->handle,
                                       &value, false, timeout);
      if (status < 0)
         return nvkmd_windows_status(&device->base, "CPU wait monitored fence", status,
                                     VK_ERROR_DEVICE_LOST);
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
nvk_ImportSemaphoreWin32HandleKHR(VkDevice device, const VkImportSemaphoreWin32HandleInfoKHR *info)
{
   VK_FROM_HANDLE(nvk_device, dev, device);
   const struct wsi_win32_runtime *runtime = sync_runtime(&dev->vk);
   if (!runtime) {
      VkResult result = vk_common_ImportSemaphoreWin32HandleKHR(device, info);
      if (result == VK_SUCCESS) {
         VK_FROM_HANDLE(vk_semaphore, semaphore, info->semaphore);
         struct vk_sync *sync = vk_semaphore_get_active_sync(semaphore);
         if (sync->type == &nvkmd_windows_sync_type) {
            struct windows_sync *win = container_of(sync, struct windows_sync, base);
            win->d3d12_fence = info->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT;
         }
      }
      return result;
   }
   const struct wsi_win32_runtime_fence_import *import =
      vk_find_struct_const(info->pNext, WSI_WIN32_RUNTIME_FENCE_IMPORT_MESA);
   VK_FROM_HANDLE(vk_semaphore, semaphore, info->semaphore);
   if (!import || import->version != 1 || import->device_cookie != runtime->device_cookie ||
       !import->fence_token || info->flags || info->name ||
       info->handleType != VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT ||
       !semaphore || semaphore->base.device != &dev->vk ||
       semaphore->type != VK_SEMAPHORE_TYPE_TIMELINE || semaphore->temporary ||
       semaphore->permanent.type != &nvkmd_windows_sync_type)
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   struct wsi_win32_runtime_fence fence = {0};
   VkResult result = runtime->retain_fence(runtime->context, import->fence_token, &fence);
   if (result != VK_SUCCESS) return result;
   /* Import the frontend's already-owned reference. Do not reopen it on the
    * unrelated KMT allocator device: GPU waits validate the context device. */
   struct windows_sync *win = container_of(&semaphore->permanent, struct windows_sync, base);
   win_sync_finish(&dev->vk, &win->base);
   win->runtime_fence = fence;
   win->fence = (struct tg_kmt_fence){fence.handle, fence.value};
   return VK_SUCCESS;
}

const struct vk_sync_type nvkmd_windows_sync_type = {
   .size = sizeof(struct windows_sync),
   .features = VK_SYNC_FEATURE_TIMELINE | VK_SYNC_FEATURE_CPU_WAIT |
               VK_SYNC_FEATURE_CPU_SIGNAL | VK_SYNC_FEATURE_GPU_WAIT |
               VK_SYNC_FEATURE_WAIT_BEFORE_SIGNAL,
   .init = win_sync_init,
   .finish = win_sync_finish,
   .signal = win_sync_signal,
   .get_value = win_sync_value,
   .wait = win_sync_wait,
   .import_win32_handle = win_sync_import,
   .export_win32_handle = win_sync_export,
   .set_win32_export_params = win_sync_export_params,
};

static struct tg_kmt_fence *
queue_fence(struct vk_sync *sync, uint64_t *value)
{
   struct vk_sync_binary *binary = vk_sync_as_binary(sync);
   if (binary) {
      sync = &binary->timeline;
      *value = binary->next_point;
   }
   return sync->type == &nvkmd_windows_sync_type ? sync_fence(sync) : NULL;
}

static VkResult
win_ctx_submit_syncs(struct windows_ctx *ctx, struct vk_object_base *log,
                     bool signal, uint32_t count,
                     const uint32_t *handles, const uint64_t *values)
{
   const struct wsi_win32_runtime *runtime = ctx_runtime(ctx->base.dev);
   if (runtime)
      return runtime->gpu_sync(runtime->context, ctx->runtime_context,
                               signal, count, handles, values);

   LONG status = signal ?
      tg_kmt_signal_gpu(ctx->context, count, handles, values) :
      tg_kmt_wait_gpu(ctx->context, count, handles, values);
   return nvkmd_windows_status(log, signal ? "GPU signal monitored fence" :
                               "GPU wait monitored fence", status,
                               VK_ERROR_DEVICE_LOST);
}

static VkResult
win_ctx_wait(struct nvkmd_ctx *base, struct vk_object_base *log,
             uint32_t count, const struct vk_sync_wait *waits)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   for (uint32_t i = 0; i < count; i++) {
      uint64_t value = waits[i].wait_value;
      if (!queue_fence(waits[i].sync, &value))
         return vk_error(log, VK_ERROR_FEATURE_NOT_PRESENT);
   }
   for (uint32_t offset = 0; offset < count; ) {
      uint32_t handles[WSI_WIN32_RUNTIME_MAX_SYNCS];
      uint64_t values[WSI_WIN32_RUNTIME_MAX_SYNCS];
      const uint32_t batch = MIN2(count - offset, (uint32_t)WSI_WIN32_RUNTIME_MAX_SYNCS);
      for (uint32_t i = 0; i < batch; i++) {
         uint64_t value = waits[offset + i].wait_value;
         struct tg_kmt_fence *fence = queue_fence(waits[offset + i].sync, &value);
         handles[i] = fence->handle;
         values[i] = value;
      }
      VkResult result = win_ctx_submit_syncs(ctx, log, false, batch, handles, values);
      if (result != VK_SUCCESS)
         return result;
      offset += batch;
   }
   return VK_SUCCESS;
}

static VkResult
win_ctx_signal(struct nvkmd_ctx *base, struct vk_object_base *log,
               uint32_t count, const struct vk_sync_signal *signals)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   for (uint32_t i = 0; i < count; i++) {
      uint64_t value = signals[i].signal_value;
      if (!queue_fence(signals[i].sync, &value))
         return vk_error(log, VK_ERROR_FEATURE_NOT_PRESENT);
   }
   for (uint32_t offset = 0; offset < count; ) {
      uint32_t handles[WSI_WIN32_RUNTIME_MAX_SYNCS];
      uint64_t values[WSI_WIN32_RUNTIME_MAX_SYNCS];
      const uint32_t batch = MIN2(count - offset, (uint32_t)WSI_WIN32_RUNTIME_MAX_SYNCS);
      for (uint32_t i = 0; i < batch; i++) {
         uint64_t value = signals[offset + i].signal_value;
         struct tg_kmt_fence *fence = queue_fence(signals[offset + i].sync, &value);
         handles[i] = fence->handle;
         values[i] = value;
      }
      VkResult result = win_ctx_submit_syncs(ctx, log, true, batch, handles, values);
      if (result != VK_SUCCESS)
         return result;
      offset += batch;
   }
   return VK_SUCCESS;
}

static bool
exec_va_range_live(struct nvkmd_dev *dev, uint64_t addr, uint32_t size_B)
{
   uint64_t offset = 0;
   struct nvkmd_mem *mem = nvkmd_dev_lookup_mem_by_va(dev, addr, &offset);
   if (!mem)
      return false;
   const bool ok = win_memory_range_valid(addr, size_B, offset, mem->size_B);
   nvkmd_mem_unref(mem);
   return ok;
}

#define TG_WIN_EXEC_MAX_WRITTEN 16u

static bool
merge_written_allocations(uint32_t *merged_count, uint32_t *merged,
                          uint32_t add_count, const uint32_t *add_allocs)
{
   if (!add_count)
      return true;
   if (!add_allocs || add_count > TG_WIN_EXEC_MAX_WRITTEN)
      return false;
   for (uint32_t i = 0; i < add_count; i++) {
      if (!add_allocs[i])
         return false;
      for (uint32_t j = 0; j < i; j++)
         if (add_allocs[i] == add_allocs[j])
            return false;
   }
   uint32_t count = *merged_count;
   for (uint32_t i = 0; i < add_count; i++) {
      bool present = false;
      for (uint32_t j = 0; j < count; j++) {
         if (merged[j] == add_allocs[i]) {
            present = true;
            break;
         }
      }
      if (!present) {
         if (count >= TG_WIN_EXEC_MAX_WRITTEN)
            return false;
         merged[count++] = add_allocs[i];
      }
   }
   *merged_count = count;
   return true;
}

/* Address which the OS gets to see for the commands of all submissions.  The
 * KMD checks and runs the copy in the private data, never what is there.
 */
static uint64_t
command_address(struct nvkmd_dev *dev)
{
   return nvkmd_windows_dev(dev)->command_window->va->addr;
}

void *
nvkmd_windows_ctx_runtime(const struct nvkmd_ctx *base, uint64_t *address)
{
   const struct windows_ctx *ctx = container_of(base, const struct windows_ctx, base);
   *address = command_address(base->dev);
   return ctx->runtime_context;
}

/* Checks the push at the head of execs.  If it ends in an indirect call, the
 * packet covers the arguments and the continuation of the call as well.
 */
static VkResult
win_ctx_check_exec(struct nvkmd_dev *dev, struct vk_object_base *log,
                   const struct nvkmd_ctx_exec *execs, uint32_t remaining,
                   struct tg_win_exec_packet *packet)
{
   struct tg_win_exec_slice slices[3];
   const uint32_t count = execs[0].incomplete ? MIN2(remaining, ARRAY_SIZE(slices)) : 1;
   for (uint32_t i = 0; i < count; i++) {
      slices[i] = (struct tg_win_exec_slice) {
         .addr = execs[i].words ? command_address(dev) : execs[i].addr,
         .size_B = execs[i].size_B,
         .incomplete = execs[i].incomplete, .no_prefetch = execs[i].no_prefetch,
      };
   }

   *packet = tg_win_exec_plan_step(slices, 0, count, execs[0].words);
   if (packet->status != TG_WIN_EXEC_LINEAR && packet->status != TG_WIN_EXEC_INDIRECT)
      return vk_errorf(log, VK_ERROR_FEATURE_NOT_PRESENT, "%s (MME slot %u)",
                       tg_win_exec_status_str(packet->status), packet->mme_slot);

   /* Only the arguments may be out of reach for the CPU, and nothing else
    * may be in their place.
    */
   for (uint32_t i = 0; i < packet->consumed; i++) {
      if ((execs[i].words != NULL) == (i == 1))
         return vk_errorf(log, VK_ERROR_FEATURE_NOT_PRESENT,
                          "Windows NVK requires complete CPU-visible push buffers");
   }
   if (packet->status == TG_WIN_EXEC_INDIRECT &&
       !exec_va_range_live(dev, packet->indirect.address, packet->indirect.bytes))
      return vk_error(log, VK_ERROR_DEVICE_LOST);

   return VK_SUCCESS;
}

/* Returns the start of the words if all of them are in one piece already and
 * have an exclusively writable header in front. Simultaneous-use buffers
 * take the per-context copy path, even if the bytes would be identical.
 */
static uint8_t *
exec_words_in_place(const struct nvkmd_ctx_exec *execs, uint32_t count)
{
   if (!execs[0].has_header)
      return NULL;

   const uint8_t *next = (const uint8_t *)execs[0].words;
   for (uint32_t i = 0; i < count; i++) {
      if (!execs[i].words)
         continue;
      if ((const uint8_t *)execs[i].words != next)
         return NULL;
      next += execs[i].size_B;
   }
   return (uint8_t *)execs[0].words;
}

static VkResult
win_ctx_submit_payload(struct windows_ctx *ctx, struct vk_object_base *log,
                       const void *payload, uint32_t size_B,
                       uint32_t written_count, const uint32_t *written)
{
   const uint64_t address = command_address(ctx->base.dev);
   const struct wsi_win32_runtime *runtime = ctx_runtime(ctx->base.dev);
   if (runtime) {
      /* A runtime-owned context sends the same private payload that
       * D3DKMTSubmitCommand would carry. The KMD captures either one. */
      return runtime->submit_payload(runtime->context, ctx->runtime_context, address,
                                     payload, size_B, written_count, written);
   }

   LONG status = tg_kmt_submit_payload(ctx->context, address, payload, size_B,
                                       written_count, written);
   return nvkmd_windows_status(log, "D3DKMTSubmitCommand", status,
                               VK_ERROR_DEVICE_LOST);
}

static VkResult
win_ctx_exec(struct nvkmd_ctx *base, struct vk_object_base *log,
             uint32_t count, const struct nvkmd_ctx_exec *execs)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);

   for (uint32_t i = 0; i < count; ) {
      uint32_t written[TG_WIN_EXEC_MAX_WRITTEN];
      uint32_t written_count = 0;
      struct tg_gpu_submit_indirect indirect = {0};
      uint32_t command_bytes = 0;
      uint32_t end = i;

      /* The KMD starts a submission only after the one before is done and
       * retired, so that each of them takes as many pushes as possible.  An
       * indirect call ends it: the KMD takes one range of arguments, behind
       * all other commands but for the continuation of a dispatch.
       */
      while (end < count && !indirect.bytes) {
         struct tg_win_exec_packet packet;
         VkResult result = win_ctx_check_exec(base->dev, log, &execs[end], count - end, &packet);
         if (result != VK_SUCCESS)
            return result;

         if (packet.command_bytes > TG_GPU_SUBMIT_MAX_BYTES - command_bytes ||
             !merge_written_allocations(&written_count, written, execs[end].written_count,
                                        execs[end].written_allocations))
            break;

         if (packet.status == TG_WIN_EXEC_INDIRECT) {
            indirect = packet.indirect;
            if (indirect.suffix_offset)
               indirect.suffix_offset += command_bytes;
         }
         command_bytes += packet.command_bytes;
         end += packet.consumed;
      }
      if (end == i) /* a push always fits, so it is the list */
         return vk_errorf(log, VK_ERROR_DEVICE_LOST, "invalid list of written allocations");

      uint8_t *words = exec_words_in_place(&execs[i], end - i);
      if (!words) {
         words = ctx->payload + TG_GPU_INDIRECT_HEADER_BYTES;
         uint8_t *next = words;
         for (uint32_t j = i; j < end; j++) {
            if (!execs[j].words)
               continue;
            memcpy(next, execs[j].words, execs[j].size_B);
            next += execs[j].size_B;
         }
      }

      const uint32_t header_bytes = indirect.bytes ? TG_GPU_INDIRECT_HEADER_BYTES :
                                    (uint32_t)sizeof(struct tg_gpu_submit_request);
      void *payload = words - header_bytes;
      const uint32_t size_B =
         tg_native_payload_write_header(payload, command_bytes, indirect.bytes ? &indirect : NULL);
      VkResult result = win_ctx_submit_payload(ctx, log, payload, size_B, written_count,
                                               written_count ? written : NULL);
      if (result != VK_SUCCESS)
         return result;
      i = end;
   }
   return VK_SUCCESS;
}

static VkResult
win_ctx_bind(struct nvkmd_ctx *base, struct vk_object_base *log,
             uint32_t count, const struct nvkmd_ctx_bind *binds)
{
   (void)base;
   for (uint32_t i = 0; i < count; i++) {
      const struct nvkmd_ctx_bind *bind = &binds[i];
      VkResult result;
      if (bind->op == NVKMD_BIND_OP_BIND)
         result = nvkmd_va_bind_mem(bind->va, log, bind->va_offset_B,
                                    bind->mem, bind->mem_offset_B, bind->range_B);
      else
         result = nvkmd_va_unbind(bind->va, log, bind->va_offset_B, bind->range_B);
      if (result != VK_SUCCESS)
         return result;
   }
   return VK_SUCCESS;
}

static VkResult
win_ctx_flush(struct nvkmd_ctx *base, struct vk_object_base *log)
{
   (void)base;
   (void)log;
   return VK_SUCCESS;
}

static VkResult
win_ctx_sync(struct nvkmd_ctx *base, struct vk_object_base *log)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   uint64_t value = ++ctx->idle_value;
   const struct wsi_win32_runtime *runtime = ctx_runtime(base->dev);
   if (runtime) {
      VkResult result = runtime->gpu_sync(runtime->context, ctx->runtime_context,
                                         true, 1, &ctx->runtime_idle.handle, &value);
      if (result == VK_SUCCESS)
         result = runtime->wait_cpu(runtime->context, ctx->runtime_idle.token, value, INFINITE);
      return result;
   }
   LONG status = tg_kmt_signal_gpu(ctx->context, 1, &ctx->idle.handle, &value);
   if (status >= 0)
      status = tg_kmt_wait_fences(&nvkmd_windows_dev(base->dev)->kmt, 1,
                                  &ctx->idle.handle, &value, false, INFINITE);
   return nvkmd_windows_status(log, "wait for KMT context idle", status,
                               VK_ERROR_DEVICE_LOST);
}

static void
win_destroy_ctx(struct nvkmd_ctx *base)
{
   struct windows_ctx *ctx = container_of(base, struct windows_ctx, base);
   const struct wsi_win32_runtime *runtime = ctx_runtime(base->dev);
   if (runtime) {
      runtime->destroy_context(runtime->context, ctx->runtime_context);
      runtime->release_fence(runtime->context, ctx->runtime_idle.token);
   } else {
      tg_kmt_destroy_context(ctx->context);
      tg_kmt_destroy_fence(&ctx->idle);
   }
   free(ctx->payload);
   free(ctx);
}

static const struct nvkmd_ctx_ops win_ctx_ops = {
   .destroy = win_destroy_ctx,
   .wait = win_ctx_wait,
   .exec = win_ctx_exec,
   .bind = win_ctx_bind,
   .signal = win_ctx_signal,
   .flush = win_ctx_flush,
   .sync = win_ctx_sync,
};

VkResult
nvkmd_windows_create_ctx(struct nvkmd_dev *dev, struct vk_object_base *log,
                         enum nvkmd_engines engines, struct nvkmd_ctx **out)
{
   /* Contexts are created one by one, together with the device. */
   struct nvkmd_windows_dev *win = nvkmd_windows_dev(dev);
   VkResult result = VK_SUCCESS;
   if (!win->command_window)
      result = nvkmd_dev_alloc_mem(dev, log, TG_GPU_SUBMIT_MAX_BYTES, 0,
                                   NVKMD_MEM_LOCAL, &win->command_window);
   if (result != VK_SUCCESS)
      return result;

   struct windows_ctx *ctx = calloc(1, sizeof(*ctx));
   if (ctx)
      ctx->payload = malloc(TG_GPU_INDIRECT_HEADER_BYTES + TG_GPU_SUBMIT_MAX_BYTES);
   if (!ctx || !ctx->payload) {
      free(ctx);
      return vk_error(log, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   ctx->base = (struct nvkmd_ctx){ .ops = &win_ctx_ops, .dev = dev };

   const struct wsi_win32_runtime *runtime = ctx_runtime(dev);
   if (runtime) {
      uint32_t types = 0;
      if (engines & (NVKMD_ENGINE_3D | NVKMD_ENGINE_2D)) types |= WSI_WIN32_RUNTIME_3D;
      if (engines & NVKMD_ENGINE_COMPUTE) types |= WSI_WIN32_RUNTIME_COMPUTE;
      if (engines & (NVKMD_ENGINE_COPY | NVKMD_ENGINE_M2MF | NVKMD_ENGINE_BIND)) types |= WSI_WIN32_RUNTIME_COPY;
      result = runtime->create_context(runtime->context, types, &ctx->runtime_context);
      if (result == VK_SUCCESS) result = runtime->create_fence(runtime->context, 0, &ctx->runtime_idle);
      if (result != VK_SUCCESS && ctx->runtime_context)
         runtime->destroy_context(runtime->context, ctx->runtime_context);
   } else {
      struct tg_kmt_device *kmt = &win->kmt;
      LONG status = tg_kmt_create_context(kmt, &ctx->context);
      if (status >= 0)
         status = tg_kmt_create_fence(kmt, 0, &ctx->idle);
      if (status < 0) {
         if (ctx->context)
            tg_kmt_destroy_context(ctx->context);
         result = nvkmd_windows_status(log, "create KMT context and idle fence", status,
                                       VK_ERROR_INITIALIZATION_FAILED);
      }
   }
   if (result != VK_SUCCESS) {
      free(ctx->payload);
      free(ctx);
      return result;
   }

   *out = &ctx->base;
   return VK_SUCCESS;
}
