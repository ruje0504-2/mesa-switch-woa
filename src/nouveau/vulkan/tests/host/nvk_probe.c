/* SPDX-License-Identifier: MIT */
#include "nvk_probe.h"

#include "nvk_buffer.h"
#include "nvk_cmd_buffer.h"
#include "nvk_descriptor_set_layout.h"
#include "nvk_device.h"
#include "nvk_image.h"
#include "nvk_image_view.h"
#include "nvk_mme.h"
#include "nvk_shader.h"

#include "vk_pipeline_layout.h"

#include "clb0b5.h"

static struct nvk_probe_shader
probe(const struct nvk_shader *shader)
{
   const bool compute = shader->info.stage == MESA_SHADER_COMPUTE;
   return (struct nvk_probe_shader) {
      .shader = shader,
      .group = compute ? NVK_PROBE_COMPUTE_GROUP : nvk_cbuf_binding_for_stage(shader->info.stage, false),
      .program = shader->hdr_addr,
      .registers = shader->info.num_gprs,
      .bindings = shader->cbuf_map.cbuf_count,
   };
}

struct nvk_probe_shader
nvk_probe_shader_object(VkShaderEXT handle)
{
   VK_FROM_HANDLE(nvk_shader, shader, handle);
   return probe(shader);
}

VkShaderEXT
nvk_probe_shader_handle(const struct nvk_probe_shader *shader)
{
   return nvk_shader_to_handle((struct nvk_shader *)shader->shader);
}

struct nvk_probe_shader
nvk_probe_bound_shader(VkCommandBuffer handle, VkShaderStageFlagBits stage)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, handle);
   return probe(stage == VK_SHADER_STAGE_COMPUTE_BIT ? cmd->state.cs.shader :
                cmd->state.gfx.shaders[vk_to_mesa_shader_stage(stage)]);
}

bool
nvk_probe_query_copy_shader(VkDevice handle, struct nvk_probe_shader *shader)
{
   VK_FROM_HANDLE(nvk_device, dev, handle);
   if (!dev->copy_queries)
      return false;
   *shader = probe(dev->copy_queries);
   return true;
}

uint32_t
nvk_probe_pushes(VkCommandBuffer handle, struct nvk_probe_push *pushes, uint32_t max)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, handle);
   uint32_t count = 0;
   util_dynarray_foreach(&cmd->pushes, struct nvk_cmd_push, push) {
      if (!push->range)
         continue;
      if (count < max) {
         pushes[count] = (struct nvk_probe_push) {
            .words = push->map, .address = push->addr, .bytes = push->range,
            .incomplete = push->incomplete, .has_header = push->has_header,
         };
      }
      count++;
   }
   return count;
}

const char *
nvk_probe_shader_asm(const struct nvk_probe_shader *shader)
{
   return ((const struct nvk_shader *)shader->shader)->asm_str;
}

const uint64_t *
nvk_probe_shader_code(const struct nvk_probe_shader *shader, uint32_t *bytes)
{
   const struct nvk_shader *s = shader->shader;
   *bytes = s->code_size;
   return s->code_ptr;
}

bool
nvk_probe_root_read_known(const struct nvk_probe_shader *shader, uint32_t offset, uint32_t bytes)
{
#ifdef NVK_ROOT_PUSH_BLOCK_SIZE
   const struct nvk_root_reads *reads = &((const struct nvk_shader *)shader->shader)->cbuf_map.root_reads;
   for (uint32_t b = offset; b < offset + bytes; b += 4) {
      const struct nvk_root_descriptor_table *root = NULL;
      const uint32_t sets = nvk_root_descriptor_offset(sets), push = nvk_root_descriptor_offset(push);
      const uint32_t starts = nvk_root_descriptor_offset(set_dynamic_buffer_start);
      const uint32_t dynamic = nvk_root_descriptor_offset(dynamic_buffers);
      const uint32_t base = nvk_root_descriptor_offset(cs.base_group);
      const uint32_t count = nvk_root_descriptor_offset(cs.group_count);
#if defined(NVK_TGD3D_NATIVE_VERSION) && NVK_TGD3D_NATIVE_VERSION >= 2
      if (shader->group != NVK_PROBE_COMPUTE_GROUP &&
          ((b == nvk_probe_root_base_vertex() && !reads->base_vertex) ||
           (b == nvk_probe_root_base_instance() && !reads->base_instance)))
         return false;
#endif
      if (shader->group == NVK_PROBE_COMPUTE_GROUP && b < sets &&
          !(b - base < sizeof(root->cs.base_group) ? reads->base_group :
            b - count < sizeof(root->cs.group_count) ? reads->group_count : reads->other))
         return false;
      if (b >= sets && b < sets + sizeof(root->sets) &&
          !(reads->sets & (1u << (b - sets) / sizeof(root->sets[0]))))
         return false;
      if (b >= starts && b < starts + sizeof(root->set_dynamic_buffer_start) && !reads->dynamic_starts)
         return false;
      if (b >= dynamic && b < dynamic + sizeof(root->dynamic_buffers) && !reads->dynamic_buffers)
         return false;
      if (b >= push && b < push + sizeof(root->push) &&
          !(reads->push & (1u << (b - push) / NVK_ROOT_PUSH_BLOCK_SIZE)))
         return false;
   }
#endif
   return true;
}

