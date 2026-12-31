/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#include "nvk_cmd_buffer.h"

#include "nvk_buffer.h"
#include "nvk_cmd_pool.h"
#include "nvk_descriptor_set_layout.h"
#include "nvk_device.h"
#include "nvk_device_memory.h"
#include "nvk_entrypoints.h"
#include "nvk_event.h"
#include "nvk_image.h"
#include "nvk_mme.h"
#include "nvk_physical_device.h"
#include "nvk_shader.h"
#include "nvkmd/nvkmd.h"

#include "vk_pipeline_layout.h"
#include "vk_synchronization.h"
#include "util/compiler.h"

#include "clb097.h"
#include "clb197.h"
#include "clcb97.h"
#include "nv_push_cl906f.h"
#include "nv_push_cla16f.h"
#include "nv_push_cl9097.h"
#include "nv_push_cl90c0.h"
#include "nv_push_cl90b5.h"
#include "nv_push_cla097.h"
#include "nv_push_cla0c0.h"
#include "nv_push_clb06f.h"
#include "nv_push_clb1c0.h"
#include "nv_push_clc597.h"
#include "nv_push_clc86f.h"

static uint8_t
nvk_cmd_buffer_subchannel_mask(struct nvk_cmd_buffer *cmd);

void
nvk_push_legacy_host_wfi(struct nv_push *p, uint32_t subchannel)
{
#if NVK_WDDM_STREAM
   /* The GM20B KMD owns USERD.Reference for submission retirement.  A user
    * barrier must wait without overwriting that completion marker.
    */
   __push_immd(p, subchannel, NVB06F_WFI, NVB06F_WFI_SCOPE_ALL);
#else
   __push_immd(p, subchannel, NV906F_SET_REFERENCE, 0);
#endif
}

void
nvk_descriptor_state_fini(struct nvk_cmd_buffer *cmd,
                          struct nvk_descriptor_state *desc)
{
   struct nvk_cmd_pool *pool = nvk_cmd_buffer_pool(cmd);

   for (unsigned i = 0; i < NVK_MAX_SETS; i++) {
      vk_free(&pool->vk.alloc, desc->sets[i].push);
      desc->sets[i].push = NULL;
   }
}

static void
nvk_destroy_cmd_buffer(struct vk_command_buffer *vk_cmd_buffer)
{
   struct nvk_cmd_buffer *cmd =
      container_of(vk_cmd_buffer, struct nvk_cmd_buffer, vk);
   struct nvk_cmd_pool *pool = nvk_cmd_buffer_pool(cmd);

   nvk_descriptor_state_fini(cmd, &cmd->state.gfx.descriptors);
   nvk_descriptor_state_fini(cmd, &cmd->state.cs.descriptors);
   vk_free(&pool->vk.alloc, cmd->meta_push);

   nvk_cmd_pool_free_mem_list(pool, &cmd->owned_mem);
   nvk_cmd_pool_free_gart_mem_list(pool, &cmd->owned_gart_mem);
   nvk_cmd_pool_free_qmd_list(pool, &cmd->owned_qmd);
   util_dynarray_fini(&cmd->pushes);
   util_dynarray_fini(&cmd->copy_memory_indirect_temps);
   vk_command_buffer_finish(&cmd->vk);
   vk_free(&pool->vk.alloc, cmd);
}

static VkResult
nvk_create_cmd_buffer(struct vk_command_pool *vk_pool,
                      VkCommandBufferLevel level,
                      struct vk_command_buffer **cmd_buffer_out)
{
   struct nvk_cmd_pool *pool = container_of(vk_pool, struct nvk_cmd_pool, vk);
   struct nvk_device *dev = nvk_cmd_pool_device(pool);
   struct nvk_cmd_buffer *cmd;
   VkResult result;

   static_assert(alignof(struct nvk_cmd_buffer) <= 8, "What is asked for here");
   cmd = vk_zalloc(&pool->vk.alloc, sizeof(*cmd), 8,
                   VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (cmd == NULL)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   result = vk_command_buffer_init(&pool->vk, &cmd->vk,
                                   &nvk_cmd_buffer_ops, level);
   if (result != VK_SUCCESS) {
      vk_free(&pool->vk.alloc, cmd);
      return result;
   }

   cmd->vk.dynamic_graphics_state.vi = &cmd->state.gfx._dynamic_vi;
   cmd->vk.dynamic_graphics_state.ms.sample_locations =
      &cmd->state.gfx._dynamic_sl;

   list_inithead(&cmd->owned_mem);
   list_inithead(&cmd->owned_gart_mem);
   list_inithead(&cmd->owned_qmd);
   cmd->pushes = UTIL_DYNARRAY_INIT;
   cmd->copy_memory_indirect_temps = UTIL_DYNARRAY_INIT;

   cmd->prev_subc = ffs(nvk_cmd_buffer_subchannel_mask(cmd)) - 1;

   *cmd_buffer_out = &cmd->vk;

   return VK_SUCCESS;
}

static void
nvk_reset_cmd_buffer(struct vk_command_buffer *vk_cmd_buffer,
                     UNUSED VkCommandBufferResetFlags flags)
{
   struct nvk_cmd_buffer *cmd =
      container_of(vk_cmd_buffer, struct nvk_cmd_buffer, vk);
   struct nvk_cmd_pool *pool = nvk_cmd_buffer_pool(cmd);

   vk_command_buffer_reset(&cmd->vk);

   nvk_descriptor_state_fini(cmd, &cmd->state.gfx.descriptors);
   nvk_descriptor_state_fini(cmd, &cmd->state.cs.descriptors);

   nvk_cmd_pool_free_mem_list(pool, &cmd->owned_mem);
   nvk_cmd_pool_free_gart_mem_list(pool, &cmd->owned_gart_mem);
   nvk_cmd_pool_free_qmd_list(pool, &cmd->owned_qmd);
   cmd->upload_mem = NULL;
   cmd->push_mem = NULL;
   cmd->push_mem_limit = NULL;
   cmd->push = (struct nv_push) {0};
#if NVK_HOST_PUSH
   cmd->push_header_end = NULL;
#endif
   cmd->cond_render_mem = NULL;

   util_dynarray_clear(&cmd->pushes);
   util_dynarray_clear(&cmd->copy_memory_indirect_temps);
#ifdef HAVE_SWITCH_PLATFORM
   cmd->switch_mme_sync_pending = false;
#endif

   memset(&cmd->state, 0, sizeof(cmd->state));
}

VkQueueFlags
nvk_cmd_buffer_queue_flags(struct nvk_cmd_buffer *cmd)
{
   const struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   uint32_t queue_family_index = cmd->vk.pool->queue_family_index;
   assert(queue_family_index < pdev->queue_family_count);
   const struct nvk_queue_family *queue_family =
      &pdev->queue_families[queue_family_index];

   return queue_family->queue_flags;
}

static uint8_t
nvk_cmd_buffer_subchannel_mask(struct nvk_cmd_buffer *cmd)
{
   VkQueueFlags queue_flags = nvk_cmd_buffer_queue_flags(cmd);
   enum nvkmd_engines engines =
      nvk_queue_engines_from_queue_flags(queue_flags);
   return nvk_queue_subchannels_from_engines(engines);
}

const struct vk_command_buffer_ops nvk_cmd_buffer_ops = {
   .create = nvk_create_cmd_buffer,
   .reset = nvk_reset_cmd_buffer,
   .destroy = nvk_destroy_cmd_buffer,
};

/* If we ever fail to allocate a push, we use this */
static uint32_t push_runout[NVK_CMD_BUFFER_MAX_PUSH];

static void
nvk_cmd_mem_mark_dirty(struct nvk_cmd_mem *mem, uint32_t end_B)
{
   mem->dirty_end_B = MAX2(mem->dirty_end_B, end_B);
}

static void
nvk_cmd_mem_flush(struct nvk_device *dev, struct nvk_cmd_mem *mem)
{
   if (mem->dirty_end_B == 0 || mem->mem == NULL)
      return;

   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   const uint32_t atom_size_B = pdev->info.nc_atom_size_B;
   const uint64_t flush_size_B =
      MIN2(align(mem->dirty_end_B, atom_size_B), mem->mem->size_B);

   nvkmd_mem_sync_map_to_gpu(mem->mem, 0, flush_size_B);
   mem->dirty_end_B = 0;
}

VkResult
nvk_cmd_buffer_alloc_mem(struct nvk_cmd_buffer *cmd, bool force_gart,
                         struct nvk_cmd_mem **mem_out)
{
   VkResult result = nvk_cmd_pool_alloc_mem(nvk_cmd_buffer_pool(cmd),
                                            force_gart, mem_out);
   if (result != VK_SUCCESS)
      return result;

   if (force_gart)
      list_addtail(&(*mem_out)->link, &cmd->owned_gart_mem);
   else
      list_addtail(&(*mem_out)->link, &cmd->owned_mem);

