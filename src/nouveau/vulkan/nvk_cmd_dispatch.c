/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#include "nvk_buffer.h"
#include "nvk_cmd_buffer.h"
#include "nvk_device.h"
#include "nvk_entrypoints.h"
#include "nvk_mme.h"
#include "nvk_physical_device.h"
#include "nvk_shader.h"
#include "nvkmd/windows/submit_abi.h"

#include "cl906f.h"
#include "cla0b5.h"
#include "cla0c0qmd.h"
#include "cla1c0.h"
#include "clc0c0.h"
#include "clc5c0.h"
#include "clcbc0.h"
#include "clcdc0.h"
#include "nv_push_cl90c0.h"
#include "nv_push_cl9097.h"
#include "nv_push_cla0c0.h"
#include "nv_push_clb0c0.h"
#include "nv_push_clb1c0.h"
#include "nv_push_clc3c0.h"
#include "nv_push_clc597.h"
#include "nv_push_clc6c0.h"
#include "nv_push_clc7c0.h"
#include "nv_push_clc86f.h"

/* The Windows KMD takes the QMD out of the command stream.  It gives it a place
 * with the alignment it needs and patches the address into SEND_PCAS_A.
 */
#if NVK_WDDM_STREAM
#define NVK_INLINE_QMD true
#else
#define NVK_INLINE_QMD false
#endif

VkResult
nvk_push_dispatch_state_init(struct nvk_queue *queue, struct nv_push *p)
{
   struct nvk_device *dev = nvk_queue_device(queue);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   P_MTHD(p, NV90C0, SET_OBJECT);
   P_NV90C0_SET_OBJECT(p, {
      .class_id = pdev->info.cls_compute,
      .engine_id = 0,
   });

   if (pdev->info.cls_compute == MAXWELL_COMPUTE_A)
      P_IMMD(p, NVB0C0, SET_SELECT_MAXWELL_TEXTURE_HEADERS, V_TRUE);

#ifdef HAVE_SWITCH_PLATFORM
   /* Keep GM20B shader exception handling off for compute init. */
   P_IMMD(p, NVA0C0, SET_SHADER_EXCEPTIONS, ENABLE_FALSE);
#endif

   if (pdev->info.cls_compute < VOLTA_COMPUTE_A) {
      uint64_t shader_base_addr =
         nvk_heap_contiguous_base_address(&dev->shader_heap);

      P_MTHD(p, NVA0C0, SET_PROGRAM_REGION_A);
      P_NVA0C0_SET_PROGRAM_REGION_A(p, shader_base_addr >> 32);
      P_NVA0C0_SET_PROGRAM_REGION_B(p, shader_base_addr);
   }

   if (pdev->info.cls_compute >= VOLTA_COMPUTE_A) {
      /* From nvc0_screen.c:
       *
       *    "Reduce likelihood of collision with real buffers by placing the
       *    hole at the top of the 4G area. This will have to be dealt with
       *    for real eventually by blocking off that area from the VM."
       *
       * Really?!?  TODO: Fix this for realz.
       */
      uint64_t temp;

      /* shared memory window needs 4GB alignment on hopper+ */
      if (pdev->info.cls_compute >= HOPPER_COMPUTE_A)
         temp = 1ULL << 32;
      else
         temp = 0xfeULL << 24;

      P_MTHD(p, NVC3C0, SET_SHADER_SHARED_MEMORY_WINDOW_A);
      P_NVC3C0_SET_SHADER_SHARED_MEMORY_WINDOW_A(p, temp >> 32);
      P_NVC3C0_SET_SHADER_SHARED_MEMORY_WINDOW_B(p, temp & 0xffffffff);

      temp = 0xffULL << 24;
      P_MTHD(p, NVC3C0, SET_SHADER_LOCAL_MEMORY_WINDOW_A);
      P_NVC3C0_SET_SHADER_LOCAL_MEMORY_WINDOW_A(p, temp >> 32);
      P_NVC3C0_SET_SHADER_LOCAL_MEMORY_WINDOW_B(p, temp & 0xffffffff);
   } else {
      P_MTHD(p, NVA0C0, SET_SHADER_LOCAL_MEMORY_WINDOW);
      P_NVA0C0_SET_SHADER_LOCAL_MEMORY_WINDOW(p, 0xff << 24);

      P_MTHD(p, NVA0C0, SET_SHADER_SHARED_MEMORY_WINDOW);
      P_NVA0C0_SET_SHADER_SHARED_MEMORY_WINDOW(p, 0xfe << 24);
   }

   return VK_SUCCESS;
}

static inline uint16_t
nvk_cmd_buffer_compute_cls(struct nvk_cmd_buffer *cmd)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   return nvk_cls_compute(&pdev->info);
}

void
nvk_cmd_buffer_begin_compute(struct nvk_cmd_buffer *cmd,
                             const VkCommandBufferBeginInfo *pBeginInfo)
{
   cmd->state.cs.descriptors.reads.bits = UINT64_MAX;

   if (cmd->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY) {
      struct nv_push *p = nvk_cmd_buffer_push(cmd, 6);
      if (nvk_cmd_buffer_compute_cls(cmd) >= MAXWELL_COMPUTE_B) {
         P_IMMD(p, NVB1C0, INVALIDATE_SKED_CACHES, 0);
      }
      P_IMMD(p, NVA0C0, INVALIDATE_SAMPLER_CACHE_NO_WFI, {
         .lines = LINES_ALL,
      });
      P_IMMD(p, NVA0C0, INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI, {
         .lines = LINES_ALL,
      });
   }
}