uint32_t
nvk_probe_layout_bindings(VkPipelineLayout handle, uint32_t set, struct nvk_probe_binding *bindings, uint32_t max)
{
   VK_FROM_HANDLE(vk_pipeline_layout, layout, handle);
   if (set >= layout->set_count || !layout->set_layouts[set])
      return 0;
   const struct nvk_descriptor_set_layout *of = vk_to_nvk_descriptor_set_layout(layout->set_layouts[set]);
   for (uint32_t b = 0; b < of->binding_count && b < max; b++) {
      bindings[b] = (struct nvk_probe_binding) {
         .type = of->binding[b].type, .offset = of->binding[b].offset, .stride = of->binding[b].stride,
         .count = of->binding[b].array_size,
      };
   }
   return of->binding_count;
}

uint32_t
nvk_probe_binding_offset(VkDescriptorSetLayout handle, uint32_t binding, uint32_t index)
{
   VK_FROM_HANDLE(nvk_descriptor_set_layout, layout, handle);
   assert(binding < layout->binding_count);
   return layout->binding[binding].offset + index * layout->binding[binding].stride;
}

int
nvk_probe_binding_dynamic(VkDescriptorSetLayout handle, uint32_t binding, uint32_t index)
{
   VK_FROM_HANDLE(nvk_descriptor_set_layout, layout, handle);
   assert(binding < layout->binding_count);
   return vk_descriptor_type_is_dynamic(layout->binding[binding].type) ?
      layout->binding[binding].dynamic_buffer_index + index : -1;
}

static int
find(const struct nvk_shader *shader, enum nvk_cbuf_type type, uint32_t set,
     uint32_t desc_offset, int dynamic_index)
{
   for (uint32_t i = 0; i < shader->cbuf_map.cbuf_count; i++) {
      const struct nvk_cbuf *cbuf = &shader->cbuf_map.cbufs[i];
      if (cbuf->type != type || cbuf->desc_set != set)
         continue;
      if (type == NVK_CBUF_TYPE_UBO_DESC && cbuf->desc_offset != desc_offset)
         continue;
      if (type == NVK_CBUF_TYPE_DYNAMIC_UBO && cbuf->dynamic_idx != dynamic_index)
         continue;
      return i;
   }
   return -1;
}

int
nvk_probe_ubo_slot(const struct nvk_probe_shader *probe, uint32_t set,
                   uint32_t desc_offset, int dynamic_index)
{
   return find(probe->shader, dynamic_index >= 0 ? NVK_CBUF_TYPE_DYNAMIC_UBO : NVK_CBUF_TYPE_UBO_DESC,
               set, desc_offset, dynamic_index);
}

int
nvk_probe_set_slot(const struct nvk_probe_shader *probe, uint32_t set)
{
   return find(probe->shader, NVK_CBUF_TYPE_DESC_SET, set, 0, 0);
}

int
nvk_probe_data_slot(const struct nvk_probe_shader *probe, uint64_t *address)
{
   *address = ((const struct nvk_shader *)probe->shader)->data_addr;
   return find(probe->shader, NVK_CBUF_TYPE_SHADER_DATA, 0, 0, 0);
}

uint64_t
nvk_probe_buffer_address(VkBuffer handle)
{
   VK_FROM_HANDLE(nvk_buffer, buffer, handle);
   return vk_buffer_address(&buffer->vk, 0);
}

uint64_t
nvk_probe_image_address(VkImage handle)
{
   VK_FROM_HANDLE(nvk_image, image, handle);
   return nvk_image_base_address(image, 0);
}

uint64_t
nvk_probe_image_bytes(VkImage handle)
{
   VK_FROM_HANDLE(nvk_image, image, handle);
   return nvk_image_size_B(image, 0);
}