   return VK_SUCCESS;
}

static void
nvk_cmd_buffer_flush_push_flags(struct nvk_cmd_buffer *cmd,
                                bool incomplete, bool no_prefetch)
{
   if (likely(cmd->push_mem != NULL)) {
      const uint32_t range = nv_push_dw_count(&cmd->push) * 4;

      if (range > 0) {
         struct nvk_cmd_push push = {
            .map = cmd->push.start,
            .range = range,
            .incomplete = incomplete,
            .no_prefetch = no_prefetch,
         };

#if NVK_HOST_PUSH
         /* Secondary pushes keep this flag when copied into a primary.
          * Concurrent queues must never write to the same reserved header.
          */
         push.has_header = !cmd->simultaneous_use &&
                           cmd->push.start == cmd->push_header_end;
#else
         const uint32_t mem_offset =
            (char *)cmd->push.start - (char *)cmd->push_mem->map;
         push.addr = cmd->push_mem->mem->va->addr + mem_offset;
         nvk_cmd_mem_mark_dirty(cmd->push_mem, mem_offset + range);
#endif

         if (cmd->pushes.size >= sizeof(struct nvk_cmd_push)) {
            struct nvk_cmd_push *last =
               util_dynarray_top_ptr(&cmd->pushes, struct nvk_cmd_push);
            /* SYNC/no-prefetch applies at entry start. An existing SYNC
             * entry can absorb following contiguous commands, but a new
             * SYNC segment must retain its start boundary.
             */
            if (!push.no_prefetch &&
                last->map != NULL &&
                (char *)last->map + last->range == push.map &&
                (NVK_HOST_PUSH || last->addr + last->range == push.addr)) {
               last->range += push.range;
               last->incomplete = push.incomplete;
               cmd->prev_subc = NVC0_FIFO_SUBC_FROM_PKHDR(cmd->push.last_hdr_dw);
               cmd->push.start = cmd->push.end;
               return;
            }
         }

         util_dynarray_append(&cmd->pushes, push);

         cmd->prev_subc = NVC0_FIFO_SUBC_FROM_PKHDR(cmd->push.last_hdr_dw);
      }
   }

   cmd->push.start = cmd->push.end;
}

static void
nvk_cmd_buffer_flush_push(struct nvk_cmd_buffer *cmd, bool incomplete)
{
   nvk_cmd_buffer_flush_push_flags(cmd, incomplete, false);
}

#ifdef HAVE_SWITCH_PLATFORM
static void
nvk_cmd_buffer_flush_no_prefetch_push(struct nvk_cmd_buffer *cmd)
{
   nvk_cmd_buffer_flush_push_flags(cmd, false, true);
}
#endif

void
nvk_cmd_buffer_new_push(struct nvk_cmd_buffer *cmd)
{
   nvk_cmd_buffer_flush_push(cmd, false);

   uint8_t subc_mask = nvk_cmd_buffer_subchannel_mask(cmd);

   /* Strictly speaking, pushbufs don't need to live in GART but the command
    * streamer is pretty efficient at pulling across PCI and command buffers tend
    * to be read-once so there's not much benefit to putting them in VRAM.
    */
   VkResult result = nvk_cmd_buffer_alloc_mem(cmd, true, &cmd->push_mem);
   if (unlikely(result != VK_SUCCESS)) {
      vk_command_buffer_set_error(&cmd->vk, result);
      STATIC_ASSERT(NVK_CMD_BUFFER_MAX_PUSH <= NVK_CMD_MEM_SIZE / 4);
      cmd->push_mem = NULL;
      nv_push_init(&cmd->push, push_runout, 0, subc_mask);
      cmd->push_mem_limit = &push_runout[NVK_CMD_BUFFER_MAX_PUSH];
   } else {
      nv_push_init(&cmd->push, cmd->push_mem->map, 0, subc_mask);
      cmd->push_mem_limit =
         (uint32_t *)((char *)cmd->push_mem->map + NVK_CMD_MEM_SIZE);
#if NVK_HOST_PUSH
      cmd->push_header_end = cmd->push_mem->map;
#endif
   }
}

#if NVK_WDDM_STREAM
void
nvk_cmd_buffer_push_words(struct nvk_cmd_buffer *cmd, uint32_t *words,
                          uint32_t dw_count, bool has_header)
{
   assert(dw_count <= NVK_CMD_MEM_SIZE / 4);
   if (dw_count == 0)
      return;

#if NVK_HOST_PUSH
   /* Such a queue is done with them when vkQueueSubmit2() returns. */
   const bool in_place = nvk_cmd_buffer_device(cmd)->vk.submit_mode ==
                         VK_QUEUE_SUBMIT_MODE_IMMEDIATE;
#else
   const bool in_place = false;
#endif

   if (in_place) {
      nvk_cmd_buffer_flush_push(cmd, false);
      struct nvk_cmd_push push = {
         .map = words,
         .range = dw_count * 4,
         .has_header = has_header,
      };
      util_dynarray_append(&cmd->pushes, push);
   } else {
      if (cmd->push_mem_limit - cmd->push.end < (ptrdiff_t)dw_count)
         nvk_cmd_buffer_new_push(cmd);

      /* The command buffer has failed, and there is less room than usual */
      if (cmd->push_mem == NULL)
         return;

      memcpy(cmd->push.end, words, dw_count * 4);
      cmd->push.end += dw_count;
      cmd->push.limit = cmd->push.end;
   }

   /* As in nvk_cmd_buffer_push_commit(), and barriers ask for the subchannel */
   cmd->push.last_hdr = NULL;
   cmd->push.last_hdr_dw =
      NVC0_FIFO_PKHDR_SQ(SUBC_NV9097, NV9097_NO_OPERATION, 0);
   cmd->prev_subc = SUBC_NV9097;
}

void
nvk_cmd_buffer_drop_pushes(struct nvk_cmd_buffer *cmd)
{
   util_dynarray_clear(&cmd->pushes);
   cmd->push.start = cmd->push.end;
}
#endif

void
nvk_cmd_buffer_push_indirect(struct nvk_cmd_buffer *cmd,
                             uint64_t addr, uint32_t range)
{
#ifdef HAVE_SWITCH_PLATFORM
   /* The caller must synchronize before starting an incomplete method. */
   assert(!cmd->switch_mme_sync_pending || vk_command_buffer_has_error(&cmd->vk));
#endif

   nvk_cmd_buffer_flush_push(cmd, true);

   struct nvk_cmd_push push = {
      .addr = addr,
      .range = range,
      .no_prefetch = true,
   };

   util_dynarray_append(&cmd->pushes, push);
}

void
nvk_cmd_buffer_end_indirect(struct nvk_cmd_buffer *cmd)
{
   nvk_cmd_buffer_flush_push(cmd, false);

   if (cmd->push_mem == NULL)
      return;

#if NVK_HOST_PUSH
   /* A gap keeps later commands apart.  With a header in it they can be
    * submitted from here.
    */
   uint32_t *start = (uint32_t *)
      align64((uintptr_t)cmd->push.end + NVKMD_EXEC_HEADER_SIZE_B, 16);
   if (start < cmd->push_mem_limit) {
      cmd->push_header_end = start;
      cmd->push.end = start;
   } else {
      cmd->push.end = cmd->push_mem_limit;
   }
#else
   /* The gap keeps later commands apart */
   if (cmd->push.end < cmd->push_mem_limit)
      *cmd->push.end++ = 0;
#endif

   cmd->push.start = cmd->push.end;
   cmd->push.last_hdr = NULL;
   cmd->push.last_hdr_dw = 0;
}

VkResult
nvk_cmd_buffer_upload_alloc(struct nvk_cmd_buffer *cmd,
                            uint32_t size, uint32_t alignment,
                            uint64_t *addr, void **ptr)
{
   assert(size % 4 == 0);
   assert(size <= NVK_CMD_MEM_SIZE);

   uint32_t offset = cmd->upload_offset;
   if (alignment > 0)
      offset = align(offset, alignment);

   assert(offset <= NVK_CMD_MEM_SIZE);
   if (cmd->upload_mem != NULL && size <= NVK_CMD_MEM_SIZE - offset) {
      *addr = cmd->upload_mem->mem->va->addr + offset;
      *ptr = (char *)cmd->upload_mem->map + offset;

      cmd->upload_offset = offset + size;
      nvk_cmd_mem_mark_dirty(cmd->upload_mem, cmd->upload_offset);

      return VK_SUCCESS;
   }

   struct nvk_cmd_mem *mem;
   VkResult result = nvk_cmd_buffer_alloc_mem(cmd, false, &mem);
   if (unlikely(result != VK_SUCCESS))
      return result;

   *addr = mem->mem->va->addr;
   *ptr = mem->map;
   nvk_cmd_mem_mark_dirty(mem, size);

   /* Pick whichever of the current upload BO and the new BO will have more
    * room left to be the BO for the next upload.  If our upload size is
    * bigger than the old offset, we're better off burning the whole new
    * upload BO on this one allocation and continuing on the current upload
    * BO.
    */
   if (cmd->upload_mem == NULL || size < cmd->upload_offset) {
      cmd->upload_mem = mem;
      cmd->upload_offset = size;
   }

   return VK_SUCCESS;
}

VkResult
nvk_cmd_buffer_upload_data(struct nvk_cmd_buffer *cmd,
                           const void *data, uint32_t size,
                           uint32_t alignment, uint64_t *addr)
{
   VkResult result;
   void *map;

   result = nvk_cmd_buffer_upload_alloc(cmd, size, alignment, addr, &map);
   if (unlikely(result != VK_SUCCESS))
      return result;

   memcpy(map, data, size);

   return VK_SUCCESS;
}

#ifdef HAVE_SWITCH_PLATFORM
static void
nvk_cmd_buffer_switch_report_semaphore(struct nvk_cmd_buffer *cmd,
                                       uint64_t addr, uint32_t value)
{
   const uint8_t subc = nvk_cmd_buffer_last_subchannel(cmd);

   if (subc == SUBC_NV90C0) {
      struct nv_push *p = nvk_cmd_buffer_push(cmd, 6);
      P_IMMD(p, NV90C0, WAIT_FOR_IDLE, 0);
      P_MTHD(p, NV90C0, SET_REPORT_SEMAPHORE_A);
      P_NV90C0_SET_REPORT_SEMAPHORE_A(p, addr >> 32);
      P_NV90C0_SET_REPORT_SEMAPHORE_B(p, addr);
      P_NV90C0_SET_REPORT_SEMAPHORE_C(p, value);
      P_NV90C0_SET_REPORT_SEMAPHORE_D(p, {
         .operation = OPERATION_RELEASE,
         .structure_size = STRUCTURE_SIZE_ONE_WORD,
      });
   } else if (subc == SUBC_NV90B5) {
      /* A pipelined copy-engine launch may signal its semaphore before all
       * earlier writes are globally visible on GM20B.  Use a non-pipelined,
       * flushed release before the cross-engine acquire below.
       */
      struct nv_push *p = nvk_cmd_buffer_push(cmd, 9);
      P_MTHD(p, NV90B5, SET_SEMAPHORE_A);
      P_NV90B5_SET_SEMAPHORE_A(p, addr >> 32);
      P_NV90B5_SET_SEMAPHORE_B(p, addr);
      P_NV90B5_SET_SEMAPHORE_PAYLOAD(p, value);

      P_MTHD(p, NV90B5, LINE_LENGTH_IN);
      P_NV90B5_LINE_LENGTH_IN(p, 0);
      P_NV90B5_LINE_COUNT(p, 0);

      P_IMMD(p, NV90B5, LAUNCH_DMA, {
         .data_transfer_type = DATA_TRANSFER_TYPE_NON_PIPELINED,
         .semaphore_type = SEMAPHORE_TYPE_RELEASE_ONE_WORD_SEMAPHORE,
         .flush_enable = FLUSH_ENABLE_TRUE,
         /* Note: FLUSH_TYPE=SYS implicitly for NVC3B5+ */
      });
   } else {
      assert(subc == SUBC_NV9097);
      struct nv_push *p = nvk_cmd_buffer_push(cmd, 7);
      P_IMMD(p, NV9097, FLUSH_PENDING_WRITES, 0);
      P_MTHD(p, NV9097, SET_REPORT_SEMAPHORE_A);
      P_NV9097_SET_REPORT_SEMAPHORE_A(p, addr >> 32);
      P_NV9097_SET_REPORT_SEMAPHORE_B(p, addr);
      P_NV9097_SET_REPORT_SEMAPHORE_C(p, value);
      P_NV9097_SET_REPORT_SEMAPHORE_D(p, {
         .operation = OPERATION_RELEASE,
         .release = RELEASE_AFTER_ALL_PRECEEDING_WRITES_COMPLETE,
         .pipeline_location = PIPELINE_LOCATION_ALL,
         .structure_size = STRUCTURE_SIZE_ONE_WORD,
      });
   }
}

static void
nvk_cmd_buffer_switch_defer_mme_sync(struct nvk_cmd_buffer *cmd)
{
   cmd->switch_mme_sync_pending = true;
}

static void
nvk_cmd_buffer_switch_flush_pending_mme_sync(struct nvk_cmd_buffer *cmd)
{
   if (!cmd->switch_mme_sync_pending)
      return;

   nvk_cmd_buffer_switch_sync_host(cmd);
}

void
nvk_cmd_buffer_switch_mme_consumer(struct nvk_cmd_buffer *cmd)
{
   nvk_cmd_buffer_switch_flush_pending_mme_sync(cmd);
}

void
nvk_cmd_buffer_switch_sync_host(struct nvk_cmd_buffer *cmd)
{
   uint64_t addr;
   void *map;
   VkResult result =
      nvk_cmd_buffer_upload_alloc(cmd, sizeof(uint32_t), 4, &addr, &map);
   if (result != VK_SUCCESS) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }

