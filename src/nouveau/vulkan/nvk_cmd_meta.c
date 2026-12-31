/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#include "nvk_buffer.h"
#include "nvk_cmd_buffer.h"
#include "nvk_descriptor_set.h"
#include "nvk_device.h"
#include "nvk_entrypoints.h"
#include "nvk_image.h"
#include "nvk_physical_device.h"

#include "util/u_atomic.h"
#include "vk_format.h"
#include "vk_internal_exts.h"

#include "nv_push_cl9097.h"
#include "nv_push_cl90c0.h"
#include "nv_push_clb197.h"

static VkResult
nvk_cmd_bind_map_buffer(struct vk_command_buffer *vk_cmd,
                        struct vk_meta_device *meta,
                        VkBuffer _buffer, void **map_out)
{
   struct nvk_cmd_buffer *cmd =
      container_of(vk_cmd, struct nvk_cmd_buffer, vk);
   VK_FROM_HANDLE(nvk_buffer, buffer, _buffer);
   VkResult result;

   uint64_t addr;
   assert(buffer->vk.size < UINT_MAX);
   result = nvk_cmd_buffer_upload_alloc(cmd, buffer->vk.size, 16,
                                        &addr, map_out);
   if (unlikely(result != VK_SUCCESS))
      return result;

   assert(buffer->vk.device_address == 0);
   buffer->vk.device_address = addr;

   return VK_SUCCESS;
}

VkResult
nvk_device_init_meta(struct nvk_device *dev)
{
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   VkResult result = vk_meta_device_init(&dev->vk, &dev->meta);
   if (result != VK_SUCCESS)
      return result;

   dev->meta.use_gs_for_layer = pdev->info.cls_eng3d < MAXWELL_B;
   dev->meta.use_rect_list_pipeline = true;
   dev->meta.cmd_bind_map_buffer = nvk_cmd_bind_map_buffer;
   dev->meta.max_bind_map_buffer_size_B = 64 * 1024; /* TODO */

   for (unsigned i = 0; i < VK_META_BUFFER_CHUNK_SIZE_COUNT; ++i) {
      dev->meta.buffer_access.optimal_wg_size[i] = 128;
   }

   return VK_SUCCESS;
}

void
nvk_device_finish_meta(struct nvk_device *dev)
{
   vk_meta_device_finish(&dev->vk, &dev->meta);
}

struct nvk_meta_save_gfx {
   struct vk_vertex_input_state _dynamic_vi;
   struct vk_sample_locations_state _dynamic_sl;
   struct vk_dynamic_graphics_state dynamic;
   struct nvk_shader *shaders[MESA_SHADER_MESH + 1];
   VkShaderStageFlags pipeline_shader_stages;
   VkDeviceAddressRangeKHR vb0;
   struct nvk_descriptor_set_binding desc0;
   struct nvk_buffer_address desc0_set_addr;
   uint8_t set_dynamic_buffer_start[NVK_MAX_SETS];
   uint8_t push[NVK_MAX_PUSH_SIZE];
   uint16_t push_known;
};

/* vk_meta binds a pipeline, pushes descriptors to set 0 and push constants.
 * What the driver keeps about the root table belongs to what is in there.
 */
struct nvk_meta_save_compute {
   struct nvk_shader *shader;
   VkShaderStageFlags pipeline_shader_stages;
   bool active_compute_invocations_query;
   VkQueryPipelineStatisticFlags inherited_pipeline_statistics;
   struct nvk_compute_root root;
   struct nvk_descriptor_set_binding desc0;
   uint32_t push_dirty;
   uint32_t flush;
   struct nvk_root_tracking tracking;
   struct nvk_buffer_address desc0_set_addr;
   uint32_t base_group[3];
   uint32_t group_count[3];
   uint8_t push[NVK_MAX_PUSH_SIZE];
};

union nvk_meta_save_generic {
   struct nvk_meta_save_gfx gfx;
   struct nvk_meta_save_compute compute;
};

/* The application's descriptors stay in the set they have been pushed to.  For
 * ours, nothing is bound until vk_meta pushes some.
 */
static struct nvk_descriptor_set_binding
nvk_meta_begin_push_desc(struct nvk_cmd_buffer *cmd,
                         struct nvk_descriptor_state *desc)
{
   const struct nvk_descriptor_set_binding desc0 = desc->sets[0];
   desc->sets[0] = (struct nvk_descriptor_set_binding) {
      .type = NVK_DESCRIPTOR_SET_TYPE_NONE,
      .push = cmd->meta_push,
   };
   cmd->meta_push = NULL;
   return desc0;
}