void
nvk_cmd_invalidate_compute_state(struct nvk_cmd_buffer *cmd)
{
   nvk_descriptor_state_fini(cmd, &cmd->state.cs.descriptors);
   memset(&cmd->state.cs, 0, sizeof(cmd->state.cs));
   cmd->state.cs.descriptors.reads.bits = UINT64_MAX;
}

void
nvk_cmd_bind_compute_shader(struct nvk_cmd_buffer *cmd,
                            struct nvk_shader *shader)
{
   cmd->state.cs.shader = shader;
}

static uint32_t
nvk_compute_local_size(struct nvk_cmd_buffer *cmd)
{
   const struct nvk_shader *shader = cmd->state.cs.shader;

   return shader->info.cs.local_size[0] *
          shader->info.cs.local_size[1] *
          shader->info.cs.local_size[2];
}

#define QMD_DW(field) \
   DRF_LW_IDX((uint32_t *)NULL, NVA0C0_QMDV00_06_##field)
#define QMD_VAL(field, val) \
   DRF_LW_VAL((uint32_t *)NULL, NVA0C0_QMDV00_06_##field, val)
/* The first of two for each constant buffer */
#define QMD_CBUF_DW(c) (QMD_DW(CONSTANT_BUFFER_ADDR_LOWER(0)) + 2 * (c))

static_assert(QMD_DW(CTA_RASTER_HEIGHT) == QMD_DW(CTA_RASTER_DEPTH),
              "They are written together");
static_assert(QMD_DW(CONSTANT_BUFFER_VALID(0)) ==
              QMD_DW(CONSTANT_BUFFER_VALID(7)),
              "They are written together");
static_assert(QMD_CBUF_DW(7) == QMD_DW(CONSTANT_BUFFER_ADDR_LOWER(7)) &&
              QMD_CBUF_DW(7) + 1 == QMD_DW(CONSTANT_BUFFER_ADDR_UPPER(7)) &&
              QMD_CBUF_DW(7) + 1 == QMD_DW(CONSTANT_BUFFER_SIZE(7)),
              "Two words for each constant buffer");

/* Fills in all of a QMD.
 *
 * Nearly everything depends on the shader alone.  Where possible, that part
 * comes out of nvk_shader::qmd and only the rest is computed here.
 */
void
nvk_fill_qmd(const struct nvk_physical_device *pdev,
             const struct nvk_shader *shader,
             const struct nvk_descriptor_state *desc,
             const struct nvk_buffer_address *root,
             const uint32_t global_size[3],
             uint32_t *qmd, uint32_t qmd_size_B)
{
   const uint32_t min_cbuf_alignment = nvk_min_cbuf_alignment(&pdev->info);
   const bool prepared = shader->qmd != NULL;

   struct nak_qmd_info info;
   uint32_t valid = 0;
   if (prepared) {
      assert(qmd_size_B == TG_GPU_QMD_WORDS * sizeof(*qmd));
      memcpy(qmd, shader->qmd, TG_GPU_QMD_WORDS * sizeof(*qmd));
      qmd[QMD_DW(CTA_RASTER_WIDTH)] = global_size[0];
      qmd[QMD_DW(CTA_RASTER_HEIGHT)] =
         QMD_VAL(CTA_RASTER_HEIGHT, global_size[1]) |
         QMD_VAL(CTA_RASTER_DEPTH, global_size[2]);
      valid = shader->qmd[QMD_DW(CONSTANT_BUFFER_VALID(0))];
   } else {
      info = (struct nak_qmd_info) {
         .addr = shader->hdr_addr,
         .smem_size = shader->info.cs.smem_size,
         .global_size = {
            global_size[0],
            global_size[1],
            global_size[2],
         },
      };
   }

   assert(shader->cbuf_map.cbuf_count <= ARRAY_SIZE(info.cbufs));
   for (uint32_t c = 0; c < shader->cbuf_map.cbuf_count; c++) {
      const struct nvk_cbuf *cbuf = &shader->cbuf_map.cbufs[c];

      struct nvk_buffer_address ba = NVK_BUFFER_ADDRESS_NULL;
      if (cbuf->type == NVK_CBUF_TYPE_ROOT_DESC) {
         ba = *root;
      } else if (prepared && cbuf->type == NVK_CBUF_TYPE_SHADER_DATA) {
         continue;
      } else {
         /* See build_cbuf_map() */
         assert(!nvk_cmd_buffer_cbuf_is_gpu_only(pdev, desc, cbuf));
         ba = nvk_cmd_buffer_get_cbuf_addr(pdev, desc, shader, cbuf);
      }

      if (ba.size == 0)
         continue;

      /* Before Pascal the size of a constant buffer needs to be aligned as
       * well.
       */
      assert(ba.base_addr % min_cbuf_alignment == 0);
      ba.size = align(ba.size, min_cbuf_alignment);
      ba.size = MIN2(ba.size, NVK_MAX_CBUF_SIZE);

      if (prepared) {
         valid |= QMD_VAL(CONSTANT_BUFFER_VALID(0), 1) << c;
         qmd[QMD_CBUF_DW(c)] = ba.base_addr;
         qmd[QMD_CBUF_DW(c) + 1] =
            QMD_VAL(CONSTANT_BUFFER_ADDR_UPPER(0), ba.base_addr >> 32) |
            QMD_VAL(CONSTANT_BUFFER_SIZE(0), ba.size);
      } else {
         info.cbufs[info.num_cbufs++] = (struct nak_qmd_cbuf) {
            .index = c,
            .addr = ba.base_addr,
            .size = ba.size,
         };
      }
   }

   if (prepared)
      qmd[QMD_DW(CONSTANT_BUFFER_VALID(0))] = valid;
   else
      nak_fill_qmd(&pdev->info, &shader->info, &info, qmd, qmd_size_B);
}

static VkResult
nvk_cmd_upload_qmd(struct nvk_cmd_buffer *cmd,
                   const struct nvk_shader *shader,
                   const struct nvk_descriptor_state *desc,
                   const struct nvk_buffer_address *root,
                   const uint32_t global_size[3],
                   uint64_t *qmd_addr_out)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   const uint32_t qmd_size_B = nak_qmd_size_B(&pdev->info);

   void *qmd_map;
   VkResult result = nvk_cmd_buffer_alloc_qmd(cmd, qmd_size_B, NAK_QMD_ALIGN_B,
                                              qmd_addr_out, &qmd_map);
   if (unlikely(result != VK_SUCCESS))
      return result;

   uint32_t qmd[NAK_MAX_QMD_DWORDS];
   assert(qmd_size_B <= sizeof(qmd));
   nvk_fill_qmd(pdev, shader, desc, root, global_size, qmd, qmd_size_B);
   memcpy(qmd_map, qmd, qmd_size_B);

   return VK_SUCCESS;
}

static VkResult
nvk_cmd_alloc_root(struct nvk_cmd_buffer *cmd, uint32_t size,
                   uint64_t *addr, void **map)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   const uint32_t min_cbuf_alignment = nvk_min_cbuf_alignment(&pdev->info);

   /* Before Pascal the size of a constant buffer needs to be aligned as well.
    * The buffer has to exist up to there.
    */
   STATIC_ASSERT(sizeof(struct nvk_root_descriptor_table) % 0x100 == 0);
   assert(size % min_cbuf_alignment == 0);

   return nvk_cmd_buffer_upload_alloc(cmd, size, min_cbuf_alignment, addr, map);
}