   *(uint32_t *)map = 0;

   cmd->switch_mme_sync_pending = false;

   /* Reset the semaphore on every execution; record-time initialization
    * leaves a stale 1 on resubmission, allowing an early acquire. Disable
    * RELEASE_WFI for an in-order PBDMA store without waiting for channel
    * idle.
    */
   struct nv_push *p = nvk_cmd_buffer_push(cmd, 5);
   __push_mthd(p, SUBC_NV9097, NV906F_SEMAPHOREA);
   P_NV906F_SEMAPHOREA(p, addr >> 32);
   P_NV906F_SEMAPHOREB(p, (addr & UINT32_MAX) >> 2);
   P_NV906F_SEMAPHOREC(p, 0);
   P_NV906F_SEMAPHORED(p, {
      .operation = OPERATION_RELEASE,
      .release_wfi = RELEASE_WFI_DIS,
      .release_size = RELEASE_SIZE_4BYTE,
   });

   /* Use a semaphore release/acquire pair followed by a GPFIFO
    * sync/no-prefetch split.  This avoids the channel host-WFI from
    * SET_REFERENCE while still stopping host prefetch before later indirect
    * GPFIFO segments.
    */
   nvk_cmd_buffer_switch_report_semaphore(cmd, addr, 1);

   p = nvk_cmd_buffer_push(cmd, 5);
   __push_mthd(p, SUBC_NV9097, NV906F_SEMAPHOREA);
   P_NV906F_SEMAPHOREA(p, addr >> 32);
   P_NV906F_SEMAPHOREB(p, (addr & UINT32_MAX) >> 2);
   P_NV906F_SEMAPHOREC(p, 1);
   P_NV906F_SEMAPHORED(p, {
      .operation = OPERATION_ACQ_GEQ,
      .acquire_switch = ACQUIRE_SWITCH_ENABLED,
      .release_size = RELEASE_SIZE_4BYTE,
   });

   nvk_cmd_buffer_flush_push(cmd, false);

   /* The no-prefetch bit is the GPFIFO sync bit on GM20B.  Use a tiny NOP
    * segment so following GPFIFO entries cannot be prefetched before the
    * semaphore acquire above has completed.
    */
   p = nvk_cmd_buffer_push(cmd, 2);
   P_MTHD(p, NV9097, NO_OPERATION);
   P_INLINE_DATA(p, 0);
   nvk_cmd_buffer_flush_no_prefetch_push(cmd);
}
#endif

VkResult
nvk_cmd_buffer_alloc_qmd(struct nvk_cmd_buffer *cmd,
                         uint32_t size, uint32_t alignment,
                         uint64_t *addr, void **ptr)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   /* On Maxwell B and later, we have INVALIDATE_SKED_CACHES so we can just
    * allocate from wherever we want (the upload stream in this case).
    */
   if (nvk_cls_compute(&pdev->info) >= MAXWELL_COMPUTE_B)
      return nvk_cmd_buffer_upload_alloc(cmd, size, alignment, addr, ptr);

   /* The GPU compute scheduler (SKED) has a cache.  Maxwell B added the
    * INVALIDATE_SKED_CACHES instruction to manage the SKED cache.  We call
    * that at the top of every command buffer so that we always pick up
    * whatever QMDs we've written from the CPU fresh.  On Maxwell A and
    * earlier, the SKED cache still exists in some form but we have no way to
    * invalidate it.  If a compute shader has been dispatched from a QMD at an
    * address that's no longer valid, the SKED cache can fault.  To work
    * around this, we have a QMD heap on the device and we allocate QMDs from
    * that on Maxwell A and earlier.
    *
    * Prior to Maxwell B, the GPU doesn't seem to need any sort of SKED cache
    * invalidation to pick up new writes from the CPU.  However, we do still
    * have to worry about faults that may be caused by the SKED cache
    * containing a stale address.  Just allocating all QMDs from a central
    * heap which never throws memory away seems to be sufficient for this.
    */
   assert(size <= NVK_CMD_QMD_SIZE);
   assert(alignment <= NVK_CMD_QMD_SIZE);

   struct nvk_cmd_qmd *qmd;
   VkResult result = nvk_cmd_pool_alloc_qmd(nvk_cmd_buffer_pool(cmd), &qmd);
   if (unlikely(result != VK_SUCCESS))
      return result;

   list_addtail(&qmd->link, &cmd->owned_qmd);

   *addr = qmd->addr;
   *ptr = qmd->map;

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
nvk_BeginCommandBuffer(VkCommandBuffer commandBuffer,
                       const VkCommandBufferBeginInfo *pBeginInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);
   VkQueueFlags queue_flags = nvk_cmd_buffer_queue_flags(cmd);

   nvk_reset_cmd_buffer(&cmd->vk, 0);
   vk_command_buffer_begin(&cmd->vk, pBeginInfo);
#if NVK_HOST_PUSH
   cmd->simultaneous_use =
      (pBeginInfo->flags & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT) != 0;
#endif

   if (cmd->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY)
      cmd->state.inherited_pipeline_statistics =
         pBeginInfo->pInheritanceInfo->pipelineStatistics;

   /* Give empty command buffers a NOP on an initialized subchannel.
    * Touching the copy engine first can fault on Switch.
    */
   struct nv_push *p = nvk_cmd_buffer_push(cmd, 2);
   if (queue_flags & VK_QUEUE_GRAPHICS_BIT) {
      P_MTHD(p, NV9097, NO_OPERATION);
      P_INLINE_DATA(p, 0);
   } else if (queue_flags & VK_QUEUE_COMPUTE_BIT) {
      P_MTHD(p, NV90C0, NO_OPERATION);
      P_INLINE_DATA(p, 0);
   } else {
      P_MTHD(p, NV90B5, NOP);
      P_NV90B5_NOP(p, 0);
   }

   if (queue_flags & VK_QUEUE_COMPUTE_BIT)
      nvk_cmd_buffer_begin_compute(cmd, pBeginInfo);

   if (queue_flags & VK_QUEUE_GRAPHICS_BIT)
      nvk_cmd_buffer_begin_graphics(cmd, pBeginInfo);

   return VK_SUCCESS;
}

static void
flush_mem_list(struct nvk_cmd_buffer *cmd, struct list_head *mem_list)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   list_for_each_entry_safe(struct nvk_cmd_mem, mem, mem_list, link)
      nvk_cmd_mem_flush(dev, mem);
}

VKAPI_ATTR VkResult VKAPI_CALL
nvk_EndCommandBuffer(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

#ifdef HAVE_SWITCH_PLATFORM
   /* A barrier at the end of one command buffer may synchronize a consumer
    * in a later command buffer.  Keep that cross-buffer case conservative;
    * the common in-buffer case is still deferred to its first real consumer.
    */
   nvk_cmd_buffer_switch_flush_pending_mme_sync(cmd);
#endif

   nvk_cmd_buffer_flush_push(cmd, false);

   /* We only need to flush the memory objects we own because, if there are
    * secondaries, they will have been flushed in their EndCommandBuffer()
    * call.
    */
   flush_mem_list(cmd, &cmd->owned_mem);
   flush_mem_list(cmd, &cmd->owned_gart_mem);

   return vk_command_buffer_end(&cmd->vk);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdExecuteCommands(VkCommandBuffer commandBuffer,
                       uint32_t commandBufferCount,
                       const VkCommandBuffer *pCommandBuffers)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   if (commandBufferCount == 0)
      return;

#ifdef HAVE_SWITCH_PLATFORM
   /* A secondary may begin with an indirect consumer.  Its recorded pushes
    * cannot observe pending primary state, so close that boundary first.
    */
   nvk_cmd_buffer_switch_flush_pending_mme_sync(cmd);
#endif

   nvk_cmd_buffer_flush_push(cmd, false);

   for (uint32_t i = 0; i < commandBufferCount; i++) {
      VK_FROM_HANDLE(nvk_cmd_buffer, other, pCommandBuffers[i]);

      /* We only need to copy the pushes.  We do not copy the
       * nvk_cmd_buffer::bos because that tracks ownership.  Instead, we
       * depend on the app to not discard secondaries while they are used by a
       * primary.  The Vulkan 1.3.227 spec for vkFreeCommandBuffers() says:
       *
       *    "Any primary command buffer that is in the recording or executable
       *    state and has any element of pCommandBuffers recorded into it,
       *    becomes invalid."
       *
       * In other words, if the secondary command buffer ever goes away, this
       * command buffer is invalid and the only thing the client can validly
       * do with it is reset it.  vkResetCommandPool() has similar language.
       */
      util_dynarray_append_dynarray(&cmd->pushes, &other->pushes);
#ifdef HAVE_SWITCH_PLATFORM
      assert(!other->switch_mme_sync_pending);
#endif

      cmd->prev_subc = nvk_cmd_buffer_last_subchannel(other);
   }

   /* From the Vulkan 1.3.275 spec:
    *
    *    "When secondary command buffer(s) are recorded to execute on a
    *    primary command buffer, the secondary command buffer inherits no
    *    state from the primary command buffer, and all state of the primary
    *    command buffer is undefined after an execute secondary command buffer
    *    command is recorded. There is one exception to this rule - if the
    *    primary command buffer is inside a render pass instance, then the
    *    render pass and subpass state is not disturbed by executing secondary
    *    command buffers. For state dependent commands (such as draws and
    *    dispatches), any state consumed by those commands must not be
    *    undefined."
    *
    * Therefore, it's the client's job to reset all the state in the primary
    * after the secondary executes.  However, if we're doing any internal
    * dirty tracking, we may miss the fact that a secondary has messed with
    * GPU state if we don't invalidate all our internal tracking.
   */
   nvk_cmd_invalidate_graphics_state(cmd);
   nvk_cmd_invalidate_compute_state(cmd);
}

