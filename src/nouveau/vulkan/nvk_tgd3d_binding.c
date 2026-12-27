/* SPDX-License-Identifier: MIT
 *
 * Resource bindings of the tgd3d frontend, see struct nvk_tgd3d_binding_api.
 */
#include "nvk_tgd3d_binding.h"

#include "nvk_buffer.h"
#include "nvk_buffer_view.h"
#include "nvk_cmd_buffer.h"
#include "nvk_descriptor_set.h"
#include "nvk_device.h"
#include "nvk_image_view.h"
#include "nvk_physical_device.h"
#include "nvk_sampler.h"

#include "nv_push_cl9097.h"

static_assert(NVK_TGD3D_MAX_CONSTANT_BUFFERS *
              sizeof(union nvk_buffer_descriptor) <=
              NVK_PUSH_DESCRIPTOR_SET_SIZE,
              "All constant buffers fit in a push descriptor set");
static_assert(NVK_TGD3D_MAX_HANDLES * sizeof(uint32_t) ==
              sizeof(((struct nvk_root_descriptor_table *)0)->dynamic_buffers),
              "Handles take the place of dynamic buffers");

static void VKAPI_CALL
nvk_tgd3d_set_constant_buffers(VkCommandBuffer command, uint32_t set,
                               uint32_t count,
                               const struct nvk_tgd3d_constant_buffer *buffers);

/* The first constant buffers of a command buffer, or after something else was
 * bound in their place.  More than the buffers in this call may change.
 */
static ATTRIBUTE_NOINLINE void
nvk_tgd3d_begin_constant_buffers(VkCommandBuffer command, uint32_t set,
                                 uint32_t count,
                                 const struct nvk_tgd3d_constant_buffer *buffers)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command);

   if (!nvk_cmd_begin_push_descriptors(cmd, &cmd->state.gfx.descriptors, set))
      return;

   nvk_cmd_dirty_cbufs_for_descriptors(cmd, VK_SHADER_STAGE_ALL_GRAPHICS,
                                       set, set + 1);
   nvk_tgd3d_set_constant_buffers(command, set, count, buffers);
}

static void VKAPI_CALL
nvk_tgd3d_set_constant_buffers(VkCommandBuffer command, uint32_t set,
                               uint32_t count,
                               const struct nvk_tgd3d_constant_buffer *buffers)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command);
   struct nvk_graphics_state *gfx = &cmd->state.gfx;
   struct nvk_descriptor_state *desc = &gfx->descriptors;
   const struct nvk_physical_device *pdev =
      nvk_device_physical(nvk_cmd_buffer_device(cmd));

   /* See nvk_shader::ubo_cbuf_slot */
   assert(set == 0);

   /* Nothing below calls another function, which keeps this one short. */
   if (unlikely(desc->sets[0].type != NVK_DESCRIPTOR_SET_TYPE_PUSH)) {
      nvk_tgd3d_begin_constant_buffers(command, set, count, buffers);
      return;
   }
   struct nvk_push_descriptor_set *push_set =
      nvk_cmd_push_descriptors(cmd, desc, 0);

   uint32_t end = 0, any_dirty = 0;
   for (uint32_t i = 0; i < count; i++) {
      const uint32_t slot = buffers[i].slot;
      assert(slot < NVK_TGD3D_MAX_CONSTANT_BUFFERS);
      push_set->buffers[slot] =
         nvk_ubo_descriptor(pdev, (VkDeviceAddressRangeKHR) {
            .address = buffers[i].address,
            .size = buffers[i].size,
         });
      end = MAX2(end, slot + 1);

      /* Other shaders may be bound already but not flushed yet.  They take
       * over the marks of slots which have the same buffer, and look at all
       * others anyway.
       */
      u_foreach_bit(g, gfx->cbuf_groups_used) {
         struct nvk_cbuf_group *group = &gfx->cbuf_groups[g];

         /* 0 stands for none.  The root table is there. */
         const uint32_t dirty =
            BITFIELD_BIT(group->shader->ubo_cbuf_slot[slot]) & ~1u;
         group->dirty |= dirty;
         any_dirty |= dirty;
      }
   }
   if (any_dirty)
      desc->flush |= NVK_DESCRIPTOR_FLUSH_CBUFS;

   /* This is all a shader can see if it has to read the descriptors from
    * memory because it uses more buffers than there are cbufs.
    */
   push_set->size_B = MAX2(push_set->size_B,
                           end * sizeof(push_set->buffers[0]));
}