/* Uploads a complete root table, which somebody else is going to change, and a
 * QMD with it.
 */
VkResult
nvk_cmd_flush_cs_qmd(struct nvk_cmd_buffer *cmd,
                     const struct nvk_cmd_state *state,
                     const uint32_t global_size[3],
                     uint64_t *qmd_addr_out,
                     uint64_t *root_desc_addr_out)
{
   const struct nvk_descriptor_state *desc = &state->cs.descriptors;
   struct nvk_buffer_address root = { .size = sizeof(desc->root) };

   void *root_map;
   VkResult result = nvk_cmd_alloc_root(cmd, sizeof(desc->root),
                                        &root.base_addr, &root_map);
   if (unlikely(result != VK_SUCCESS))
      return result;

   memcpy(root_map, desc->root, sizeof(desc->root));
   *root_desc_addr_out = root.base_addr;

   *qmd_addr_out = 0;
   if (state->cs.shader == NULL)
      return VK_SUCCESS;

   return nvk_cmd_upload_qmd(cmd, state->cs.shader, desc, &root, global_size,
                             qmd_addr_out);
}

static void
nvk_write_root_parts(struct nvk_root_descriptor_table *dst,
                     const struct nvk_root_descriptor_table *src,
                     const struct nvk_root_reads *parts)
{
   if (parts->base_group) {
      memcpy(dst->cs.base_group, src->cs.base_group,
             sizeof(dst->cs.base_group));
   }
   if (parts->group_count) {
      memcpy(dst->cs.group_count, src->cs.group_count,
             sizeof(dst->cs.group_count));
   }

   u_foreach_bit(s, parts->sets)
      dst->sets[s] = src->sets[s];

   u_foreach_bit(b, parts->push) {
      const uint32_t offset = b * NVK_ROOT_PUSH_BLOCK_SIZE;
      memcpy(&dst->push[offset], &src->push[offset], NVK_ROOT_PUSH_BLOCK_SIZE);
   }

   if (parts->dynamic_starts) {
      memcpy(dst->set_dynamic_buffer_start, src->set_dynamic_buffer_start,
             sizeof(dst->set_dynamic_buffer_start));
   }

   /* Shaders may index these, so also write what has never been bound */
   if (parts->dynamic_buffers) {
      memcpy(dst->dynamic_buffers, src->dynamic_buffers,
             sizeof(dst->dynamic_buffers));
   }

   if (parts->other) {
      const uint32_t draw = sizeof(src->cs);
      const uint32_t rest = nvk_root_descriptor_offset(printf_buffer_addr);
      memcpy((char *)dst + draw, (const char *)src + draw,
             nvk_root_descriptor_offset(sets) - draw);
      memcpy((char *)dst + rest, (const char *)src + rest,
             nvk_root_descriptor_offset(dynamic_buffers) - rest);
   }
}