enum nvk_barrier {
   NVK_BARRIER_WFI                        = 1 << 0,
   NVK_BARRIER_FLUSH_SHADER_DATA          = 1 << 1,
   NVK_BARRIER_INVALIDATE_SHADER_DATA     = 1 << 2,
   NVK_BARRIER_INVALIDATE_TEX_DATA        = 1 << 3,
   NVK_BARRIER_INVALIDATE_CONSTANT        = 1 << 4,
   NVK_BARRIER_INVALIDATE_MME_DATA        = 1 << 5,
   NVK_BARRIER_INVALIDATE_QMD_DATA        = 1 << 6,
   NVK_BARRIER_INVALIDATE_RASTER_CACHE    = 1 << 7,
   NVK_BARRIER_HOST_WFI_INVALIDATE_SYSMEM = 1 << 8,
   NVK_BARRIER_HOST_WFI_FLUSH_SYSMEM      = 1 << 9,
};

#ifdef HAVE_SWITCH_PLATFORM
#define NVK_SWITCH_MME_ACCESS_FLAGS \
   (VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | \
    VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_READ_BIT_EXT | \
    VK_ACCESS_2_CONDITIONAL_RENDERING_READ_BIT_EXT | \
    VK_ACCESS_2_DESCRIPTOR_BUFFER_READ_BIT_EXT)

enum nvk_switch_barrier_resource {
   NVK_SWITCH_BARRIER_MEMORY,
   NVK_SWITCH_BARRIER_BUFFER,
   NVK_SWITCH_BARRIER_IMAGE,
};

/* MEMORY_READ expansion can include buffer-only accesses. Filter accesses
 * incompatible with the resource type or buffer usage.
 */
static VkAccessFlags2
nvk_switch_filter_mme_dst_access(VkPipelineStageFlags2 stages,
                                 VkAccessFlags2 access,
                                 enum nvk_switch_barrier_resource resource,
                                 VkBufferUsageFlags2KHR buffer_usage)
{
   stages = vk_expand_dst_stage_flags2(stages);
   access = vk_filter_dst_access_flags2(stages, access);

   const VkAccessFlags2 requested = access & NVK_SWITCH_MME_ACCESS_FLAGS;
   if (requested == 0)
      return access;

   VkAccessFlags2 allowed = requested;
   switch (resource) {
   case NVK_SWITCH_BARRIER_MEMORY:
      break;

   case NVK_SWITCH_BARRIER_IMAGE:
      allowed = 0;
      break;

   case NVK_SWITCH_BARRIER_BUFFER: {
      VkAccessFlags2 usage_access = 0;

      if (buffer_usage & VK_BUFFER_USAGE_2_INDIRECT_BUFFER_BIT_KHR)
         usage_access |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;

      if (buffer_usage &
          VK_BUFFER_USAGE_2_TRANSFORM_FEEDBACK_COUNTER_BUFFER_BIT_EXT)
         usage_access |= VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_READ_BIT_EXT;

      if (buffer_usage & VK_BUFFER_USAGE_2_CONDITIONAL_RENDERING_BIT_EXT)
         usage_access |= VK_ACCESS_2_CONDITIONAL_RENDERING_READ_BIT_EXT;

      if (buffer_usage &
          (VK_BUFFER_USAGE_2_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT |
           VK_BUFFER_USAGE_2_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT |
           VK_BUFFER_USAGE_2_PUSH_DESCRIPTORS_DESCRIPTOR_BUFFER_BIT_EXT))
         usage_access |= VK_ACCESS_2_DESCRIPTOR_BUFFER_READ_BIT_EXT;

      allowed &= usage_access;
      break;
   }
   }

   return (access & ~NVK_SWITCH_MME_ACCESS_FLAGS) | allowed;
}
#endif

static enum nvk_barrier
nvk_barrier_flushes_waits(VkPipelineStageFlags2 stages,
                          VkAccessFlags2 access)
{
   stages = vk_expand_src_stage_flags2(stages);
   access = vk_filter_src_access_flags2(stages, access);

   enum nvk_barrier barriers = 0;

   if (stages &
       vk_expand_pipeline_stage_flags2(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT))
      barriers |= NVK_BARRIER_WFI;

   if (access & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
      barriers |= NVK_BARRIER_FLUSH_SHADER_DATA;

   /* Copies of buffers are done by shaders and so is vkCmdFillBuffer(), which
    * is one of the clear commands.
    */
   if ((access & VK_ACCESS_2_TRANSFER_WRITE_BIT) &&
       (stages & (VK_PIPELINE_STAGE_2_COPY_BIT |
                  VK_PIPELINE_STAGE_2_CLEAR_BIT)))
      barriers |= NVK_BARRIER_FLUSH_SHADER_DATA;

   if (access & VK_ACCESS_2_COMMAND_PREPROCESS_WRITE_BIT_EXT)
      barriers |= NVK_BARRIER_FLUSH_SHADER_DATA;

   if (access & VK_ACCESS_2_HOST_WRITE_BIT)
      barriers |= NVK_BARRIER_HOST_WFI_FLUSH_SYSMEM;

   return barriers;
}

static enum nvk_barrier
nvk_barrier_invalidates(VkPipelineStageFlags2 stages,
                        VkAccessFlags2 access)
{
   stages = vk_expand_dst_stage_flags2(stages);
   access = vk_filter_dst_access_flags2(stages, access);

   enum nvk_barrier barriers = 0;

   if (access & (VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT |
                 VK_ACCESS_2_TRANSFORM_FEEDBACK_COUNTER_READ_BIT_EXT |
                 VK_ACCESS_2_CONDITIONAL_RENDERING_READ_BIT_EXT |
                 VK_ACCESS_2_DESCRIPTOR_BUFFER_READ_BIT_EXT))
      barriers |= NVK_BARRIER_INVALIDATE_MME_DATA;

   if (access & VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT)
      barriers |= NVK_BARRIER_INVALIDATE_CONSTANT |
                  NVK_BARRIER_INVALIDATE_QMD_DATA;

   if (access & (VK_ACCESS_2_UNIFORM_READ_BIT |
                 VK_ACCESS_2_DESCRIPTOR_BUFFER_READ_BIT_EXT))
      barriers |= NVK_BARRIER_INVALIDATE_SHADER_DATA |
                  NVK_BARRIER_INVALIDATE_CONSTANT;

   if (access & (VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT |
                 VK_ACCESS_2_SHADER_SAMPLED_READ_BIT))
      barriers |= NVK_BARRIER_INVALIDATE_TEX_DATA;

   if (access & VK_ACCESS_2_SHADER_STORAGE_READ_BIT)
      barriers |= NVK_BARRIER_INVALIDATE_SHADER_DATA;

   if ((access & VK_ACCESS_2_TRANSFER_READ_BIT) &&
       (stages & (VK_PIPELINE_STAGE_2_RESOLVE_BIT |
                  VK_PIPELINE_STAGE_2_BLIT_BIT)))
      barriers |= NVK_BARRIER_INVALIDATE_TEX_DATA;

   if ((access & VK_ACCESS_2_TRANSFER_READ_BIT) &&
       (stages & VK_PIPELINE_STAGE_2_COPY_BIT))
      barriers |= NVK_BARRIER_INVALIDATE_TEX_DATA |
                  NVK_BARRIER_INVALIDATE_SHADER_DATA;

   if (access & VK_ACCESS_2_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR)
      barriers |= NVK_BARRIER_INVALIDATE_RASTER_CACHE;

   if (access & (VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT))
      barriers |= NVK_BARRIER_HOST_WFI_FLUSH_SYSMEM;

   return barriers;
}

typedef enum nvk_barrier (*nvk_barrier_func)(VkPipelineStageFlags2 stages,
                                             VkAccessFlags2 access);

static ALWAYS_INLINE enum nvk_barrier
nvk_recall_barriers(struct nvk_barrier_memo *memos, nvk_barrier_func func,
                    VkPipelineStageFlags2 stages, VkAccessFlags2 access)
{
   /* Both have few bits set, and often the same ones */
   const uint64_t hash =
      (stages ^ (access << 23 | access >> 41)) * UINT64_C(0x9e3779b97f4a7c15);
   struct nvk_barrier_memo *memo = &memos[hash >> (64 - NVK_BARRIER_MEMOS_LOG2)];

   if (unlikely(memo->stages != stages || memo->access != access)) {
      *memo = (struct nvk_barrier_memo) {
         .stages = stages,
         .access = access,
         .barriers = func(stages, access),
      };
   }

   return memo->barriers;
}

static inline enum nvk_barrier
nvk_cmd_flushes_waits(struct nvk_cmd_buffer *cmd,
                      VkPipelineStageFlags2 stages, VkAccessFlags2 access)
{
   return nvk_recall_barriers(cmd->flush_memos, nvk_barrier_flushes_waits,
                              stages, access);
}

static inline enum nvk_barrier
nvk_cmd_invalidates(struct nvk_cmd_buffer *cmd,
                    VkPipelineStageFlags2 stages, VkAccessFlags2 access)
{
   return nvk_recall_barriers(cmd->invalidate_memos, nvk_barrier_invalidates,
                              stages, access);
}

void
nvk_cmd_flush_wait_dep(struct nvk_cmd_buffer *cmd,
                       const VkDependencyInfo *dep,
                       bool wait)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   VkQueueFlags queue_flags = nvk_cmd_buffer_queue_flags(cmd);
   enum nvkmd_engines engines =
      nvk_queue_engines_from_queue_flags(queue_flags);

   enum nvk_barrier barriers = 0;

   /* For asymmetric, we don't know what the access flags will be yet.
    * Handle this by setting access to everything.
    */
   if (dep->dependencyFlags & VK_DEPENDENCY_ASYMMETRIC_EVENT_BIT_KHR) {
      /* VUID-vkCmdSetEvent2-dependencyFlags-10785, 10786, 10787 */
      assert(dep->memoryBarrierCount == 1 &&
             dep->bufferMemoryBarrierCount == 0 &&
             dep->imageMemoryBarrierCount == 0);

      const VkMemoryBarrier2 *bar = &dep->pMemoryBarriers[0];
      barriers |= nvk_cmd_flushes_waits(cmd, bar->srcStageMask,
                                        VK_ACCESS_2_MEMORY_READ_BIT |
                                        VK_ACCESS_2_MEMORY_WRITE_BIT);
   }

   for (uint32_t i = 0; i < dep->memoryBarrierCount; i++) {
      const VkMemoryBarrier2 *bar = &dep->pMemoryBarriers[i];
      barriers |= nvk_cmd_flushes_waits(cmd, bar->srcStageMask,
                                        bar->srcAccessMask);
   }

   for (uint32_t i = 0; i < dep->bufferMemoryBarrierCount; i++) {
      const VkBufferMemoryBarrier2 *bar = &dep->pBufferMemoryBarriers[i];
      barriers |= nvk_cmd_flushes_waits(cmd, bar->srcStageMask,
                                        bar->srcAccessMask);

      if (bar->srcQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT)
         barriers |= NVK_BARRIER_HOST_WFI_INVALIDATE_SYSMEM;
   }

   for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 *bar = &dep->pImageMemoryBarriers[i];
      barriers |= nvk_cmd_flushes_waits(cmd, bar->srcStageMask,
                                        bar->srcAccessMask);

      if (bar->srcQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT)
         barriers |= NVK_BARRIER_HOST_WFI_INVALIDATE_SYSMEM;
   }

   if (!(engines & (NVKMD_ENGINE_3D | NVKMD_ENGINE_COMPUTE)))
      barriers &= ~NVK_BARRIER_FLUSH_SHADER_DATA;

   if (!barriers)
      return;

   if (barriers & NVK_BARRIER_FLUSH_SHADER_DATA) {
      struct nv_push *p = nvk_cmd_buffer_push(cmd, 2);

      /* This is also implicitly a WFI */
      if (nvk_cmd_buffer_last_subchannel(cmd) == SUBC_NVA097) {
         P_IMMD(p, NVA097, INVALIDATE_SHADER_CACHES, {
            .data = DATA_TRUE,
            .flush_data = FLUSH_DATA_TRUE,
         });
      } else {
         P_IMMD(p, NVA0C0, INVALIDATE_SHADER_CACHES, {
            .data = DATA_TRUE,
            .flush_data = FLUSH_DATA_TRUE,
         });
      }
   } else if ((barriers & NVK_BARRIER_WFI) && wait) {
      /* If this comes from a vkCmdSetEvent, we don't need to wait
       *
       * We only need to WFI on a single channel. The others will implicitly get
       * a WFI from the channel switch.
       */
      switch (nvk_cmd_buffer_last_subchannel(cmd)) {
      case SUBC_NV9097: {
         struct nv_push *p = nvk_cmd_buffer_push(cmd, 2);
         P_IMMD(p, NV9097, WAIT_FOR_IDLE, 0);
         break;
      }
      case SUBC_NV90C0: {
         struct nv_push *p = nvk_cmd_buffer_push(cmd, 2);
         P_IMMD(p, NVA0C0, WAIT_FOR_IDLE, 0);
         break;
      }
      default:
         assert(!"Unknown subc");
         FALLTHROUGH;
      case SUBC_NV90B5: {
         struct nv_push *p = nvk_cmd_buffer_push(cmd, 5);
         P_MTHD(p, NV90B5, LINE_LENGTH_IN);
         P_NV90B5_LINE_LENGTH_IN(p, 0);
         P_NV90B5_LINE_COUNT(p, 0);

         P_IMMD(p, NV90B5, LAUNCH_DMA, {
            .data_transfer_type = DATA_TRANSFER_TYPE_NON_PIPELINED,
            .multi_line_enable = false,
            .flush_enable = FLUSH_ENABLE_TRUE,
            /* Note: FLUSH_TYPE=SYS implicitly for NVC3B5+ */
            .src_memory_layout = SRC_MEMORY_LAYOUT_PITCH,
            .dst_memory_layout = DST_MEMORY_LAYOUT_PITCH,
            .remap_enable = REMAP_ENABLE_TRUE,
         });
         break;
      }
      }
   }

   if (barriers & NVK_BARRIER_HOST_WFI_INVALIDATE_SYSMEM) {
      struct nv_push *p = nvk_cmd_buffer_push(cmd, 8);
      uint32_t last_subchannel = nvk_cmd_buffer_last_subchannel(cmd);

      if (nvk_cls_eng3d(&pdev->info) >= HOPPER_A) {
         __push_immd(p, last_subchannel, NVC86F_WFI, 0);
         __push_mthd(p, last_subchannel, NVC86F_MEM_OP_A);
         P_NVC86F_MEM_OP_A(p, {});
         P_NVC86F_MEM_OP_B(p, 0);
         P_NVC86F_MEM_OP_C(p, { .membar_type = 0 });
         P_NVC86F_MEM_OP_D(p, { .operation = OPERATION_MEMBAR });
      } else {
         nvk_push_legacy_host_wfi(p, last_subchannel);
      }

#if !NVK_WDDM_STREAM
      /* MEM_OP_D/MEM_OP_B (< 0x100) are privileged host operations rejected
       * by the GM20B WDDM command-stream validator; unified SoC DRAM relies on
       * the host WFI and engine cache invalidations emitted around this block.
       */
      if (nvk_cls_eng3d(&pdev->info) >= MAXWELL_B) {
         __push_mthd(p, last_subchannel, NVC86F_MEM_OP_D);
         P_NVC86F_MEM_OP_D(p, {.operation = OPERATION_L2_SYSMEM_INVALIDATE});
      } else {
         __push_mthd(p, last_subchannel, NV906F_MEM_OP_B);
         P_NV906F_MEM_OP_B(p, {.operation = OPERATION_L2_SYSMEM_INVALIDATE});
      }
#endif
   }
}