static void
nvk_meta_end_push_desc(struct nvk_cmd_buffer *cmd,
                       struct nvk_descriptor_state *desc,
                       const struct nvk_descriptor_set_binding *desc0)
{
   assert(cmd->meta_push == NULL);
   cmd->meta_push = desc->sets[0].push;
   desc->sets[0] = *desc0;
}

static void
nvk_meta_begin_gfx(struct nvk_cmd_buffer *cmd,
                   struct nvk_meta_save_gfx *save)
{
   struct nvk_descriptor_state *desc = &cmd->state.gfx.descriptors;

   nvk_cmd_take_graphics(cmd);

   struct nv_push *p = nvk_cmd_buffer_push(cmd, 10);
   P_IMMD(p, NV9097, SET_MME_SHADOW_RAM_CONTROL, MODE_METHOD_PASSTHROUGH);
   P_IMMD(p, NV9097, SET_RENDER_ENABLE_OVERRIDE, MODE_ALWAYS_RENDER);
   P_IMMD(p, NV9097, SET_STATISTICS_COUNTER, {
      .da_vertices_generated_enable = false,
      .da_primitives_generated_enable = false,
      .vs_invocations_enable = false,
      .gs_invocations_enable = false,
      .gs_primitives_generated_enable = false,
      .streaming_primitives_succeeded_enable = false,
      .streaming_primitives_needed_enable = false,
      .clipper_invocations_enable = false,
      .clipper_primitives_generated_enable = false,
      .ps_invocations_enable = false,
      .ti_invocations_enable = false,
      .ts_invocations_enable = false,
      .ts_primitives_generated_enable = false,
      .total_streaming_primitives_needed_succeeded_enable = false,
      .vtg_primitives_out_enable = false,
   });
   P_IMMD(p, NV9097, SET_ZPASS_PIXEL_COUNT, ENABLE_FALSE);
   P_IMMD(p, NV9097, SET_MME_SHADOW_RAM_CONTROL, MODE_METHOD_TRACK_WITH_FILTER);

   cmd->state.gfx.emitted_states = 0;
   save->dynamic = cmd->vk.dynamic_graphics_state;
   save->_dynamic_vi = cmd->state.gfx._dynamic_vi;
   save->_dynamic_sl = cmd->state.gfx._dynamic_sl;

   STATIC_ASSERT(sizeof(cmd->state.gfx.shaders) == sizeof(save->shaders));
   memcpy(save->shaders, cmd->state.gfx.shaders, sizeof(save->shaders));
   save->pipeline_shader_stages = cmd->vk.pipeline_shader_stages;

   save->vb0 = cmd->state.gfx.vb0;

   save->desc0 = nvk_meta_begin_push_desc(cmd, desc);
   nvk_descriptor_state_get_root(desc, sets[0], &save->desc0_set_addr);

   nvk_descriptor_state_get_root_array(desc, set_dynamic_buffer_start,
                                       0, NVK_MAX_SETS,
                                       save->set_dynamic_buffer_start);
   nvk_descriptor_state_get_root_array(desc, push, 0, NVK_MAX_PUSH_SIZE,
                                       save->push);
   save->push_known = desc->tracking.push_known;
}

/* States which an application may leave alone because it hasn't enabled the
 * extension or feature they belong to.  Then they have their default, which can
 * be emitted together with others.  Everything else has to be set before it
 * matters.
 */