/* Sees to it that the shader finds what it reads at nvk_compute_root::addr */
static VkResult
nvk_cmd_flush_compute_root(struct nvk_cmd_buffer *cmd, bool fresh)
{
   struct nvk_compute_state *cs = &cmd->state.cs;
   struct nvk_descriptor_state *desc = &cs->descriptors;
   const struct nvk_root_reads *reads = &cs->shader->cbuf_map.root_reads;

   if (desc->flush & NVK_DESCRIPTOR_FLUSH_ROOT) {
      struct nvk_root_tracking *tracking = &desc->tracking;
      cs->root.current.sets &= ~tracking->sets_stale;
      cs->root.current.push &= ~tracking->push_stale;
      if (tracking->starts_stale)
         cs->root.current.dynamic_starts = false;
      if (tracking->dynamic_stale)
         cs->root.current.dynamic_buffers = false;

      tracking->sets_stale = 0;
      tracking->push_stale = 0;
      tracking->starts_stale = false;
      tracking->dynamic_stale = 0;
      desc->flush &= ~NVK_DESCRIPTOR_FLUSH_ROOT;
   }

   struct nvk_root_reads missing = {
      .bits = reads->bits & ~cs->root.current.bits,
   };
   if (missing.bits == 0 && cs->root.addr != 0 && !fresh)
      return VK_SUCCESS;

   /* What has been written already may be in use */
   if ((missing.bits & cs->root.written.bits) || cs->root.addr == 0 || fresh) {
      uint64_t addr;
      void *map;
      VkResult result = nvk_cmd_alloc_root(cmd, sizeof(desc->root),
                                           &addr, &map);
      if (unlikely(result != VK_SUCCESS))
         return result;

      cs->root.addr = addr;
      cs->root.map = map;
      cs->root.written.bits = 0;
      cs->root.current.bits = 0;
      missing = *reads;
   }

   nvk_write_root_parts(cs->root.map, nvk_descriptor_state_root(desc),
                        &missing);
   cs->root.written.bits |= missing.bits;
   cs->root.current.bits |= missing.bits;

   return VK_SUCCESS;
}

static VkResult
nvk_flush_compute_state(struct nvk_cmd_buffer *cmd,
                        const uint32_t base_workgroup[3],
                        const uint32_t global_size[3],
                        bool indirect)
{
   struct nvk_compute_state *cs = &cmd->state.cs;
   struct nvk_descriptor_state *desc = &cs->descriptors;
   struct nvk_root_descriptor_table *root =
      (struct nvk_root_descriptor_table *)desc->root;
   const struct nvk_shader *shader = cs->shader;
   const struct nvk_root_reads *reads = &shader->cbuf_map.root_reads;

   const uint32_t memory_sets = reads->sets | shader->cbuf_memory_sets;
   if (desc->push_dirty & memory_sets)
      nvk_cmd_buffer_flush_push_descriptors(cmd, desc, memory_sets);

   if (NAK_CAN_PRINTF)
      nvk_cmd_buffer_flush_printf_buffer(cmd, desc);

   if (reads->base_group &&
       memcmp(root->cs.base_group, base_workgroup,
              sizeof(root->cs.base_group)) != 0) {
      memcpy(root->cs.base_group, base_workgroup,
             sizeof(root->cs.base_group));
      cs->root.current.base_group = false;
   }
   if (reads->group_count &&
       memcmp(root->cs.group_count, global_size,
              sizeof(root->cs.group_count)) != 0) {
      memcpy(root->cs.group_count, global_size,
             sizeof(root->cs.group_count));
      cs->root.current.group_count = false;
   }

   /* If the GPU is going to write the group count, no other dispatch may have
    * got it from the same table.  It might still be running, or run again when
    * the command buffer is submitted once more.  And the constant buffer cache
    * may have what was there before.
    */
   VkResult result =
      nvk_cmd_flush_compute_root(cmd, indirect && reads->group_count);
   if (unlikely(result != VK_SUCCESS))
      return result;

   if (indirect && reads->group_count)
      cs->root.current.group_count = false;

   return VK_SUCCESS;
}

static void
nvk_build_mme_add_cs_invocations(struct mme_builder *b,
                                 struct mme_value64 count)
{
   struct mme_value accum_hi = nvk_mme_load_scratch(b, CS_INVOCATIONS_HI);
   struct mme_value accum_lo = nvk_mme_load_scratch(b, CS_INVOCATIONS_LO);
   struct mme_value64 accum = mme_value64(accum_lo, accum_hi);

   mme_add64_to(b, accum, accum, count);

   STATIC_ASSERT(NVK_MME_SCRATCH_CS_INVOCATIONS_HI + 1 ==
                 NVK_MME_SCRATCH_CS_INVOCATIONS_LO);

   mme_mthd(b, NVK_SET_MME_SCRATCH(CS_INVOCATIONS_HI));
   mme_emit(b, accum.hi);
   mme_emit(b, accum.lo);