void
nvk_cmd_invalidate_deps(struct nvk_cmd_buffer *cmd,
                        uint32_t dep_count,
                        const VkDependencyInfo *deps)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   enum nvk_barrier barriers = 0;

   for (uint32_t d = 0; d < dep_count; d++) {
      const VkDependencyInfo *dep = &deps[d];

      for (uint32_t i = 0; i < dep->memoryBarrierCount; i++) {
         const VkMemoryBarrier2 *bar = &dep->pMemoryBarriers[i];
         VkAccessFlags2 dst_access = bar->dstAccessMask;
#ifdef HAVE_SWITCH_PLATFORM
         dst_access = nvk_switch_filter_mme_dst_access(
            bar->dstStageMask, dst_access,
            NVK_SWITCH_BARRIER_MEMORY, 0);
#endif
         barriers |= nvk_cmd_invalidates(cmd, bar->dstStageMask, dst_access);
      }

      for (uint32_t i = 0; i < dep->bufferMemoryBarrierCount; i++) {
         const VkBufferMemoryBarrier2 *bar = &dep->pBufferMemoryBarriers[i];
         VkAccessFlags2 dst_access = bar->dstAccessMask;
#ifdef HAVE_SWITCH_PLATFORM
         VK_FROM_HANDLE(nvk_buffer, buffer, bar->buffer);
         dst_access = nvk_switch_filter_mme_dst_access(
            bar->dstStageMask, dst_access,
            NVK_SWITCH_BARRIER_BUFFER, buffer->vk.usage);
#endif
         barriers |= nvk_cmd_invalidates(cmd, bar->dstStageMask, dst_access);

         if (bar->dstQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT)
            barriers |= NVK_BARRIER_HOST_WFI_FLUSH_SYSMEM;
      }

      for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; i++) {
         const VkImageMemoryBarrier2 *bar = &dep->pImageMemoryBarriers[i];
         VkAccessFlags2 dst_access = bar->dstAccessMask;
#ifdef HAVE_SWITCH_PLATFORM
         dst_access = nvk_switch_filter_mme_dst_access(
            bar->dstStageMask, dst_access,
            NVK_SWITCH_BARRIER_IMAGE, 0);
#endif
         barriers |= nvk_cmd_invalidates(cmd, bar->dstStageMask, dst_access);

         if (bar->dstQueueFamilyIndex == VK_QUEUE_FAMILY_FOREIGN_EXT)
            barriers |= NVK_BARRIER_HOST_WFI_FLUSH_SYSMEM;

      }
   }

   VkQueueFlags queue_flags = nvk_cmd_buffer_queue_flags(cmd);
   enum nvkmd_engines engines =
      nvk_queue_engines_from_queue_flags(queue_flags);

   if (!(engines & (NVKMD_ENGINE_3D | NVKMD_ENGINE_COMPUTE)))
      barriers &= ~(NVK_BARRIER_INVALIDATE_TEX_DATA |
                    NVK_BARRIER_INVALIDATE_RASTER_CACHE |
                    NVK_BARRIER_INVALIDATE_SHADER_DATA |
                    NVK_BARRIER_INVALIDATE_CONSTANT |
                    NVK_BARRIER_INVALIDATE_MME_DATA);

   if (!(engines & NVKMD_ENGINE_COMPUTE))
      barriers &= ~NVK_BARRIER_INVALIDATE_QMD_DATA;

#ifdef HAVE_SWITCH_PLATFORM
   if ((barriers & NVK_BARRIER_INVALIDATE_MME_DATA) &&
       nvk_cls_eng3d(&pdev->info) < HOPPER_A) {
      nvk_cmd_buffer_switch_defer_mme_sync(cmd);
      barriers &= ~NVK_BARRIER_INVALIDATE_MME_DATA;
   }
#endif

   if (!barriers)
      return;

   struct nv_push *p = nvk_cmd_buffer_push(cmd, 32);

   if (barriers & NVK_BARRIER_INVALIDATE_TEX_DATA) {
      if (nvk_cls_eng3d(&pdev->info) >= MAXWELL_A) {
         if (nvk_cmd_buffer_last_subchannel(cmd) == SUBC_NVA097) {
            P_IMMD(p, NVA097, INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, {
               .lines = LINES_ALL,
            });
         } else {
            P_IMMD(p, NVA0C0, INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, {
               .lines = LINES_ALL,
            });
         }
      } else {
         /* On Kepler, the _NO_WFI form doesn't appear to actually work
          * properly.  It exists in the headers but it doesn't fully
          * invalidate everything.  Even doing a full WFI before hand isn't
          * sufficient.
          */
         if (nvk_cmd_buffer_last_subchannel(cmd) == SUBC_NVA097) {
            P_IMMD(p, NVA097, INVALIDATE_TEXTURE_DATA_CACHE, {
               .lines = LINES_ALL,
            });
         } else {
            P_IMMD(p, NVA0C0, INVALIDATE_TEXTURE_DATA_CACHE, {
               .lines = LINES_ALL,
            });
         }
      }
   }

   if (barriers & NVK_BARRIER_INVALIDATE_RASTER_CACHE &&
       dev->vk.enabled_features.pipelineFragmentShadingRate)
      P_IMMD(p, NVC597, INVALIDATE_RASTER_CACHE_NO_WFI, 0);

   if (barriers & (NVK_BARRIER_INVALIDATE_SHADER_DATA |
                   NVK_BARRIER_INVALIDATE_CONSTANT)) {
      if (nvk_cmd_buffer_last_subchannel(cmd) == SUBC_NVA097) {
         P_IMMD(p, NVA097, INVALIDATE_SHADER_CACHES_NO_WFI, {
            .global_data = (barriers & NVK_BARRIER_INVALIDATE_SHADER_DATA) != 0,
            .constant = (barriers & NVK_BARRIER_INVALIDATE_CONSTANT) != 0,
         });
      } else {
         P_IMMD(p, NVA0C0, INVALIDATE_SHADER_CACHES_NO_WFI, {
            .global_data = (barriers & NVK_BARRIER_INVALIDATE_SHADER_DATA) != 0,
            .constant = (barriers & NVK_BARRIER_INVALIDATE_CONSTANT) != 0,
         });
      }
   }

   if (barriers & NVK_BARRIER_HOST_WFI_FLUSH_SYSMEM) {
      uint32_t last_subchannel = nvk_cmd_buffer_last_subchannel(cmd);
      if (nvk_cls_eng3d(&pdev->info) >= HOPPER_A) {
         __push_immd(p, last_subchannel, NVC86F_WFI, 0);
         __push_mthd(p, last_subchannel, NVC86F_MEM_OP_A);
         P_NVC86F_MEM_OP_A(p, {});
         P_NVC86F_MEM_OP_B(p, 0);
         P_NVC86F_MEM_OP_C(p, { .membar_type = 0 });
         P_NVC86F_MEM_OP_D(p, { .operation = OPERATION_MEMBAR });
      } else {
         nvk_push_legacy_host_wfi(p, last_subchannel);
      }
   }

   if (barriers & (NVK_BARRIER_INVALIDATE_MME_DATA)) {
      if (nvk_cls_eng3d(&pdev->info) >= HOPPER_A) {
         /* take from the open kernel watchdog handling, might be overkill */
         P_IMMD(p, NVC86F, WFI, 0);
         P_MTHD(p, NVC86F, MEM_OP_A);
         P_NVC86F_MEM_OP_A(p, {});
         P_NVC86F_MEM_OP_B(p, 0);
         P_NVC86F_MEM_OP_C(p, { .membar_type = 0 });
         P_NVC86F_MEM_OP_D(p, { .operation = OPERATION_MEMBAR });

      } else {
         nvk_push_legacy_host_wfi(p, SUBC_NV9097);

         if (nvk_cls_eng3d(&pdev->info) >= TURING_A)
            P_IMMD(p, NVC597, MME_DMA_SYSMEMBAR, 0);
      }
   }

   if ((barriers & NVK_BARRIER_INVALIDATE_QMD_DATA) &&
       nvk_cls_compute(&pdev->info) >= MAXWELL_COMPUTE_B)
      P_IMMD(p, NVB1C0, INVALIDATE_SKED_CACHES, 0);
}