#define NVK_OPTIONAL_DYNAMIC_STATE(name) \
   BITFIELD64_BIT(MESA_VK_DYNAMIC_##name)
static const uint64_t nvk_optional_dynamic_states =
   NVK_OPTIONAL_DYNAMIC_STATE(TS_DOMAIN_ORIGIN) |
   NVK_OPTIONAL_DYNAMIC_STATE(VP_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE) |
   NVK_OPTIONAL_DYNAMIC_STATE(VP_DEPTH_CLAMP_RANGE) |
   NVK_OPTIONAL_DYNAMIC_STATE(DR_RECTANGLES) |
   NVK_OPTIONAL_DYNAMIC_STATE(DR_MODE) |
   NVK_OPTIONAL_DYNAMIC_STATE(DR_ENABLE) |
   NVK_OPTIONAL_DYNAMIC_STATE(RS_DEPTH_CLAMP_ENABLE) |
   NVK_OPTIONAL_DYNAMIC_STATE(RS_DEPTH_CLIP_ENABLE) |
   NVK_OPTIONAL_DYNAMIC_STATE(RS_CONSERVATIVE_MODE) |
   NVK_OPTIONAL_DYNAMIC_STATE(RS_EXTRA_PRIMITIVE_OVERESTIMATION_SIZE) |
   NVK_OPTIONAL_DYNAMIC_STATE(RS_PROVOKING_VERTEX) |
   NVK_OPTIONAL_DYNAMIC_STATE(RS_RASTERIZATION_STREAM) |
   NVK_OPTIONAL_DYNAMIC_STATE(RS_LINE_MODE) |
   NVK_OPTIONAL_DYNAMIC_STATE(RS_LINE_STIPPLE_ENABLE) |
   NVK_OPTIONAL_DYNAMIC_STATE(FSR) |
   NVK_OPTIONAL_DYNAMIC_STATE(MS_ALPHA_TO_ONE_ENABLE) |
   NVK_OPTIONAL_DYNAMIC_STATE(MS_SAMPLE_LOCATIONS_ENABLE) |
   NVK_OPTIONAL_DYNAMIC_STATE(CB_LOGIC_OP_ENABLE) |
   NVK_OPTIONAL_DYNAMIC_STATE(CB_COLOR_WRITE_ENABLES) |
   NVK_OPTIONAL_DYNAMIC_STATE(COLOR_ATTACHMENT_MAP);

static uint64_t
nvk_dynamic_states(const BITSET_WORD *bits)
{
   return bits[0] | ((uint64_t)bits[1] << 32);
}

static void
nvk_set_dynamic_states(BITSET_WORD *bits, uint64_t states)
{
   bits[0] = states;
   bits[1] = states >> 32;
}

static void
nvk_meta_restore_dynamic_state(struct nvk_cmd_buffer *cmd,
                               struct nvk_meta_save_gfx *save)
{
   struct vk_dynamic_graphics_state *dyn = &cmd->vk.dynamic_graphics_state;
   struct nvk_graphics_state *gfx = &cmd->state.gfx;

   /* Whatever meta changed was dirty from then on, until it was emitted.  The
    * hardware still has the application's version of everything else, for the
    * properties of the render pass which nvk_graphics_state::pass knows about.
    */
   uint64_t dirty = gfx->emitted_states | nvk_dynamic_states(dyn->dirty);

   uint64_t set = nvk_dynamic_states(save->dynamic.set);
   const uint64_t defaults = dirty & ~set & nvk_optional_dynamic_states;
   dirty &= set;

   if (unlikely(defaults)) {
      /* Most of these are at their default now, and if we remember that they
       * will not have to be emitted again.
       */
      nvk_set_dynamic_states(dyn->dirty, 0);
      nvk_set_dynamic_states(save->dynamic.set, defaults);
      vk_dynamic_graphics_state_copy(dyn, &save->dynamic);
      dirty |= nvk_dynamic_states(dyn->dirty);
      set |= defaults;
   }

   assert(save->dynamic.vi == &gfx->_dynamic_vi);
   assert(save->dynamic.ms.sample_locations == &gfx->_dynamic_sl);
   *dyn = save->dynamic;
   gfx->_dynamic_vi = save->_dynamic_vi;
   gfx->_dynamic_sl = save->_dynamic_sl;
   nvk_set_dynamic_states(dyn->set, set);
   nvk_set_dynamic_states(dyn->dirty, dirty);
}

static void
nvk_meta_end_gfx(struct nvk_cmd_buffer *cmd,
                 struct nvk_meta_save_gfx *save)
{
   struct nvk_descriptor_state *desc = &cmd->state.gfx.descriptors;

   nvk_meta_end_push_desc(cmd, desc, &save->desc0);

   switch (save->desc0.type) {
   case NVK_DESCRIPTOR_SET_TYPE_NONE:
      break;

   case NVK_DESCRIPTOR_SET_TYPE_SET:
   case NVK_DESCRIPTOR_SET_TYPE_BUFFER:
      nvk_descriptor_state_set_addr(desc, 0, save->desc0_set_addr);
      break;

   case NVK_DESCRIPTOR_SET_TYPE_PUSH:
      desc->push_dirty |= BITFIELD_BIT(0);
      desc->flush |= NVK_DESCRIPTOR_FLUSH_PUSH_SETS;
      break;

   default:
      UNREACHABLE("Unknown descriptor set type");
   }
   nvk_cmd_dirty_cbufs_for_descriptors(cmd, ~0, 0, 1);

   /* Restore set_dynaic_buffer_start because meta binding set 0 can disturb
    * all dynamic buffers starts for all sets.
    */
   nvk_descriptor_state_set_dynamic_starts(desc, save->set_dynamic_buffer_start);

   nvk_meta_restore_dynamic_state(cmd, save);

   for (uint32_t stage = 0; stage < ARRAY_SIZE(save->shaders); stage++) {
      if (stage == MESA_SHADER_COMPUTE)
         continue;

      nvk_cmd_bind_graphics_shader(cmd, stage, save->shaders[stage]);
   }

   /* Meta binds pipelines, even when the application uses shader objects.
    * Restore the common runtime's binding provenance with the shaders;
    * otherwise a later partial CmdBindShadersEXT unbinds every graphics
    * stage as if the temporary meta pipeline were still bound.
    */
   cmd->vk.pipeline_shader_stages = save->pipeline_shader_stages;

   nvk_cmd_bind_vertex_buffer(cmd, 0, save->vb0);

   /* Blocks the application never pushed have no value to restore */
   u_foreach_bit(b, save->push_known) {
      const uint32_t offset = b * NVK_ROOT_PUSH_BLOCK_SIZE;
      nvk_descriptor_state_set_push(desc, offset, NVK_ROOT_PUSH_BLOCK_SIZE,
                                    &save->push[offset]);
   }

   /* Replay the previous state from shadow RAM */
   struct nv_push *p = nvk_cmd_buffer_push(cmd, 10);
   P_IMMD(p, NV9097, SET_MME_SHADOW_RAM_CONTROL, MODE_METHOD_REPLAY);
   P_IMMD(p, NV9097, SET_ZPASS_PIXEL_COUNT, ENABLE_FALSE);
   P_IMMD(p, NV9097, SET_STATISTICS_COUNTER, {});
   P_IMMD(p, NV9097, SET_RENDER_ENABLE_OVERRIDE, MODE_USE_RENDER_ENABLE);
   P_IMMD(p, NV9097, SET_MME_SHADOW_RAM_CONTROL, MODE_METHOD_TRACK_WITH_FILTER);
}

static void
nvk_meta_begin_compute(struct nvk_cmd_buffer *cmd,
                       struct nvk_meta_save_compute *save)
{
   struct nvk_compute_state *cs = &cmd->state.cs;
   struct nvk_descriptor_state *desc = &cs->descriptors;
   const struct nvk_root_descriptor_table *root =
      nvk_descriptor_state_root(desc);
   assert(desc->flush_root == NULL);

   save->shader = cs->shader;
   save->pipeline_shader_stages = cmd->vk.pipeline_shader_stages;
   save->active_compute_invocations_query =
      cs->active_compute_invocations_query;
   save->inherited_pipeline_statistics = cmd->state.inherited_pipeline_statistics;
   save->root = cs->root;

   save->push_dirty = desc->push_dirty;
   save->flush = desc->flush;
   save->tracking = desc->tracking;
   save->desc0_set_addr = root->sets[0];
   memcpy(save->base_group, root->cs.base_group, sizeof(save->base_group));
   memcpy(save->group_count, root->cs.group_count, sizeof(save->group_count));
   memcpy(save->push, root->push, sizeof(save->push));
   save->desc0 = nvk_meta_begin_push_desc(cmd, desc);

   /* Meta dispatches don't count and get root tables of their own */
   cs->shader = NULL;
   cs->active_compute_invocations_query = false;
   /* Secondary command buffers can inherit the primary's query even if
    * they never began a query of their own. Only count application work.
    */
   cmd->state.inherited_pipeline_statistics &=
      ~VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
   cs->root = (struct nvk_compute_root) { 0 };

   struct nv_push *p = nvk_cmd_buffer_push(cmd, 1);
   P_IMMD_WORD(p, NV90C0, SET_RENDER_ENABLE_OVERRIDE, MODE_ALWAYS_RENDER);
}

static void
nvk_meta_end_compute(struct nvk_cmd_buffer *cmd,
                     struct nvk_meta_save_compute *save)
{
   struct nvk_compute_state *cs = &cmd->state.cs;
   struct nvk_descriptor_state *desc = &cs->descriptors;
   struct nvk_root_descriptor_table *root =
      (struct nvk_root_descriptor_table *)desc->root;

   struct nv_push *p = nvk_cmd_buffer_push(cmd, 1);
   P_IMMD_WORD(p, NV90C0, SET_RENDER_ENABLE_OVERRIDE, MODE_USE_RENDER_ENABLE);

   nvk_meta_end_push_desc(cmd, desc, &save->desc0);
   memcpy(root->push, save->push, sizeof(save->push));
   memcpy(root->cs.group_count, save->group_count, sizeof(save->group_count));
   memcpy(root->cs.base_group, save->base_group, sizeof(save->base_group));
   root->sets[0] = save->desc0_set_addr;
   desc->tracking = save->tracking;
   desc->flush = save->flush;
   desc->push_dirty = save->push_dirty;

   cs->root = save->root;
   cmd->state.inherited_pipeline_statistics = save->inherited_pipeline_statistics;
   cs->active_compute_invocations_query =
      save->active_compute_invocations_query;
   cmd->vk.pipeline_shader_stages = save->pipeline_shader_stages;
   cs->shader = save->shader;
}

static void
nvk_meta_begin_generic(struct nvk_cmd_buffer *cmd,
                       union nvk_meta_save_generic *save,
                       VkPipelineBindPoint engine)
{
   if (engine == VK_PIPELINE_BIND_POINT_GRAPHICS) {
      nvk_meta_begin_gfx(cmd, &save->gfx);
   } else {
      assert(engine == VK_PIPELINE_BIND_POINT_COMPUTE);
      nvk_meta_begin_compute(cmd, &save->compute);
   }
}

static void
nvk_meta_end_generic(struct nvk_cmd_buffer *cmd,
                     union nvk_meta_save_generic *save,
                     VkPipelineBindPoint engine)
{
   if (engine == VK_PIPELINE_BIND_POINT_GRAPHICS) {
      nvk_meta_end_gfx(cmd, &save->gfx);
   } else {
      assert(engine == VK_PIPELINE_BIND_POINT_COMPUTE);
      nvk_meta_end_compute(cmd, &save->compute);
   }
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdBlitImage2(VkCommandBuffer commandBuffer,
                  const VkBlitImageInfo2 *pBlitImageInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   struct nvk_meta_save_gfx save;
   nvk_meta_begin_gfx(cmd, &save);

   vk_meta_blit_image2(&cmd->vk, &dev->meta, pBlitImageInfo);

   nvk_meta_end_gfx(cmd, &save);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdResolveImage2(VkCommandBuffer commandBuffer,
                     const VkResolveImageInfo2 *pResolveImageInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   struct nvk_meta_save_gfx save;
   nvk_meta_begin_gfx(cmd, &save);

#ifdef _WIN32
   const struct nvk_resolve_format_info *typed =
      vk_find_struct_const(pResolveImageInfo->pNext, NVK_RESOLVE_FORMAT_INFO_MESA);
   if (typed) {
      VK_FROM_HANDLE(vk_image, src, pResolveImageInfo->srcImage);
      VK_FROM_HANDLE(vk_image, dst, pResolveImageInfo->dstImage);
      const struct nvk_physical_device *pdev = nvk_device_physical(dev);
      const VkFormat format = typed->format;
      if (pdev->info.chipset != 0x12e || pdev->info.cls_eng3d != MAXWELL_B ||
          src->base.device != &dev->vk || dst->base.device != &dev->vk ||
          src->samples <= 1 || dst->samples != 1 ||
          !vk_format_is_color(format) || vk_format_is_compressed(format) || vk_format_is_int(format) ||
          vk_format_get_blocksize(src->format) != vk_format_get_blocksize(format) ||
          vk_format_get_blocksize(dst->format) != vk_format_get_blocksize(format) ||
          (src->format != format && !(src->create_flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) ||
          (dst->format != format && !(dst->create_flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_FORMAT_NOT_SUPPORTED);
      } else {
         vk_meta_resolve_image(&cmd->vk, &dev->meta,
            src, format, pResolveImageInfo->srcImageLayout,
            dst, format, pResolveImageInfo->dstImageLayout,
            pResolveImageInfo->regionCount, pResolveImageInfo->pRegions,
            VK_RESOLVE_MODE_AVERAGE_BIT, VK_RESOLVE_MODE_NONE);
      }
   } else
#endif
   {
      vk_meta_resolve_image2(&cmd->vk, &dev->meta, pResolveImageInfo);
   }

   nvk_meta_end_gfx(cmd, &save);
}

void
nvk_meta_resolve_rendering(struct nvk_cmd_buffer *cmd,
                           const VkRenderingInfo *pRenderingInfo)
{
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   struct nvk_meta_save_gfx save;
   nvk_meta_begin_gfx(cmd, &save);

   vk_meta_resolve_rendering(&cmd->vk, &dev->meta, pRenderingInfo);

   nvk_meta_end_gfx(cmd, &save);
}

static bool
nvk_meta_image_copy_gfx_supported(struct nvk_image *img)
{
   if (vk_format_is_depth_or_stencil(img->vk.format))
      return false;
   if (vk_format_is_compressed(img->vk.format))
      return false;
   if (vk_format_get_ycbcr_info(img->vk.format))
      return false;

   assert(img->plane_count == 1);
   const struct nvk_image_plane *plane = &img->planes[0];
   const struct nil_image *nil_image = &plane->nil;

   for (int l = 0; l < nil_image->num_levels; l++) {
      const struct nil_image_level *level = &nil_image->levels[l];
      if (level->tiling.z_log2 != 0)
         return false;

      if (level->tiling.gob_type == NIL_GOB_TYPE_LINEAR &&
          !nvk_image_plane_aligned_for_linear_attachment(plane, level))
         return false;
   }
   return true;
}

static bool
nvk_meta_image_copy_compute_supported(struct nvk_image *img)
{
   if (vk_format_is_depth_or_stencil(img->vk.format))
      return false;
   if (vk_format_is_compressed(img->vk.format))
      return false;
   if (vk_format_get_ycbcr_info(img->vk.format))
      return false;

   return true;
}

static inline
uint32_t extent_size(VkExtent3D e) {
   return e.width * e.height * e.depth;
}

static struct vk_meta_copy_image_properties
nvk_meta_copy_get_image_properties(struct nvk_image *img,
                                   bool is_destination)
{
   struct vk_meta_copy_image_properties props = {};

   assert(!vk_format_is_depth_or_stencil(img->vk.format));
   assert(!vk_format_get_ycbcr_info(img->vk.format));

   unsigned blk_sz = vk_format_get_blocksize(img->vk.format);
   props.color.view_format = vk_meta_get_uint_format_for_blk_size(blk_sz);

   const struct nvk_image_plane *plane = &img->planes[0];
   const struct nil_image *nil_image = &plane->nil;

   const struct nil_image_level *level =
      &nil_image->levels[0];

   if (level->tiling.gob_type == NIL_GOB_TYPE_LINEAR) {
      props.tile_size.width = 128;
      props.tile_size.height = 1;
      props.tile_size.depth = 1;
   } else {
      struct nil_Extent4D_Bytes gob_extent =
         nil_gob_type_extent_B(level->tiling.gob_type);
      props.tile_size.width = gob_extent.width / blk_sz;
      props.tile_size.height = gob_extent.height;
      props.tile_size.depth = gob_extent.depth;

      const uint32_t MIN_SIZE = 128;

      if (extent_size(props.tile_size) < MIN_SIZE)
         props.tile_size.height *= MIN2(1 << level->tiling.y_log2,
                                        MIN_SIZE / extent_size(props.tile_size));

      if (extent_size(props.tile_size) < MIN_SIZE)
         props.tile_size.depth *= MIN2(1 << level->tiling.z_log2,
                                       MIN_SIZE / extent_size(props.tile_size));

      if (extent_size(props.tile_size) < MIN_SIZE)
         props.tile_size.width *= MIN_SIZE / extent_size(props.tile_size);
   }
   ASSERTED uint32_t wg_size = extent_size(props.tile_size);
   /* We want the workgroup size to be in this range for occupancy */
   assert(wg_size >= 128 && wg_size <= 512 &&
          util_is_power_of_two_nonzero(wg_size));

   return props;
}

static void
nvk_cmd_copy_image_to_buffer_meta(struct nvk_cmd_buffer *cmd,
                                  const VkCopyImageToBufferInfo2 *pCopyImageToBufferInfo)
{
   VK_FROM_HANDLE(nvk_image, src, pCopyImageToBufferInfo->srcImage);
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   struct vk_meta_copy_image_properties src_img_props =
      nvk_meta_copy_get_image_properties(src, true);

   struct nvk_meta_save_compute save;
   nvk_meta_begin_compute(cmd, &save);
   vk_meta_copy_image_to_buffer(&cmd->vk, &dev->meta, pCopyImageToBufferInfo,
                                &src_img_props);
   nvk_meta_end_compute(cmd, &save);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdCopyImageToBuffer2(VkCommandBuffer commandBuffer,
                          const VkCopyImageToBufferInfo2 *pCopyImageToBufferInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(nvk_image, src, pCopyImageToBufferInfo->srcImage);

   VkQueueFlags queue_flags = nvk_cmd_buffer_queue_flags(cmd);
   if ((queue_flags & VK_QUEUE_COMPUTE_BIT) &&
       nvk_meta_image_copy_compute_supported(src)) {
      nvk_cmd_copy_image_to_buffer_meta(cmd, pCopyImageToBufferInfo);
   } else {
      nvk_cmd_copy_image_to_buffer_ce(cmd, pCopyImageToBufferInfo);
   }
}

static void
nvk_cmd_copy_buffer_to_image_meta(struct nvk_cmd_buffer *cmd,
                                  const VkCopyBufferToImageInfo2 *pCopyBufferToImageInfo,
                                  VkPipelineBindPoint engine)
{
   VK_FROM_HANDLE(nvk_image, dst, pCopyBufferToImageInfo->dstImage);
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   struct vk_meta_copy_image_properties dst_img_props =
      nvk_meta_copy_get_image_properties(dst, true);

   union nvk_meta_save_generic save;
   nvk_meta_begin_generic(cmd, &save, engine);
   vk_meta_copy_buffer_to_image(&cmd->vk, &dev->meta, pCopyBufferToImageInfo,
                                &dst_img_props, engine);
   nvk_meta_end_generic(cmd, &save, engine);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdCopyBufferToImage2(VkCommandBuffer commandBuffer,
                          const VkCopyBufferToImageInfo2 *pCopyBufferToImageInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(nvk_image, dst, pCopyBufferToImageInfo->dstImage);

   VkQueueFlags queue_flags = nvk_cmd_buffer_queue_flags(cmd);
   if ((queue_flags & VK_QUEUE_COMPUTE_BIT) &&
       nvk_meta_image_copy_compute_supported(dst)) {
      nvk_cmd_copy_buffer_to_image_meta(cmd, pCopyBufferToImageInfo,
                              VK_PIPELINE_BIND_POINT_COMPUTE);
   } else {
      nvk_cmd_copy_buffer_to_image_ce(cmd, pCopyBufferToImageInfo);
   }
}

static void
nvk_cmd_copy_image_meta(struct nvk_cmd_buffer *cmd,
                        const VkCopyImageInfo2 *pCopyImageInfo,
                        VkPipelineBindPoint engine)
{
   VK_FROM_HANDLE(nvk_image, src, pCopyImageInfo->srcImage);
   VK_FROM_HANDLE(nvk_image, dst, pCopyImageInfo->dstImage);

   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   struct vk_meta_copy_image_properties src_img_props =
      nvk_meta_copy_get_image_properties(src, false);
   struct vk_meta_copy_image_properties dst_img_props =
      nvk_meta_copy_get_image_properties(dst, true);

   union nvk_meta_save_generic save;
   nvk_meta_begin_generic(cmd, &save, engine);
   vk_meta_copy_image(&cmd->vk, &dev->meta, pCopyImageInfo,
                      &src_img_props, &dst_img_props, engine);
   nvk_meta_end_generic(cmd, &save, engine);
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdCopyImage2(VkCommandBuffer commandBuffer,
                  const VkCopyImageInfo2 *pCopyImageInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(nvk_image, src, pCopyImageInfo->srcImage);
   VK_FROM_HANDLE(nvk_image, dst, pCopyImageInfo->dstImage);

   VkQueueFlags queue_flags = nvk_cmd_buffer_queue_flags(cmd);
   if ((queue_flags & VK_QUEUE_GRAPHICS_BIT) &&
       nvk_meta_image_copy_gfx_supported(src) &&
       nvk_meta_image_copy_gfx_supported(dst)) {
      nvk_cmd_copy_image_meta(cmd, pCopyImageInfo,
                              VK_PIPELINE_BIND_POINT_GRAPHICS);
   } else if ((queue_flags & VK_QUEUE_COMPUTE_BIT) &&
       nvk_meta_image_copy_compute_supported(src) &&
       nvk_meta_image_copy_compute_supported(dst)) {
      nvk_cmd_copy_image_meta(cmd, pCopyImageInfo,
                              VK_PIPELINE_BIND_POINT_COMPUTE);
   } else {
      nvk_cmd_copy_image_ce(cmd, pCopyImageInfo);
   }
}

/* The shaders with which vk_meta copies and fills buffers only read push
 * constants.  Once there is a pipeline, we can run its shader like one of our
 * own, which neither needs the pipeline nor changes what is bound.  So vk_meta
 * only does the first operation of each kind.
 */
static void
nvk_meta_keep_shader(struct nvk_cmd_buffer *cmd, struct nvk_shader **shader)
{
   /* Nothing is bound if vk_meta has failed */
   if (cmd->state.cs.shader != NULL)
      p_atomic_set(shader, cmd->state.cs.shader);
}

static void
nvk_cmd_copy_buffer_region_meta(struct nvk_cmd_buffer *cmd,
                                const VkCopyBufferInfo2 *info,
                                const VkBufferCopy2 *region)
{
   VK_FROM_HANDLE(nvk_buffer, src, info->srcBuffer);
   VK_FROM_HANDLE(nvk_buffer, dst, info->dstBuffer);
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   uint64_t src_addr = vk_buffer_address(&src->vk, region->srcOffset);
   uint64_t dst_addr = vk_buffer_address(&dst->vk, region->dstOffset);
   uint64_t size = region->size;

   const enum vk_meta_buffer_chunk_size_id chunk =
      vk_meta_copy_buffer_chunk_size_id(src_addr, dst_addr, size);
   struct nvk_shader *shader = p_atomic_read(&dev->meta_copy_buffer[chunk]);
   if (unlikely(shader == NULL)) {
      const VkCopyBufferInfo2 region_info = {
         .sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2,
         .srcBuffer = info->srcBuffer,
         .dstBuffer = info->dstBuffer,
         .regionCount = 1,
         .pRegions = region,
      };
      struct nvk_meta_save_compute save;
      nvk_meta_begin_compute(cmd, &save);
      vk_meta_copy_buffer(&cmd->vk, &dev->meta, &region_info);
      nvk_meta_keep_shader(cmd, &dev->meta_copy_buffer[chunk]);
      nvk_meta_end_compute(cmd, &save);
      return;
   }

   /* The shader has 32 bits for offsets */
   const uint32_t wg_size_B =
      dev->meta.buffer_access.optimal_wg_size[chunk] << chunk;
   const uint32_t max_size_B =
      vk_meta_buffer_max_dispatch_size(dev->vk.physical->properties.maxComputeWorkGroupCount[0],
                                       wg_size_B);

   while (size > 0) {
      const struct vk_meta_copy_buffer_info push = {
         .src_addr = src_addr,
         .dst_addr = dst_addr,
         .size = MIN2(size, max_size_B),
      };
      nvk_cmd_dispatch_shader(cmd, shader, &push, sizeof(push),
                              DIV_ROUND_UP(push.size, wg_size_B), 1, 1);
      src_addr += push.size;
      dst_addr += push.size;
      size -= push.size;
   }
}

static void
nvk_cmd_copy_buffer_meta(struct nvk_cmd_buffer *cmd,
                         const VkCopyBufferInfo2 *pCopyBufferInfo)
{
   for (uint32_t r = 0; r < pCopyBufferInfo->regionCount; r++) {
      nvk_cmd_copy_buffer_region_meta(cmd, pCopyBufferInfo,
                                      &pCopyBufferInfo->pRegions[r]);
   }
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdCopyBuffer2(VkCommandBuffer commandBuffer,
                   const VkCopyBufferInfo2 *pCopyBufferInfo)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   VkQueueFlags queue_flags = nvk_cmd_buffer_queue_flags(cmd);
   if (queue_flags & VK_QUEUE_COMPUTE_BIT) {
      nvk_cmd_copy_buffer_meta(cmd, pCopyBufferInfo);
   } else {
      nvk_cmd_copy_buffer_ce(cmd, pCopyBufferInfo);
   }
}

static void
nvk_cmd_fill_buffer_meta(struct nvk_cmd_buffer *cmd,
                         VkBuffer dstBuffer,
                         VkDeviceSize dstOffset,
                         VkDeviceSize size,
                         uint32_t data)
{
   VK_FROM_HANDLE(nvk_buffer, dst, dstBuffer);
   struct nvk_device *dev = nvk_cmd_buffer_device(cmd);

   struct nvk_shader *shader = p_atomic_read(&dev->meta_fill_buffer);
   if (unlikely(shader == NULL)) {
      struct nvk_meta_save_compute save;
      nvk_meta_begin_compute(cmd, &save);
      vk_meta_fill_buffer(&cmd->vk, &dev->meta, dstBuffer, dstOffset, size,
                          data);
      nvk_meta_keep_shader(cmd, &dev->meta_fill_buffer);
      nvk_meta_end_compute(cmd, &save);
      return;
   }

   uint64_t dst_addr = vk_buffer_address(&dst->vk, dstOffset);
   size = vk_buffer_range(&dst->vk, dstOffset, size) & ~(VkDeviceSize)3;

   const uint32_t wg_size_B = 4 *
      dev->meta.buffer_access.optimal_wg_size[VK_META_BUFFER_4_BYTE_CHUNK];
   const uint32_t max_size_B =
      vk_meta_buffer_max_dispatch_size(dev->vk.physical->properties.maxComputeWorkGroupCount[0],
                                       wg_size_B);

   while (size > 0) {
      const struct vk_meta_fill_buffer_info push = {
         .buf_addr = dst_addr,
         .data = data,
         .size = MIN2(size, max_size_B),
      };
      nvk_cmd_dispatch_shader(cmd, shader, &push, sizeof(push),
                              DIV_ROUND_UP(push.size, wg_size_B), 1, 1);
      dst_addr += push.size;
      size -= push.size;
   }
}

VKAPI_ATTR void VKAPI_CALL
nvk_CmdFillBuffer(VkCommandBuffer commandBuffer,
                  VkBuffer dstBuffer,
                  VkDeviceSize dstOffset,
                  VkDeviceSize size,
                  uint32_t data)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, commandBuffer);

   VkQueueFlags queue_flags = nvk_cmd_buffer_queue_flags(cmd);
   if (queue_flags & VK_QUEUE_COMPUTE_BIT) {
      nvk_cmd_fill_buffer_meta(cmd, dstBuffer, dstOffset, size, data);
   } else {
      VK_FROM_HANDLE(nvk_buffer, dst_buffer, dstBuffer);

      uint64_t dst_addr = vk_buffer_address(&dst_buffer->vk, dstOffset);
      size = vk_buffer_range(&dst_buffer->vk, dstOffset, size);

      nvk_cmd_fill_memory_ce(cmd, dst_addr, size, data);
   }
}