   mme_free_reg64(b, accum);
}

void
nvk_mme_add_cs_invocations(struct mme_builder *b)
{
   struct mme_value64 count = mme_load_addr64(b);

   nvk_build_mme_add_cs_invocations(b, count);
}

/* Reserves space for a QMD in the command stream */
static uint32_t *
nvk_push_inline_qmd(struct nv_push *p)
{
   P_0INC(p, NVA0C0, NO_OPERATION);
   nv_push_update_count(p, TG_GPU_QMD_RECORD_WORDS);

   uint32_t *qmd = p->end;
   p->end += TG_GPU_QMD_RECORD_WORDS;
   assert(p->end <= p->limit);

   /* Room to move it to an aligned address */
   memset(&qmd[TG_GPU_QMD_WORDS], 0,
          (TG_GPU_QMD_RECORD_WORDS - TG_GPU_QMD_WORDS) * sizeof(*qmd));

   return qmd;
}

static void
nvk_push_launch(struct nv_push *p, uint16_t cls_compute, uint64_t qmd_addr)
{
   P_MTHD(p, NVA0C0, SEND_PCAS_A);
   P_NVA0C0_SEND_PCAS_A(p, qmd_addr >> 8);

   if (cls_compute <= TURING_COMPUTE_A) {
      P_IMMD(p, NVA0C0, SEND_SIGNALING_PCAS_B, {
            .invalidate = INVALIDATE_TRUE,
            .schedule = SCHEDULE_TRUE
      });
   } else {
      P_IMMD(p, NVC6C0, SEND_SIGNALING_PCAS2_B,
             PCAS_ACTION_INVALIDATE_COPY_SCHEDULE);
   }
}

static void
nvk_push_direct_dispatch(struct nvk_cmd_buffer *cmd,
                         const struct nvk_shader *shader,
                         const struct nvk_descriptor_state *desc,
                         const struct nvk_buffer_address *root,
                         const uint32_t global_size[3],
                         bool internal)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   uint64_t qmd_addr = 0;
   if (!NVK_INLINE_QMD) {
      VkResult result = nvk_cmd_upload_qmd(cmd, shader, desc, root,
                                           global_size, &qmd_addr);
      if (unlikely(result != VK_SUCCESS)) {
         vk_command_buffer_set_error(&cmd->vk, result);
         return;
      }
   }

   struct nv_push *p =
      nvk_cmd_buffer_push(cmd, (internal ? 8 : 4) +
                               (NVK_INLINE_QMD ? 1 + TG_GPU_QMD_RECORD_WORDS : 0));

   /* Internal shaders bypass conditional rendering. */
   if (internal)
      P_IMMD(p, NVA0C0, SET_RENDER_ENABLE_OVERRIDE, MODE_ALWAYS_RENDER);

   if (NVK_INLINE_QMD) {
      nvk_fill_qmd(pdev, shader, desc, root, global_size,
                   nvk_push_inline_qmd(p),
                   TG_GPU_QMD_WORDS * sizeof(uint32_t));
   }

   nvk_push_launch(p, nvk_cls_compute(&pdev->info), qmd_addr);

   if (internal)
      P_IMMD(p, NVA0C0, SET_RENDER_ENABLE_OVERRIDE, MODE_USE_RENDER_ENABLE);
}

static ALWAYS_INLINE void
nvk_cmd_dispatch(struct nvk_cmd_buffer *cmd,
                 const uint32_t base_workgroup[3],
                 const uint32_t global_size[3])
{
   struct nvk_compute_state *cs = &cmd->state.cs;

   VkResult result = nvk_flush_compute_state(cmd, base_workgroup, global_size,
                                             false);
   if (unlikely(result != VK_SUCCESS)) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }

   /* Only emit this if we have a compute shader invocations query */
   if (cs->active_compute_invocations_query ||
       cmd->state.inherited_pipeline_statistics &
          VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT) {
      const uint32_t local_size = nvk_compute_local_size(cmd);
      const uint64_t cs_invocations =
         (uint64_t)local_size * (uint64_t)global_size[0] *
         (uint64_t)global_size[1] * (uint64_t)global_size[2];

      struct nv_push *p = nvk_cmd_buffer_push(cmd, 3);
      if (nvk_cmd_buffer_compute_cls(cmd) >= AMPERE_COMPUTE_B)
         P_1INC(p, NVC7C0, CALL_MME_MACRO(NVK_MME_ADD_CS_INVOCATIONS));
      else
         P_1INC(p, NV9097, CALL_MME_MACRO(NVK_MME_ADD_CS_INVOCATIONS));
      P_INLINE_DATA(p, cs_invocations >> 32);
      P_INLINE_DATA(p, cs_invocations);
   }

   const struct nvk_buffer_address root = {
      .base_addr = cs->root.addr,
      .size = sizeof(cs->descriptors.root),
   };
   nvk_push_direct_dispatch(cmd, cs->shader, &cs->descriptors, &root,
                            global_size, false);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdDispatch(VkCommandBuffer commandBuffer,
                uint32_t groupCountX,
                uint32_t groupCountY,
                uint32_t groupCountZ)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   const uint32_t base_workgroup[3] = { 0, 0, 0 };
   const uint32_t global_size[3] = { groupCountX, groupCountY, groupCountZ };
   nvk_cmd_dispatch(cmd, base_workgroup, global_size);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdDispatchBase(VkCommandBuffer commandBuffer,
                    uint32_t baseGroupX,
                    uint32_t baseGroupY,
                    uint32_t baseGroupZ,
                    uint32_t groupCountX,
                    uint32_t groupCountY,
                    uint32_t groupCountZ)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   const uint32_t base_workgroup[3] = { baseGroupX, baseGroupY, baseGroupZ };
   const uint32_t global_size[3] = { groupCountX, groupCountY, groupCountZ };
   nvk_cmd_dispatch(cmd, base_workgroup, global_size);
}