void
nvk_cmd_image_layout_transition(struct nvk_cmd_buffer *cmd,
                                const VkDependencyInfo *dep)
{
   bool initialized_zcull = false;
   for (uint32_t i = 0; i < dep->imageMemoryBarrierCount; i++) {
      const VkImageMemoryBarrier2 *bar = &dep->pImageMemoryBarriers[i];
      if (bar->oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
          bar->newLayout != VK_IMAGE_LAYOUT_UNDEFINED &&
          (bar->subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)) {
         VK_FROM_HANDLE(nvk_image, image, bar->image);
         /*
          * zcull hardware kills the context if we try to LOAD_ZCULL on garbage
          * data. Handle this by initializing the zcull data to zero.
          */
         if (image->zcull.addr != 0) {
            nvk_cmd_fill_memory_ce(cmd, image->zcull.addr, image->zcull.nil.size_B, 0);
            initialized_zcull = true;
         }
      }
   }

   if (initialized_zcull) {
      /* Finish pipelined fills before a subsequent LOAD_ZCULL can read them. */
      struct nv_push *p = nvk_cmd_buffer_push(cmd, 5);
      P_MTHD(p, NV90B5, LINE_LENGTH_IN);
      P_NV90B5_LINE_LENGTH_IN(p, 0);
      P_NV90B5_LINE_COUNT(p, 0);
      P_IMMD(p, NV90B5, LAUNCH_DMA, {
         .data_transfer_type = DATA_TRANSFER_TYPE_NON_PIPELINED,
         .multi_line_enable = false,
         .flush_enable = FLUSH_ENABLE_TRUE,
         .src_memory_layout = SRC_MEMORY_LAYOUT_PITCH,
         .dst_memory_layout = DST_MEMORY_LAYOUT_PITCH,
         .remap_enable = REMAP_ENABLE_TRUE,
      });
   }
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdPipelineBarrier2(VkCommandBuffer commandBuffer,
                        const VkDependencyInfo *pDependencyInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   nvk_cmd_flush_wait_dep(cmd, pDependencyInfo, true);
   nvk_cmd_image_layout_transition(cmd, pDependencyInfo);
   nvk_cmd_invalidate_deps(cmd, 1, pDependencyInfo);
}

/** Leaves the shader to the next draw or dispatch
 *
 * Returns false if there is no memory for its calls and spills.
 */
static inline bool
nvk_cmd_bind_shader(struct nvk_cmd_buffer *cmd, mesa_shader_stage stage,
                    struct vk_shader *vk_shader)
{
   struct nvk_shader *shader = container_of(vk_shader, struct nvk_shader, vk);
   const bool compute = stage == MESA_SHADER_COMPUTE ||
                        stage == MESA_SHADER_KERNEL;

   /* Usually true for the stages which nobody uses */
   if (!compute && cmd->state.gfx.shaders[stage] == shader)
      return true;

   if (shader != NULL && (shader->info.slm_size | shader->info.crs_size)) {
      VkResult result = nvk_device_ensure_slm(nvk_cmd_buffer_device(cmd),
                                              shader->info.slm_size,
                                              shader->info.crs_size);
      if (result != VK_SUCCESS) {
         vk_command_buffer_set_error(&cmd->vk, result);
         return false;
      }
   }

   if (compute)
      nvk_cmd_bind_compute_shader(cmd, shader);
   else
      nvk_cmd_bind_graphics_shader(cmd, stage, shader);

   return true;
}

void
nvk_cmd_bind_shaders(struct vk_command_buffer *vk_cmd,
                     uint32_t stage_count,
                     const mesa_shader_stage *stages,
                     struct vk_shader ** const shaders)
{
   struct nvk_cmd_buffer *cmd = container_of(vk_cmd, struct nvk_cmd_buffer, vk);

   for (uint32_t i = 0; i < stage_count; i++) {
      if (!nvk_cmd_bind_shader(cmd, stages[i], shaders[i]))
         return;
   }
}

/* Does what vk_common_CmdBindShadersEXT() does without making lists first */
VKAPI_ATTR void VKAPI_CALL
nvk_CmdBindShadersEXT(VkCommandBuffer commandBuffer,
                      uint32_t stageCount,
                      const VkShaderStageFlagBits *pStages,
                      const VkShaderEXT *pShaders)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   VkShaderStageFlags stages = 0;
   for (uint32_t i = 0; i < stageCount; i++)
      stages |= pStages[i];

   if (stages & cmd->vk.pipeline_shader_stages)
      vk_cmd_unbind_pipelines_for_stages(&cmd->vk, stages);
   if (stages & ~VK_SHADER_STAGE_COMPUTE_BIT)
      vk_cmd_set_rp_attachments(&cmd->vk, ~0);

   for (uint32_t i = 0; i < stageCount; i++) {
      if (!nvk_cmd_bind_shader(cmd, vk_to_mesa_shader_stage(pStages[i]),
                               pShaders == NULL ? NULL :
                               vk_shader_from_handle(pShaders[i])))
         return;
   }
}

#define NVK_VK_GRAPHICS_STAGE_BITS (VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT)

/** Tells the next draw that sets may resolve to other buffers
 *
 * Which slots that concerns depends on the shaders it uses.  They may not be
 * bound yet.
 */
static inline void
nvk_descriptor_state_dirty_sets(struct nvk_descriptor_state *desc,
                                uint32_t sets)
{
   desc->sets_dirty |= sets;
   desc->flush |= NVK_DESCRIPTOR_FLUSH_CBUFS;
}

void
nvk_cmd_dirty_cbufs_for_descriptors(struct nvk_cmd_buffer *cmd,
                                    VkShaderStageFlags stages,
                                    uint32_t sets_start, uint32_t sets_end)
{
   if (stages & NVK_VK_GRAPHICS_STAGE_BITS) {
      nvk_descriptor_state_dirty_sets(&cmd->state.gfx.descriptors,
                                      BITFIELD_RANGE(sets_start,
                                                     sets_end - sets_start));
   }
}

void
nvk_descriptor_state_set_dynamic_starts(struct nvk_descriptor_state *desc,
                                        const uint8_t starts[NVK_MAX_SETS])
{
   struct nvk_root_descriptor_table *root =
      (struct nvk_root_descriptor_table *)desc->root;

   if (desc->tracking.starts_known &&
       memcmp(root->set_dynamic_buffer_start, starts,
              sizeof(root->set_dynamic_buffer_start)) == 0)
      return;

   memcpy(root->set_dynamic_buffer_start, starts,
          sizeof(root->set_dynamic_buffer_start));
   desc->tracking.starts_known = true;
   desc->tracking.starts_stale = true;
   if (desc->reads.dynamic_starts)
      desc->flush |= NVK_DESCRIPTOR_FLUSH_ROOT;
}

void
nvk_descriptor_state_set_push(struct nvk_descriptor_state *desc,
                              uint32_t offset, uint32_t size, const void *data)
{
   struct nvk_root_descriptor_table *root =
      (struct nvk_root_descriptor_table *)desc->root;
   const uint32_t end = offset + size;
   assert(end <= sizeof(root->push));
   if (unlikely(size == 0))
      return;

   const uint32_t first = offset / NVK_ROOT_PUSH_BLOCK_SIZE;
   const uint32_t last = (end - 1) / NVK_ROOT_PUSH_BLOCK_SIZE;
   const uint32_t blocks = BITFIELD_RANGE(first, last - first + 1);
   uint32_t changed = 0;

   /* Applications push a few words for nearly every draw, so this has to be
    * short.  Storing what is there already costs less than asking first.
    */
   if (likely((offset | size) % 4 == 0)) {
      const uint8_t *src = data;
      for (uint32_t o = offset; o < end;) {
         const uint32_t block = o / NVK_ROOT_PUSH_BLOCK_SIZE;
         uint8_t *dst = &root->push[o];
         uint64_t diff;

         if (o % NVK_ROOT_PUSH_BLOCK_SIZE == 0 &&
             end - o >= NVK_ROOT_PUSH_BLOCK_SIZE) {
            uint64_t from[2], to[2];
            STATIC_ASSERT(sizeof(from) == NVK_ROOT_PUSH_BLOCK_SIZE);
            memcpy(from, src, sizeof(from));
            memcpy(to, dst, sizeof(to));
            diff = (from[0] ^ to[0]) | (from[1] ^ to[1]);
            memcpy(dst, from, sizeof(from));
            src += sizeof(from);
            o += sizeof(from);
         } else {
            uint32_t from, to;
            memcpy(&from, src, sizeof(from));
            memcpy(&to, dst, sizeof(to));
            diff = from ^ to;
            memcpy(dst, &from, sizeof(from));
            src += sizeof(from);
            o += sizeof(from);
         }

         changed |= (uint32_t)(diff != 0) << block;
      }
   } else {
      /* Not valid, but it has always worked */
      memcpy(&root->push[offset], data, size);
      changed = blocks;
   }

   const uint32_t stale = changed | (blocks & ~desc->tracking.push_known);
   desc->tracking.push_known |= stale;
   desc->tracking.push_stale |= stale;
   if (stale & desc->reads.push)
      desc->flush |= NVK_DESCRIPTOR_FLUSH_ROOT;
}

/** Puts the dynamic buffers of a set into the root table
 *
 * Returns whether any is another one than for the last draw.
 */
