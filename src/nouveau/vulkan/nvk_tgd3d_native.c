/* SPDX-License-Identifier: MIT
 *
 * What the tgd3d frontend needs for commands which it records and submits
 * itself, and for objects in memory of its own, see struct nvk_tgd3d_native_api.
 */
#include "nvk_tgd3d_binding.h"

#include "nvk_buffer.h"
#include "nvk_cmd_buffer.h"
#include "nvk_descriptor_set.h"
#include "nvk_device.h"
#include "nvk_format.h"
#include "nvk_image.h"
#include "nvk_image_view.h"
#include "nvk_mme.h"
#include "nvk_physical_device.h"
#include "nvk_queue.h"
#include "nvk_shader.h"
#include "nvkmd/nvkmd.h"
#ifdef _WIN32
#include "nvkmd/windows/nvkmd_windows.h"
#endif

#include "nv_push_cl9097.h"
#include "nv_push_clb197.h"

static_assert(sizeof(((struct nvk_image_view *)0)->target.dw) ==
              NVK_TGD3D_NATIVE_TARGET_WORDS * sizeof(uint32_t),
              "The frontend knows the words of a target by their position");

static_assert(NVK_TGD3D_NATIVE_PIECE * sizeof(uint32_t) == NVK_CMD_MEM_SIZE,
              "A piece fits into the memory of a command buffer");
static_assert(NVKMD_EXEC_HEADER_SIZE_B == 32,
              "The frontend has room for the header of a submission");

static_assert(NVK_TGD3D_NATIVE_FIRST_BINDING == NVK_FIRST_STABLE_CBUF_SLOT &&
              NVK_TGD3D_NATIVE_FIRST_BINDING + NVK_TGD3D_NATIVE_BINDINGS ==
              ARRAY_SIZE(((struct nvk_cbuf_map *)0)->cbufs),
              "The frontend knows where place_gfx_cbufs() puts a buffer");

/* Everything a draw needs besides the methods of the shader has to be in the
 * hardware's constant buffers, where the frontend expects it: the root table,
 * the shader's own data, and buffers of the set which the frontend replaces
 * slot by slot.
 */
static bool
nvk_tgd3d_native_bindings(const struct nvk_shader *shader)
{
   const struct nvk_cbuf_map *map = &shader->cbuf_map;

   /* The frontend sends draw parameters, sample locations and handles, which
    * take the place of dynamic buffers.  The rest of the root table stays as
    * NVK left it.
    */
   if (map->root_reads.sets || map->root_reads.push ||
       map->root_reads.dynamic_starts)
      return false;

   for (uint32_t c = 0; c < map->cbuf_count; c++) {
      const struct nvk_cbuf *cbuf = &map->cbufs[c];
      switch (cbuf->type) {
      case NVK_CBUF_TYPE_INVALID:
         break;
      case NVK_CBUF_TYPE_ROOT_DESC:
         if (c != 0)
            return false;
         break;
      case NVK_CBUF_TYPE_SHADER_DATA:
         if (c != 1)
            return false;
         break;
      case NVK_CBUF_TYPE_UBO_DESC: {
         const uint32_t ubo =
            cbuf->desc_offset / sizeof(union nvk_buffer_descriptor);
         if (cbuf->desc_set != 0 || nvk_tgd3d_native_buffer(ubo) != c)
            return false;
         break;
      }
      default:
         return false;
      }
   }
   return true;
}

/* The parameters of a draw which this shader sees.  Direct3D numbers vertices
 * from the first one of the draw, so whoever reads the number of the hardware
 * also needs to know where that starts.
 */
static uint8_t
nvk_tgd3d_draw_parameters(const struct nvk_shader *shader)
{
   if (shader->info.stage != MESA_SHADER_VERTEX)
      return 0;

   /* Bit of the attribute 0x2fc in the program header */
   const bool vertex_id = shader->info.hdr[10] >> 31;
   const struct nvk_root_reads *reads = &shader->cbuf_map.root_reads;
   return (vertex_id || reads->base_vertex ? NVK_TGD3D_NATIVE_READS_VERTEX : 0) |
          (reads->base_instance ? NVK_TGD3D_NATIVE_READS_INSTANCE : 0);
}