static bool
nvk_cmd_ensure_shader_slm(struct nvk_cmd_buffer *cmd,
                          const struct nvk_shader *shader)
{
   if (!(shader->info.slm_size | shader->info.crs_size))
      return true;

   VkResult result = nvk_device_ensure_slm(nvk_cmd_buffer_device(cmd),
                                           shader->info.slm_size,
                                           shader->info.crs_size);
   if (unlikely(result != VK_SUCCESS)) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return false;
   }

   return true;
}

void
nvk_cmd_dispatch_with_root(struct nvk_cmd_buffer *cmd,
                           struct nvk_shader *shader,
                           const void *root_data,
                           size_t root_size,
                           uint32_t groupCountX,
                           uint32_t groupCountY,
                           uint32_t groupCountZ)
{
   if (!nvk_cmd_ensure_shader_slm(cmd, shader))
      return;

   struct nvk_buffer_address root = { .size = root_size };
   void *root_map;
   VkResult result = nvk_cmd_alloc_root(cmd, root_size, &root.base_addr,
                                        &root_map);
   if (unlikely(result != VK_SUCCESS)) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }
   memcpy(root_map, root_data, root_size);

   const uint32_t global_size[3] = { groupCountX, groupCountY, groupCountZ };
   nvk_push_direct_dispatch(cmd, shader, NULL, &root, global_size, true);
}

void
nvk_cmd_dispatch_shader(struct nvk_cmd_buffer *cmd,
                        struct nvk_shader *shader,
                        const void *push_data, size_t push_size,
                        uint32_t groupCountX,
                        uint32_t groupCountY,
                        uint32_t groupCountZ)
{
   const struct nvk_root_reads *reads = &shader->cbuf_map.root_reads;
   const uint32_t global_size[3] = { groupCountX, groupCountY, groupCountZ };

   if (!nvk_cmd_ensure_shader_slm(cmd, shader))
      return;

   struct nvk_root_descriptor_table *root;
   struct nvk_buffer_address root_ba = { .size = sizeof(*root) };
   void *root_map;
   VkResult result = nvk_cmd_alloc_root(cmd, sizeof(*root),
                                        &root_ba.base_addr, &root_map);
   if (unlikely(result != VK_SUCCESS)) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }
   root = root_map;

   /* These shaders have no descriptors.  Like for others, words which nobody
    * set are zero.
    */
   assert(reads->sets == 0 && !reads->dynamic_starts && !reads->dynamic_buffers);

   if (reads->base_group)
      memset(root->cs.base_group, 0, sizeof(root->cs.base_group));
   if (reads->group_count)
      memcpy(root->cs.group_count, global_size, sizeof(root->cs.group_count));

   assert(push_size <= sizeof(root->push));
   memcpy(root->push, push_data, push_size);
   const uint32_t push_end = util_last_bit(reads->push) * NVK_ROOT_PUSH_BLOCK_SIZE;
   if (push_end > push_size)
      memset(&root->push[push_size], 0, push_end - push_size);

   if (NAK_CAN_PRINTF) {
      struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
      struct nvkmd_mem *bo = (struct nvkmd_mem *)dev->printf.bo;
      root->printf_buffer_addr = bo->va->addr;
   }

   nvk_push_direct_dispatch(cmd, shader, NULL, &root_ba, global_size, true);
}

static void
mme_store_global(struct mme_builder *b,
                 struct mme_value64 addr,
                 struct mme_value v)
{
   mme_mthd(b, NV9097_SET_REPORT_SEMAPHORE_A);
   mme_emit_addr64(b, addr);
   mme_emit(b, v);
   mme_emit(b, mme_imm(0x10000000));
}

static void
mme_store_global_vec3_free_addr(struct mme_builder *b,
                                struct mme_value64 addr,
                                uint32_t offset,
                                struct mme_value x,
                                struct mme_value y,
                                struct mme_value z)
{
   if (offset > 0)
      mme_add64_to(b, addr, addr, mme_imm64(offset));

   mme_store_global(b, addr, x);
   mme_add64_to(b, addr, addr, mme_imm64(4));
   mme_store_global(b, addr, y);
   mme_add64_to(b, addr, addr, mme_imm64(4));
   mme_store_global(b, addr, z);
   mme_free_reg64(b, addr);
}