static bool
nvk_bind_dynamic_buffers(const struct nvk_physical_device *pdev,
                         struct nvk_descriptor_state *desc,
                         const struct nvk_descriptor_set *set,
                         const struct nvk_descriptor_set_layout *layout,
                         uint32_t start, const uint32_t *offsets)
{
   struct nvk_root_descriptor_table *root =
      (struct nvk_root_descriptor_table *)desc->root;
   const uint64_t known = desc->tracking.dynamic_known;
   const uint32_t count = layout->vk.dynamic_descriptor_count;
   uint64_t changed = 0;

   assert(start + count <= NVK_MAX_DYNAMIC_BUFFERS);
   for (uint32_t j = 0; j < count; j++) {
      union nvk_buffer_descriptor db = { };
      if (set != NULL) {
         db = set->dynamic_buffers[j];
         const uint32_t offset = offsets[j];
         if (BITSET_TEST(layout->dynamic_ubos, j) &&
             nvk_use_bindless_cbuf(&pdev->info)) {
            assert((offset & 0xf) == 0);
            if (nvk_use_bindless_cbuf_2(&pdev->info)) {
               db.cbuf2.base_addr_shift_6 += offset >> 6;
            } else {
               db.cbuf.base_addr_shift_4 += offset >> 4;
            }
         } else {
            db.addr.base_addr += offset;
         }
      }

      const uint32_t d = start + j;
      uint32_t diff = 0;
      for (uint32_t k = 0; k < 4; k++)
         diff |= root->dynamic_buffers[k][d] ^ db.values[k];

      if (diff || !(known & BITFIELD64_BIT(d))) {
         for (uint32_t k = 0; k < 4; k++)
            root->dynamic_buffers[k][d] = db.values[k];
         changed |= BITFIELD64_BIT(d);
      }
   }

   if (changed != 0) {
      desc->tracking.dynamic_known |= changed;
      desc->tracking.dynamic_stale |= changed;
      desc->dynamic_dirty |= changed;
      if (desc->reads.dynamic_buffers)
         desc->flush |= NVK_DESCRIPTOR_FLUSH_ROOT;
   }

   return (desc->dynamic_dirty & BITFIELD64_RANGE(start, count)) != 0;
}

/* Many applications do this for every draw, with sets they have just written.
 * All that costs time here is what the next draw needs to know.
 */
static void
nvk_bind_descriptor_sets(struct nvk_cmd_buffer *cmd,
                         struct nvk_descriptor_state *desc,
                         VkPipelineLayout layout,
                         uint32_t first_set, uint32_t set_count,
                         const VkDescriptorSet *sets,
                         ASSERTED uint32_t dynamic_offset_count,
                         const uint32_t *dynamic_offsets)
{
   VK_FROM_HANDLE(vk_pipeline_layout, pipeline_layout, layout);
   struct nvk_root_descriptor_table *root =
      (struct nvk_root_descriptor_table *)desc->root;

   /* Sets whose address in the root table is another one, and sets which
    * resolve to other buffers than before
    */
   uint32_t addrs_changed = 0;
   uint32_t buffers_changed = 0;
   bool starts_changed = false;

   ASSERTED const uint32_t *const all_dynamic_offsets = dynamic_offsets;
   for (uint32_t i = 0; i < set_count; ++i) {
      const uint32_t s = i + first_set;
      const uint32_t bit = BITFIELD_BIT(s);
      struct nvk_descriptor_set_binding *binding = &desc->sets[s];
      VK_FROM_HANDLE(nvk_descriptor_set, set, sets[i]);

      if (set == NULL) {
         *binding = (struct nvk_descriptor_set_binding) {
            .type = NVK_DESCRIPTOR_SET_TYPE_NONE,
            .push = binding->push,
         };
         root->sets[s] = NVK_BUFFER_ADDRESS_NULL;
         addrs_changed |= bit;
      } else if (binding->type != NVK_DESCRIPTOR_SET_TYPE_SET ||
                 binding->set != set) {
         binding->type = NVK_DESCRIPTOR_SET_TYPE_SET;
         binding->buffers_start = NVK_SET_BUFFERS_START;
         binding->buffer_count = set->buffer_count;
         binding->buffers = set->dynamic_buffers;
         binding->set = set;
         root->sets[s] = nvk_descriptor_set_addr(set);
         addrs_changed |= bit;
      }

      /* From the Vulkan 1.3.275 spec:
       *
       *    "When binding a descriptor set (see Descriptor Set Binding) to
       *    set number N...
       *
       *    If, additionally, the previously bound descriptor set for set
       *    N was bound using a pipeline layout not compatible for set N,
       *    then all bindings in sets numbered greater than N are
       *    disturbed."
       *
       * This means that, if some earlier set gets bound in such a way that
       * it changes set_dynamic_buffer_start[s], this binding is implicitly
       * invalidated.
       */
      const uint32_t start = pipeline_layout->dynamic_descriptor_offset[s];
      if (root->set_dynamic_buffer_start[s] != start) {
         root->set_dynamic_buffer_start[s] = start;
         starts_changed = true;
         buffers_changed |= bit;
      }

      if (pipeline_layout->dynamic_descriptor_sets & bit) {
         const struct nvk_descriptor_set_layout *set_layout =
            vk_to_nvk_descriptor_set_layout(pipeline_layout->set_layouts[s]);
         const struct nvk_physical_device *pdev =
            nvk_device_physical(nvk_cmd_buffer_device(cmd));
         if (nvk_bind_dynamic_buffers(pdev, desc, set, set_layout, start,
                                      dynamic_offsets))
            buffers_changed |= bit;
         if (set != NULL)
            dynamic_offsets += set_layout->vk.dynamic_descriptor_count;
      }
   }
   assert(dynamic_offsets - all_dynamic_offsets <= dynamic_offset_count);

   if (unlikely(starts_changed | !desc->tracking.starts_known)) {
      desc->tracking.starts_known = true;
      desc->tracking.starts_stale = true;
      if (desc->reads.dynamic_starts)
         desc->flush |= NVK_DESCRIPTOR_FLUSH_ROOT;
   }

   desc->tracking.sets_known |= addrs_changed;
   desc->tracking.sets_stale |= addrs_changed;
   if (addrs_changed & desc->reads.sets)
      desc->flush |= NVK_DESCRIPTOR_FLUSH_ROOT;

   buffers_changed |= addrs_changed;
   if (buffers_changed)
      nvk_descriptor_state_dirty_sets(desc, buffers_changed);
}

/* The common runtime can turn older commands into newer ones, but that costs
 * as much as the rest for some which applications use for nearly every draw.
 */
VKAPI_ATTR void VKAPI_CALL
nvk_CmdBindDescriptorSets(VkCommandBuffer commandBuffer,
                          VkPipelineBindPoint pipelineBindPoint,
                          VkPipelineLayout layout,
                          uint32_t firstSet,
                          uint32_t descriptorSetCount,
                          const VkDescriptorSet *pDescriptorSets,
                          uint32_t dynamicOffsetCount,
                          const uint32_t *pDynamicOffsets)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);
   struct nvk_descriptor_state *desc =
      pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE ?
      &cmd->state.cs.descriptors : &cmd->state.gfx.descriptors;

   nvk_bind_descriptor_sets(cmd, desc, layout, firstSet, descriptorSetCount,
                            pDescriptorSets, dynamicOffsetCount,
                            pDynamicOffsets);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdBindDescriptorSets2KHR(VkCommandBuffer commandBuffer,
                              const VkBindDescriptorSetsInfoKHR *pInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   if (pInfo->stageFlags & NVK_VK_GRAPHICS_STAGE_BITS) {
      nvk_bind_descriptor_sets(cmd, &cmd->state.gfx.descriptors,
                               pInfo->layout, pInfo->firstSet,
                               pInfo->descriptorSetCount,
                               pInfo->pDescriptorSets,
                               pInfo->dynamicOffsetCount,
                               pInfo->pDynamicOffsets);
   }

   if (pInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
      nvk_bind_descriptor_sets(cmd, &cmd->state.cs.descriptors,
                               pInfo->layout, pInfo->firstSet,
                               pInfo->descriptorSetCount,
                               pInfo->pDescriptorSets,
                               pInfo->dynamicOffsetCount,
                               pInfo->pDynamicOffsets);
   }
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdBindDescriptorBuffersEXT(VkCommandBuffer commandBuffer,
                                uint32_t bufferCount,
                                const VkDescriptorBufferBindingInfoEXT *pBindingInfos)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   for (uint32_t i = 0; i < bufferCount; i++)
      cmd->state.descriptor_buffers[i] = pBindingInfos[i].address;
}