void
nvk_tgd3d_init_native_shader(struct nvk_shader *shader)
{
   if (shader->info.stage > MESA_SHADER_FRAGMENT ||
       !nvk_tgd3d_native_bindings(shader))
      return;

   shader->tgd3d_native = (struct nvk_tgd3d_native_shader) {
      .words = shader->push_dw,
      .setup = shader->setup_id,
      .last_setup = shader->vtgm_setup_id,
      .data_address = shader->data_addr,
      .data_size = shader->data_size,
      .program = shader->hdr_addr,
      .count = shader->push_dw_count,
      .last_count = shader->vtgm_push_dw_count,
      .registers = shader->info.num_gprs,
      .draw_parameters = nvk_tgd3d_draw_parameters(shader),
   };
}

static const struct nvk_tgd3d_native_shader *VKAPI_CALL
nvk_tgd3d_get_native_shader(VkShaderEXT handle)
{
   VK_FROM_HANDLE(nvk_shader, shader, handle);
   if (!shader->tgd3d_native.words)
      return NULL;

   /* As when a command buffer binds it.  If this fails, it fails there too,
    * and the command buffer has the error.
    */
   struct nvk_device *dev =
      container_of(shader->vk.base.device, struct nvk_device, vk);
   if (nvk_device_ensure_slm(dev, shader->info.slm_size,
                             shader->info.crs_size) != VK_SUCCESS)
      return NULL;

   return &shader->tgd3d_native;
}

static const uint32_t *VKAPI_CALL
nvk_tgd3d_get_native_target(VkImageView handle)
{
   VK_FROM_HANDLE(nvk_image_view, view, handle);
   if (!view->has_target ||
       view->planes[0].sample_layout != NIL_SAMPLE_LAYOUT_1X1)
      return NULL;
   return view->target.dw;
}

/* As nvk_image_view_init_target() for a view of this format */
static VkBool32 VKAPI_CALL
nvk_tgd3d_get_image_target(VkImage handle, VkFormat format, uint32_t level,
                           uint32_t layer, uint32_t *words)
{
   VK_FROM_HANDLE(nvk_image, image, handle);
   struct nvk_device *dev =
      container_of(image->vk.base.device, struct nvk_device, vk);
   const struct nvk_image_plane *plane = &image->planes[0];
   /* A blit draws as well, and only wants a destination of transfers. */
   const VkImageUsageFlags drawn =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   if (image->plane_count != 1 || !(image->vk.usage & drawn) ||
       plane->nil.levels[level].tiling.gob_type == NIL_GOB_TYPE_LINEAR ||
       plane->nil.sample_layout != NIL_SAMPLE_LAYOUT_1X1 ||
       !nil_format_supports_color_targets(&nvk_device_physical(dev)->info,
          nvk_format_to_pipe_format(format)))
      return false;

   struct nvk_render_target target;
   nvk_image_get_color_target(image, plane, format, level, layer, &target);
   memcpy(words, target.dw, sizeof(target.dw));
   return true;
}

static uint32_t VKAPI_CALL
nvk_tgd3d_get_native_vertex_format(VkDevice owner, VkFormat format)
{
   VK_FROM_HANDLE(nvk_device, dev, owner);
   const struct nvk_va_format *va =
      nvk_get_va_format(nvk_device_physical(dev), format);

   /* Large 64-bit formats take a second attribute.  Direct3D has none. */
   if (va == NULL || va->bit_widths_high != NVK_VA_BIT_WIDTH_NONE)
      return 0;

   uint32_t value;
   V_NV9097_SET_VERTEX_ATTRIBUTE_A(value, {
      .component_bit_widths   = va->bit_widths,
      .numerical_type         = va->type,
      .swap_r_and_b           = va->swap_rb,
   });
   return value;
}