static void
mme_store_root_desc_group_count(struct mme_builder *b,
                                struct mme_value64 root_desc_addr,
                                struct mme_value group_count_x,
                                struct mme_value group_count_y,
                                struct mme_value group_count_z)
{
   uint32_t root_desc_size_offset =
      offsetof(struct nvk_root_descriptor_table, cs.group_count);
   mme_store_global_vec3_free_addr(b, root_desc_addr,
                                   root_desc_size_offset,
                                   group_count_x,
                                   group_count_y,
                                   group_count_z);
}

static void
mme_store_qmd_dispatch_size(struct mme_builder *b,
                            struct mme_value64 qmd_addr,
                            struct mme_value group_count_x,
                            struct mme_value group_count_y,
                            struct mme_value group_count_z)
{
   struct nak_qmd_dispatch_size_layout qmd_size_layout =
      nak_get_qmd_dispatch_size_layout(b->devinfo);
   assert(qmd_size_layout.y_start == qmd_size_layout.x_start + 32);

   if (qmd_size_layout.z_start == qmd_size_layout.y_start + 32) {
      mme_store_global_vec3_free_addr(b, qmd_addr,
                                      qmd_size_layout.x_start / 8,
                                      group_count_x,
                                      group_count_y,
                                      group_count_z);
   } else {
      mme_add64_to(b, qmd_addr, qmd_addr,
                   mme_imm64(qmd_size_layout.x_start / 8));
      mme_store_global(b, qmd_addr, group_count_x);

      assert(qmd_size_layout.z_start == qmd_size_layout.y_start + 16);
      struct mme_value group_count_yz =
         mme_merge(b, group_count_y, group_count_z, 16, 16, 0);
      mme_add64_to(b, qmd_addr, qmd_addr, mme_imm64(4));
      mme_store_global(b, qmd_addr, group_count_yz);
      mme_free_reg(b, group_count_yz);

      mme_free_reg64(b, qmd_addr);
   };
}

void
nvk_mme_dispatch_indirect(struct mme_builder *b)
{
   if (b->devinfo->cls_eng3d >= TURING_A) {
      /* Load everything before we switch to an indirect read */
      struct mme_value64 dispatch_addr = mme_load_addr64(b);
      struct mme_value64 root_desc_addr = mme_load_addr64(b);
      struct mme_value64 qmd_addr = mme_load_addr64(b);
      struct mme_value local_size = mme_load(b);

      mme_tu104_read_fifoed(b, dispatch_addr, mme_imm(3));
      mme_free_reg64(b, dispatch_addr);
      struct mme_value group_count_x = mme_load(b);
      struct mme_value group_count_y = mme_load(b);
      struct mme_value group_count_z = mme_load(b);

      mme_store_root_desc_group_count(b, root_desc_addr,
                                      group_count_x,
                                      group_count_y,
                                      group_count_z);

      mme_store_qmd_dispatch_size(b, qmd_addr,
                                  group_count_x,
                                  group_count_y,
                                  group_count_z);

      struct mme_value64 cs1 = mme_umul_32x32_64(b, group_count_y,
                                                    group_count_z);
      struct mme_value64 cs2 = mme_umul_32x32_64(b, group_count_x,
                                                    local_size);
      struct mme_value64 count = mme_mul64(b, cs1, cs2);
      mme_free_reg64(b, cs1);
      mme_free_reg64(b, cs2);

      nvk_build_mme_add_cs_invocations(b, count);
   } else {
      struct mme_value group_count_x = mme_load(b);
      struct mme_value group_count_y = mme_load(b);
      struct mme_value group_count_z = mme_load(b);

      struct mme_value64 root_desc_addr = mme_load_addr64(b);
      mme_store_root_desc_group_count(b, root_desc_addr,
                                      group_count_x,
                                      group_count_y,
                                      group_count_z);

      struct mme_value64 qmd_addr = mme_load_addr64(b);
      mme_store_qmd_dispatch_size(b, qmd_addr,
                                  group_count_x,
                                  group_count_y,
                                  group_count_z);

      /* Y and Z are 16b, so this cant't overflow */
      struct mme_value cs1 =
         mme_mul_32x32_32_free_srcs(b, group_count_y, group_count_z);
      struct mme_value64 cs2 =
         mme_umul_32x32_64_free_srcs(b, group_count_x, cs1);
      struct mme_value local_size = mme_load(b);
      struct mme_value64 count =
         mme_umul_32x64_64_free_srcs(b, local_size, cs2);

      nvk_build_mme_add_cs_invocations(b, count);
   }
}

/* Where the macro for indirect dispatches writes the group count.  The caller
 * has brought the root table up to date.
 */