static void
nvk_set_descriptor_buffer_offsets(struct nvk_cmd_buffer *cmd,
                                  struct nvk_descriptor_state *desc,
                                  const VkSetDescriptorBufferOffsetsInfoEXT *info)
{
   VK_FROM_HANDLE(vk_pipeline_layout, pipeline_layout, info->layout);

   for (uint32_t i = 0; i < info->setCount; ++i) {
      const uint32_t s = i + info->firstSet;

      desc->sets[s].type = NVK_DESCRIPTOR_SET_TYPE_BUFFER;
      desc->sets[s].set = NULL;
      desc->sets[s].buffer_count = 0;

      struct nvk_buffer_address set_addr;
      if (pipeline_layout->set_layouts[s] != NULL) {
         const struct nvk_descriptor_set_layout *set_layout =
            vk_to_nvk_descriptor_set_layout(pipeline_layout->set_layouts[s]);
         assert(set_layout->flags &
                VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);

         const uint64_t buffer_base_addr =
            cmd->state.descriptor_buffers[info->pBufferIndices[i]];

         set_addr = (struct nvk_buffer_address) {
            .base_addr = buffer_base_addr + info->pOffsets[i],
            .size = set_layout->max_buffer_size,
         };
      } else {
         set_addr = NVK_BUFFER_ADDRESS_NULL;
      }
      nvk_descriptor_state_set_addr(desc, s, set_addr);
   }

   nvk_cmd_dirty_cbufs_for_descriptors(cmd, info->stageFlags,
                                       info->firstSet,
                                       info->firstSet + info->setCount);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdSetDescriptorBufferOffsets2EXT(VkCommandBuffer commandBuffer,
                                      const VkSetDescriptorBufferOffsetsInfoEXT *pInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   if (pInfo->stageFlags & NVK_VK_GRAPHICS_STAGE_BITS) {
      nvk_set_descriptor_buffer_offsets(cmd, &cmd->state.gfx.descriptors,
                                        pInfo);
   }

   if (pInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
      nvk_set_descriptor_buffer_offsets(cmd, &cmd->state.cs.descriptors,
                                        pInfo);
   }
}

static void
nvk_bind_embedded_samplers(struct nvk_cmd_buffer *cmd,
                           struct nvk_descriptor_state *desc,
                           const VkBindDescriptorBufferEmbeddedSamplersInfoEXT *info)
{
   VK_FROM_HANDLE(vk_pipeline_layout, pipeline_layout, info->layout);
   const struct nvk_descriptor_set_layout *set_layout =
      vk_to_nvk_descriptor_set_layout(pipeline_layout->set_layouts[info->set]);

   struct nvk_buffer_address set_addr = {
      .base_addr = set_layout->embedded_samplers_addr,
      .size = set_layout->non_variable_descriptor_buffer_size,
   };
   /* This replaces whatever was bound, as far as the next bind of a real set
    * is concerned.
    */
   desc->sets[info->set].type = NVK_DESCRIPTOR_SET_TYPE_BUFFER;
   desc->sets[info->set].set = NULL;
   desc->sets[info->set].buffer_count = 0;
   nvk_descriptor_state_set_addr(desc, info->set, set_addr);
   nvk_descriptor_state_dirty_sets(desc, BITFIELD_BIT(info->set));
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdBindDescriptorBufferEmbeddedSamplers2EXT(
    VkCommandBuffer commandBuffer,
    const VkBindDescriptorBufferEmbeddedSamplersInfoEXT *pInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   if (pInfo->stageFlags & NVK_VK_GRAPHICS_STAGE_BITS) {
      nvk_bind_embedded_samplers(cmd, &cmd->state.gfx.descriptors, pInfo);
   }

   if (pInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
      nvk_bind_embedded_samplers(cmd, &cmd->state.cs.descriptors, pInfo);
   }
}

/* See nvk_CmdBindDescriptorSets() */
VKAPI_ATTR void VKAPI_CALL
nvk_CmdPushConstants(VkCommandBuffer commandBuffer,
                     UNUSED VkPipelineLayout layout,
                     VkShaderStageFlags stageFlags,
                     uint32_t offset,
                     uint32_t size,
                     const void *pValues)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   if (stageFlags & NVK_VK_GRAPHICS_STAGE_BITS) {
      nvk_descriptor_state_set_push(&cmd->state.gfx.descriptors,
                                    offset, size, pValues);
   }

   if (stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
      nvk_descriptor_state_set_push(&cmd->state.cs.descriptors,
                                    offset, size, pValues);
   }
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdPushConstants2KHR(VkCommandBuffer commandBuffer,
                         const VkPushConstantsInfoKHR *pPushConstantsInfo)
{
   nvk_CmdPushConstants(commandBuffer,
                        pPushConstantsInfo->layout,
                        pPushConstantsInfo->stageFlags,
                        pPushConstantsInfo->offset,
                        pPushConstantsInfo->size,
                        pPushConstantsInfo->pValues);
}

bool
nvk_cmd_begin_push_descriptors(struct nvk_cmd_buffer *cmd,
                               struct nvk_descriptor_state *desc,
                               uint32_t set)
{
   struct nvk_descriptor_set_binding *binding = &desc->sets[set];

   if (binding->push == NULL) {
      binding->push = vk_zalloc(&cmd->vk.pool->alloc, sizeof(*binding->push),
                                8, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (binding->push == NULL) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         return false;
      }
   }

   binding->type = NVK_DESCRIPTOR_SET_TYPE_PUSH;
   binding->set = NULL;
   binding->buffers_start = NVK_PUSH_BUFFERS_START;
   binding->buffer_count = ARRAY_SIZE(binding->push->buffers);
   binding->buffers = binding->push->buffers;

   return true;
}

static void
nvk_push_descriptor_set(struct nvk_cmd_buffer *cmd,
                        struct nvk_descriptor_state *desc,
                        const VkPushDescriptorSetInfoKHR *info)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   VK_FROM_HANDLE(vk_pipeline_layout, pipeline_layout, info->layout);

   struct nvk_push_descriptor_set *push_set =
      nvk_cmd_push_descriptors(cmd, desc, info->set);
   if (unlikely(push_set == NULL))
      return;

   struct nvk_descriptor_set_layout *set_layout =
      vk_to_nvk_descriptor_set_layout(pipeline_layout->set_layouts[info->set]);

   nvk_push_descriptor_set_update(dev, push_set, set_layout,
                                  info->descriptorWriteCount,
                                  info->pDescriptorWrites);

   nvk_cmd_dirty_cbufs_for_descriptors(cmd, info->stageFlags,
                                       info->set, info->set + 1);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdPushDescriptorSet2KHR(VkCommandBuffer commandBuffer,
                             const VkPushDescriptorSetInfoKHR *pPushDescriptorSetInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   if (pPushDescriptorSetInfo->stageFlags & NVK_VK_GRAPHICS_STAGE_BITS) {
      nvk_push_descriptor_set(cmd, &cmd->state.gfx.descriptors,
                              pPushDescriptorSetInfo);
   }

   if (pPushDescriptorSetInfo->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT) {
      nvk_push_descriptor_set(cmd, &cmd->state.cs.descriptors,
                              pPushDescriptorSetInfo);
   }
}

/* Uploads pushed descriptors, but only for sets whose memory a shader reads.
 * Uniform buffers which are bound as cbufs come straight from the CPU copy.
 */
void
nvk_cmd_buffer_flush_push_descriptors(struct nvk_cmd_buffer *cmd,
                                      struct nvk_descriptor_state *desc,
                                      uint32_t memory_sets)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   const uint32_t min_cbuf_alignment = nvk_min_cbuf_alignment(&pdev->info);
   VkResult result;

   u_foreach_bit(set_idx, desc->push_dirty & memory_sets) {
      if (desc->sets[set_idx].type != NVK_DESCRIPTOR_SET_TYPE_PUSH)
         continue;

      struct nvk_push_descriptor_set *push_set = desc->sets[set_idx].push;
      uint32_t upload_size_B = align(push_set->size_B, min_cbuf_alignment);
      if (upload_size_B == 0)
         upload_size_B = sizeof(push_set->data);
      upload_size_B = MIN2(upload_size_B, sizeof(push_set->data));

      uint64_t push_set_addr;
      result = nvk_cmd_buffer_upload_data(cmd, push_set->data,
                                          upload_size_B,
                                          min_cbuf_alignment,
                                          &push_set_addr);
      if (unlikely(result != VK_SUCCESS)) {
         vk_command_buffer_set_error(&cmd->vk, result);
         return;
      }

      struct nvk_buffer_address set_addr = {
         .base_addr = push_set_addr,
         .size = upload_size_B,
      };
      nvk_descriptor_state_set_addr(desc, set_idx, set_addr);
      desc->push_dirty &= ~BITFIELD_BIT(set_idx);
      nvk_descriptor_state_dirty_sets(desc, BITFIELD_BIT(set_idx));
   }
}

void
nvk_cmd_buffer_flush_printf_buffer(struct nvk_cmd_buffer *cmd,
                                   struct nvk_descriptor_state *desc)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   if (!NAK_CAN_PRINTF)
      return;

   struct nvkmd_mem *bo = (struct nvkmd_mem *) dev->printf.bo;
   nvk_descriptor_state_set_root(cmd, desc, printf_buffer_addr,
                                 bo->va->addr);
}

/** The rest of nvk_cmd_buffer_get_cbuf_addr() */
struct nvk_buffer_address
nvk_cmd_buffer_get_other_cbuf_addr(const struct nvk_physical_device *pdev,
                                   const struct nvk_descriptor_state *desc,
                                   const struct nvk_shader *shader,
                                   const struct nvk_cbuf *cbuf)
{
   switch (cbuf->type) {
   case NVK_CBUF_TYPE_INVALID:
      return NVK_BUFFER_ADDRESS_NULL;

   case NVK_CBUF_TYPE_SHADER_DATA:
      return (struct nvk_buffer_address) {
         .base_addr = shader->data_addr,
         .size = shader->data_size,
      };

   case NVK_CBUF_TYPE_UBO_DESC: {
      assert(!nvk_cmd_buffer_cbuf_is_gpu_only(pdev, desc, cbuf));

      const struct nvk_descriptor_set_binding *binding =
         &desc->sets[cbuf->desc_set];
      if (nvk_cls_eng3d(&pdev->info) >= TURING_A &&
          binding->type == NVK_DESCRIPTOR_SET_TYPE_PUSH &&
          cbuf->dynamic_idx == 0) {
         assert(cbuf->desc_offset < NVK_PUSH_DESCRIPTOR_SET_SIZE);
         union nvk_buffer_descriptor ubo_desc;
         memcpy(&ubo_desc, &binding->push->data[cbuf->desc_offset],
                sizeof(ubo_desc));
         return nvk_ubo_descriptor_addr(pdev, ubo_desc);
      }

      /* Whatever is bound there does not match the shader's layout, so treat
       * it like nothing.
       */
      return NVK_BUFFER_ADDRESS_NULL;
   }

   default:
      UNREACHABLE("nvk_cmd_buffer_get_cbuf_addr() or its caller handles it");
   }
}

uint64_t
nvk_cmd_buffer_get_cbuf_descriptor_addr(struct nvk_cmd_buffer *cmd,
                                        const struct nvk_descriptor_state *desc,
                                        const struct nvk_cbuf *cbuf)
{
   assert(cbuf->type == NVK_CBUF_TYPE_UBO_DESC);
   switch (desc->sets[cbuf->desc_set].type) {
   case NVK_DESCRIPTOR_SET_TYPE_SET:
   case NVK_DESCRIPTOR_SET_TYPE_BUFFER: {
      struct nvk_buffer_address set_addr;
      nvk_descriptor_state_get_root(desc, sets[cbuf->desc_set], &set_addr);

      assert(cbuf->desc_offset < set_addr.size);
      return set_addr.base_addr + cbuf->desc_offset;
   }

   default:
      UNREACHABLE("Unknown descriptor set type");
   }
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdPushDescriptorSetWithTemplate2KHR(
   VkCommandBuffer commandBuffer,
   const VkPushDescriptorSetWithTemplateInfoKHR *pPushDescriptorSetWithTemplateInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   VK_FROM_HANDLE(vk_descriptor_update_template, template,
                  pPushDescriptorSetWithTemplateInfo->descriptorUpdateTemplate);
   VK_FROM_HANDLE(vk_pipeline_layout, pipeline_layout,
                  pPushDescriptorSetWithTemplateInfo->layout);
   const uint32_t set = pPushDescriptorSetWithTemplateInfo->set;

   struct nvk_descriptor_state *desc =
      nvk_get_descriptors_state(cmd, template->bind_point);
   struct nvk_push_descriptor_set *push_set =
      nvk_cmd_push_descriptors(cmd, desc, set);
   if (unlikely(push_set == NULL))
      return;

   struct nvk_descriptor_set_layout *set_layout =
      vk_to_nvk_descriptor_set_layout(pipeline_layout->set_layouts[set]);

   nvk_push_descriptor_set_update_template(dev, push_set, set_layout, template,
                                           pPushDescriptorSetWithTemplateInfo->pData);

   /* We don't know the actual set of stages here so assume everything */
   nvk_cmd_dirty_cbufs_for_descriptors(cmd, NVK_VK_GRAPHICS_STAGE_BITS |
                                            VK_SHADER_STAGE_COMPUTE_BIT,
                                       set, set + 1);
}