bool
nvk_probe_image_level(VkImage handle, uint64_t address, struct nvk_probe_level *out)
{
   VK_FROM_HANDLE(nvk_image, image, handle);
   const struct nvk_image_plane *plane = &image->planes[0];
   const struct nil_image *nil = &plane->nil;
   const uint64_t begin = nvk_image_plane_base_address(plane);
   if (address < begin || address - begin >= nil->size_B)
      return false;
   const uint32_t layer = image->vk.array_layers > 1 ? (address - begin) / nil->array_stride_B : 0;
   const uint64_t offset = address - begin - layer * (uint64_t)nil->array_stride_B;
   uint32_t level = image->vk.mip_levels - 1;
   while (level && nil->levels[level].offset_B > offset)
      level--;
   const struct nil_image_level *lvl = &nil->levels[level];
   const enum pipe_format format = nil->format.p_format;
   const uint32_t samples_y = image->vk.samples >= 16 ? 4 : image->vk.samples >= 4 ? 2 : 1;
   const uint32_t height = u_minify(image->vk.extent.height, level) * samples_y;
   *out = (struct nvk_probe_level) {
      .level = level,
      .layer = layer,
      .offset = offset - lvl->offset_B,
      .row_stride = lvl->row_stride_B,
      .height = DIV_ROUND_UP(height, util_format_get_blockheight(format)),
      .depth = u_minify(image->vk.extent.depth, level),
      .element_bytes = util_format_get_blocksize(format),
      .blocks = NVVAL(NVB0B5, SET_DST_BLOCK_SIZE, HEIGHT, lvl->tiling.y_log2) |
                NVVAL(NVB0B5, SET_DST_BLOCK_SIZE, DEPTH, lvl->tiling.z_log2) |
                NVDEF(NVB0B5, SET_DST_BLOCK_SIZE, GOB_HEIGHT, GOB_HEIGHT_FERMI_8),
      .linear = lvl->tiling.gob_type == NIL_GOB_TYPE_LINEAR,
   };
   return true;
}

uint32_t
nvk_probe_storage_image(VkImageView handle)
{
   VK_FROM_HANDLE(nvk_image_view, view, handle);
   return view->planes[0].storage_desc_index;
}

uint32_t
nvk_probe_root_set(uint32_t set)
{
   return nvk_root_descriptor_offset(sets) + set * sizeof(struct nvk_buffer_address);
}

uint32_t
nvk_probe_root_dynamic_start(uint32_t set)
{
   return nvk_root_descriptor_offset(set_dynamic_buffer_start) + set;
}

uint32_t
nvk_probe_root_dynamic_buffer(uint32_t component, uint32_t index)
{
   return nvk_root_descriptor_offset(dynamic_buffers) +
          (component * NVK_MAX_DYNAMIC_BUFFERS + index) * sizeof(uint32_t);
}

uint32_t
nvk_probe_root_base_vertex(void)
{
   return nvk_root_descriptor_offset(draw.vs.base_vertex);
}

uint32_t
nvk_probe_root_base_instance(void)
{
   return nvk_root_descriptor_offset(draw.vs.base_instance);
}

uint32_t
nvk_probe_root_view_index(void)
{
   return nvk_root_descriptor_offset(draw.view_index);
}

uint32_t
nvk_probe_root_base_group(void)
{
   return nvk_root_descriptor_offset(cs.base_group);
}

uint32_t
nvk_probe_root_group_count(void)
{
   return nvk_root_descriptor_offset(cs.group_count);
}

uint32_t
nvk_probe_root_push(void)
{
   return nvk_root_descriptor_offset(push);
}

uint32_t
nvk_probe_root_size(void)
{
   return sizeof(struct nvk_root_descriptor_table);
}

uint32_t
nvk_probe_root_part_end(uint32_t offset)
{
   const uint32_t ends[] = {
      nvk_root_descriptor_offset(sets),
      nvk_root_descriptor_offset(set_dynamic_buffer_start),
      nvk_root_descriptor_offset(printf_buffer_addr),
      nvk_root_descriptor_offset(dynamic_buffers),
      nvk_root_descriptor_offset(push),
   };
   for (uint32_t i = 0; i < ARRAY_SIZE(ends); i++) {
      if (offset < ends[i])
         return ends[i];
   }
   return nvk_probe_root_size();
}

uint32_t
nvk_probe_empty_buffer_register(void)
{
   return NVK_SET_MME_SCRATCH(ZERO_ADDR_HI);
}

bool
nvk_probe_macro_keeps_state(uint32_t macro)
{
   switch (macro) {
   case NVK_MME_UPDATE_WINDOW_CLIP:
   case NVK_MME_SET_TESS_PARAMS:
   case NVK_MME_SET_ANTI_ALIAS:
   case NVK_MME_SET_Z_CLAMP:
   case NVK_MME_SET_VIEWPORT_MIN_MAX_Z:
   case NVK_MME_SET_CONSERVATIVE_RASTER_STATE:
   case NVK_MME_SET_STATISTICS_COUNTERS:
      return true;
   default:
      return false;
   }
}