/* As in nouveau_copy_rect_image() */
static VkBool32 VKAPI_CALL
nvk_tgd3d_get_native_level(VkImage handle, uint32_t level,
                           struct nvk_tgd3d_native_level *info)
{
   VK_FROM_HANDLE(nvk_image, image, handle);
   if (image->plane_count != 1)
      return false;

   const struct nvk_image_plane *plane = &image->planes[0];
   const struct nil_image *nil = &plane->nil;
   const struct nil_image_level *lvl = &nil->levels[level];
   const struct nil_Extent4D_Elements extent =
      nil_extent4d_px_to_el(nil_image_level_extent_px(nil, level),
                            nil->format, nil->sample_layout);
   const struct nil_Extent4D_Samples samples =
      nil_px_extent_sa(nil->sample_layout);
   const enum pipe_format format = nil->format.p_format;
   const uint32_t element_size_B = util_format_get_blocksize(format);
   const bool linear = lvl->tiling.gob_type == NIL_GOB_TYPE_LINEAR;

   /* Rows of slices would need an address of their own */
   if (linear && extent.depth > 1)
      return false;
   assert(linear || (nil_gob_type_height(lvl->tiling.gob_type) == 8 &&
                     lvl->tiling.x_log2 == 0));

   *info = (struct nvk_tgd3d_native_level) {
      .address = nvk_image_plane_base_address(plane) + lvl->offset_B,
      .layer_stride = nil->array_stride_B,
      .row_stride = lvl->row_stride_B,
      .row_elements = lvl->row_stride_B / element_size_B,
      .width = extent.width,
      .height = extent.height,
      .depth = extent.depth,
      .linear = linear,
      .block_height = lvl->tiling.y_log2,
      .block_depth = lvl->tiling.z_log2,
      .element_bytes = element_size_B,
      .samples_x = samples.width,
      .samples_y = samples.height,
      .texels_x = util_format_get_blockwidth(format),
      .texels_y = util_format_get_blockheight(format),
   };
   return true;
}

/* All of it is one plane of texels, and any memory will do for that. */
static VkBool32 VKAPI_CALL
nvk_tgd3d_get_native_memory(VkImage handle,
                            struct nvk_tgd3d_native_memory *info)
{
   VK_FROM_HANDLE(nvk_image, image, handle);
   if (image->plane_count != 1 || image->can_compress ||
       image->zcull.nil.size_B > 0 ||
       image->stencil_copy_temp.nil.size_B > 0 ||
       (image->vk.create_flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) ||
       (image->vk.usage & VK_IMAGE_USAGE_HOST_TRANSFER_BIT))
      return false;

   *info = (struct nvk_tgd3d_native_memory) {
      .size = image->image_size_B,
      .alignment = image->image_align_B,
      .kind = image->planes[0].nil.pte_kind,
   };
   return true;
}

static void VKAPI_CALL
nvk_tgd3d_place_image(VkImage handle, uint64_t address)
{
   VK_FROM_HANDLE(nvk_image, image, handle);
   struct nvk_image_plane *plane = &image->planes[0];
   assert(image->plane_count == 1 && plane->addr == 0 && plane->va == NULL);
   assert(address != 0 && address % image->image_align_B == 0);
   plane->addr = address + plane->plane_offset_B;
}

static VkResult VKAPI_CALL
nvk_tgd3d_place_buffer(VkBuffer handle, uint64_t address)
{
   VK_FROM_HANDLE(nvk_buffer, buffer, handle);
   struct nvk_device *dev =
      container_of(buffer->vk.base.device, struct nvk_device, vk);
   assert(buffer->vk.device_address == 0 && buffer->foreign_mem == NULL);

   VkResult result = nvkmd_dev_import_va(dev->nvkmd, &dev->vk.base, address,
                                         buffer->vk.size,
                                         &buffer->foreign_mem);
   if (result == VK_SUCCESS)
      buffer->vk.device_address = address;
   return result;
}