static void VKAPI_CALL
nvk_tgd3d_set_handles(VkCommandBuffer command, uint32_t first, uint32_t count,
                      const uint32_t *handles)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command);
   assert(count > 0 && first + count <= NVK_TGD3D_MAX_HANDLES);

   /* Like all updates of the root table, this relies on it being selected
    * between draws.  The CPU copy is not involved: nothing else in a tgd3d
    * device uses dynamic buffers, so there is nothing to merge with.
    */
   struct nv_push push = nvk_cmd_buffer_push_begin(cmd, 2 + count);
   struct nv_push *p = &push;
   P_1INC(p, NV9097, LOAD_CONSTANT_BUFFER_OFFSET);
   P_NV9097_LOAD_CONSTANT_BUFFER_OFFSET(p,
      nvk_root_descriptor_offset(dynamic_buffers) + first * sizeof(uint32_t));
   P_INLINE_ARRAY(p, handles, count);
   nvk_cmd_buffer_push_commit(cmd, p);
}

static uint64_t VKAPI_CALL
nvk_tgd3d_get_buffer_address(VkBuffer handle)
{
   VK_FROM_HANDLE(nvk_buffer, buffer, handle);
   return vk_buffer_address(&buffer->vk, 0);
}

static uint32_t VKAPI_CALL
nvk_tgd3d_get_image_handle(VkImageView handle)
{
   VK_FROM_HANDLE(nvk_image_view, view, handle);
   assert(view->plane_count == 1 && view->planes[0].sampled_desc_index > 0);

   const union {
      struct nvk_sampled_image_descriptor desc;
      uint32_t dw;
   } u = { .desc = { .image_index = view->planes[0].sampled_desc_index } };
   return u.dw;
}

static uint32_t VKAPI_CALL
nvk_tgd3d_get_texel_buffer_handle(VkBufferView handle)
{
   VK_FROM_HANDLE(nvk_buffer_view, view, handle);

   const union {
      struct nvk_buffer_view_descriptor desc;
      uint32_t dw;
   } u = { .desc = view->desc };
   return u.dw;
}

static uint32_t VKAPI_CALL
nvk_tgd3d_get_sampler_handle(VkSampler handle)
{
   VK_FROM_HANDLE(nvk_sampler, sampler, handle);

   const union {
      struct nvk_sampled_image_descriptor desc;
      uint32_t dw;
   } u = { .desc = { .sampler_index = sampler->planes[0].desc_index } };
   return u.dw;
}

void
nvk_tgd3d_negotiate_binding(struct nvk_device *dev,
                            const struct nvk_tgd3d_binding_query *query)
{
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   if (!query || !query->api ||
       query->api->version != NVK_TGD3D_BINDING_VERSION ||
       query->api->size != sizeof(*query->api))
      return;

   /* See nvk_descriptor_set_layout_is_handles() */
   if (nvk_use_hw_root_table(&pdev->info, true) ||
       nvk_use_edb_buffer_views(pdev))
      return;

   query->api->set_constant_buffers = nvk_tgd3d_set_constant_buffers;
   query->api->set_handles = nvk_tgd3d_set_handles;
   query->api->get_buffer_address = nvk_tgd3d_get_buffer_address;
   query->api->get_image_handle = nvk_tgd3d_get_image_handle;
   query->api->get_texel_buffer_handle = nvk_tgd3d_get_texel_buffer_handle;
   query->api->get_sampler_handle = nvk_tgd3d_get_sampler_handle;
   query->api->owner = nvk_device_to_handle(dev);
}