static VkResult
nvk_cmd_group_count_root_addr(struct nvk_cmd_buffer *cmd, uint64_t *addr)
{
   struct nvk_compute_state *cs = &cmd->state.cs;

   if (cs->shader->cbuf_map.root_reads.group_count) {
      *addr = cs->root.addr;
      return VK_SUCCESS;
   }

   /* Other dispatches may use this root table, which has to stay as it is */
   if (cs->group_count_sink_addr == 0) {
      const uint32_t size =
         align(nvk_root_descriptor_offset(cs.group_count) +
               sizeof(cs->root.map->cs.group_count), 0x100);
      void *map;
      VkResult result = nvk_cmd_alloc_root(cmd, size,
                                           &cs->group_count_sink_addr, &map);
      if (unlikely(result != VK_SUCCESS)) {
         cs->group_count_sink_addr = 0;
         return result;
      }
   }
   *addr = cs->group_count_sink_addr;

   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdDispatchIndirect2KHR(VkCommandBuffer commandBuffer,
                            const VkDispatchIndirect2InfoKHR* pInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   struct nvk_compute_state *cs = &cmd->state.cs;

   uint64_t dispatch_addr = pInfo->addressRange.address;

   /* We set these through the MME */
   const uint32_t base_workgroup[3] = { 0, 0, 0 };
   const uint32_t global_size[3] = { 0, 0, 0 };
   VkResult result = nvk_flush_compute_state(cmd, base_workgroup, global_size,
                                             true);
   if (unlikely(result != VK_SUCCESS)) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }

   uint64_t root_desc_addr;
   result = nvk_cmd_group_count_root_addr(cmd, &root_desc_addr);
   if (unlikely(result != VK_SUCCESS)) {
      vk_command_buffer_set_error(&cmd->vk, result);
      return;
   }

   const struct nvk_buffer_address root = {
      .base_addr = cs->root.addr,
      .size = sizeof(cs->descriptors.root),
   };
   const bool inline_qmd =
      NVK_INLINE_QMD && nvk_cmd_buffer_compute_cls(cmd) < TURING_COMPUTE_A;
   uint64_t qmd_addr = 0;
   if (!inline_qmd) {
      result = nvk_cmd_upload_qmd(cmd, cs->shader, &cs->descriptors, &root,
                                  global_size, &qmd_addr);
      if (unlikely(result != VK_SUCCESS)) {
         vk_command_buffer_set_error(&cmd->vk, result);
         return;
      }
   }

   struct nv_push *p;
   if (nvk_cmd_buffer_compute_cls(cmd) >= TURING_COMPUTE_A) {
      p = nvk_cmd_buffer_push(cmd, 14);
      if (nvk_cmd_buffer_compute_cls(cmd) < BLACKWELL_COMPUTE_A) {
         P_IMMD(p, NVC597, SET_MME_DATA_FIFO_CONFIG, FIFO_SIZE_SIZE_4KB);
      } else {
         /* The line in the other side of the if causes an implicit wfi
          * due to the subc switch which we apparently rely on for
          * correctness (!?). Anyway, to prevent issues on blackwell
          * we need to wfi here too.
          * TODO: delete this
          */
         P_IMMD(p, NVC86F, WFI, 0);
      }

      if (nvk_cmd_buffer_compute_cls(cmd) >= AMPERE_COMPUTE_B)
         P_1INC(p, NVC7C0, CALL_MME_MACRO(NVK_MME_DISPATCH_INDIRECT));
      else
         P_1INC(p, NV9097, CALL_MME_MACRO(NVK_MME_DISPATCH_INDIRECT));
      P_INLINE_DATA(p, dispatch_addr >> 32);
      P_INLINE_DATA(p, dispatch_addr);
      P_INLINE_DATA(p, root_desc_addr >> 32);
      P_INLINE_DATA(p, root_desc_addr);
      P_INLINE_DATA(p, qmd_addr >> 32);
      P_INLINE_DATA(p, qmd_addr);
      P_INLINE_DATA(p, nvk_compute_local_size(cmd));
   } else {
      /* The KMD wants everything after the indirect data in one piece */
      const uint32_t reserve_dw =
         16 + (inline_qmd ? 1 + TG_GPU_QMD_RECORD_WORDS : 0);
      p = nvk_cmd_buffer_push(cmd, reserve_dw);
      /* Stall the command streamer */
      if (nvk_cls_compute(&pdev->info) >= HOPPER_COMPUTE_A) {
         P_IMMD(p, NVC86F, WFI, 0);
      } else {
#ifdef HAVE_SWITCH_PLATFORM
         nvk_cmd_buffer_switch_sync_host(cmd);
         p = nvk_cmd_buffer_push(cmd, reserve_dw);
#else
         nvk_push_legacy_host_wfi(p, SUBC_NV9097);
#endif
      }

      P_1INC(p, NV9097, CALL_MME_MACRO(NVK_MME_DISPATCH_INDIRECT));
      nv_push_update_count(p, sizeof(VkDispatchIndirectCommand) / 4);
      nvk_cmd_buffer_push_indirect(cmd, dispatch_addr, sizeof(VkDispatchIndirectCommand));
      p = nvk_cmd_buffer_push(cmd, 9);
      P_INLINE_DATA(p, root_desc_addr >> 32);
      P_INLINE_DATA(p, root_desc_addr);
      P_INLINE_DATA(p, qmd_addr >> 32);
      P_INLINE_DATA(p, qmd_addr);
      P_INLINE_DATA(p, nvk_compute_local_size(cmd));
      if (inline_qmd) {
         nvk_push_legacy_host_wfi(p, SUBC_NV9097);
         nvk_push_direct_dispatch(cmd, cs->shader, &cs->descriptors, &root,
                                  global_size, false);
         nvk_cmd_buffer_end_indirect(cmd);
         return;
      }
   }

   nvk_push_launch(p, nvk_cmd_buffer_compute_cls(cmd), qmd_addr);
}