static VkBool32 VKAPI_CALL
nvk_tgd3d_get_native_queue(VkQueue handle, struct nvk_tgd3d_native_queue *info)
{
   VK_FROM_HANDLE(vk_queue, vk, handle);
   struct nvk_queue *queue = container_of(vk, struct nvk_queue, vk);
   if (!(queue->engines & NVKMD_ENGINE_3D) || !(queue->engines & NVKMD_ENGINE_COPY))
      return false;

   *info = (struct nvk_tgd3d_native_queue) {
      .work = &nvk_queue_device(queue)->queue_work,
   };
#ifdef _WIN32
   info->context = nvkmd_windows_ctx_runtime(queue->exec_ctx, &info->address);
#endif
   return true;
}

static VkResult VKAPI_CALL
nvk_tgd3d_prepare(VkQueue handle)
{
   VK_FROM_HANDLE(vk_queue, queue, handle);
   if (vk_queue_is_lost(queue))
      return VK_ERROR_DEVICE_LOST;

   const VkResult result = nvk_queue_prepare(container_of(queue, struct nvk_queue, vk));
   return result == VK_SUCCESS ? result :
      vk_queue_set_lost(queue, "Nothing can be submitted without NVK");
}

static VkBool32 VKAPI_CALL
nvk_tgd3d_take_graphics(VkCommandBuffer command)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command);
   const bool before = cmd->state.tgd3d_graphics;
   cmd->state.tgd3d_graphics = true;
   return before;
}

static void VKAPI_CALL
nvk_tgd3d_reserve(VkCommandBuffer command, uint32_t words)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command);
   nvk_cmd_buffer_push(cmd, words);

   /* Barriers and reports ask which engine had the last methods.  That is going
    * to be this one, but nobody else will tell.
    */
   cmd->push.last_hdr = NULL;
   cmd->push.last_hdr_dw =
      NVC0_FIFO_PKHDR_SQ(SUBC_NV9097, NV9097_NO_OPERATION, 0);
}

static void VKAPI_CALL
nvk_tgd3d_append(VkCommandBuffer command, uint32_t *words, uint32_t count,
                 uint32_t flags)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command);
   if (flags & NVK_TGD3D_NATIVE_ALONE)
      nvk_cmd_buffer_drop_pushes(cmd);
   nvk_cmd_buffer_push_words(cmd, words, count,
                             flags & NVK_TGD3D_NATIVE_HEADER);
}

void
nvk_tgd3d_negotiate_native(struct nvk_device *dev,
                           const struct nvk_tgd3d_native_query *query)
{
   const struct nv_device_info *info = &nvk_device_physical(dev)->info;
   if (!query || !query->api ||
       query->api->version != NVK_TGD3D_NATIVE_VERSION ||
       query->api->size != sizeof(*query->api) ||
       query->api->macros != NVK_MME_COUNT ||
       query->api->scratches != NVK_MME_NUM_SCRATCH ||
       (info->chipset != 0x12b && info->chipset != 0x12e) ||
       info->cls_eng3d != MAXWELL_B || dev->interlock_memory)
      return;

   query->api->handles = nvk_root_descriptor_offset(dynamic_buffers);
   query->api->sample_locations =
      nvk_root_descriptor_offset(draw.sample_locations);
   query->api->zero_page = dev->zero_page->va->addr;
   query->api->first_address = dev->nvkmd->va_start;
   query->api->end_address = dev->nvkmd->va_end;
   query->api->get_shader = nvk_tgd3d_get_native_shader;
   query->api->get_target = nvk_tgd3d_get_native_target;
   query->api->get_image_target = nvk_tgd3d_get_image_target;
   query->api->get_vertex_format = nvk_tgd3d_get_native_vertex_format;
   query->api->get_level = nvk_tgd3d_get_native_level;
   query->api->get_memory = nvk_tgd3d_get_native_memory;
   query->api->place_image = nvk_tgd3d_place_image;
   query->api->place_buffer = nvk_tgd3d_place_buffer;
   query->api->take = nvk_tgd3d_take_graphics;
   query->api->reserve = nvk_tgd3d_reserve;
   query->api->append = nvk_tgd3d_append;
   query->api->get_queue = nvk_tgd3d_get_native_queue;
   query->api->prepare = nvk_tgd3d_prepare;
   query->api->owner = nvk_device_to_handle(dev);
}
