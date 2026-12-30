/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#include "nvk_descriptor_set.h"

#include "nvk_buffer.h"
#include "nvk_buffer_view.h"
#include "nvk_descriptor_set_layout.h"
#include "nvk_device.h"
#include "nvk_entrypoints.h"
#include "nvk_format.h"
#include "nvk_image_view.h"
#include "nvk_instance.h"
#include "nvk_physical_device.h"
#include "nvk_sampler.h"
#include "nvkmd/nvkmd.h"
#include "vk_common_entrypoints.h"
#include "vk_pipeline_layout.h"

#include "util/format/u_format.h"

#include "clb097.h"

static inline uint32_t
align_u32(uint32_t v, uint32_t a)
{
   assert(a != 0 && a == (a & -a));
   return (v + a - 1) & ~(a - 1);
}

struct nvk_descriptor_writer {
   const struct nvk_physical_device *pdev;
   struct nvk_descriptor_set_layout *layout;
   struct nvk_descriptor_set *set;
   void *set_map;
   uint32_t set_size_B;
   uint32_t dirty_start;
   uint32_t dirty_end;
};

static void
nvk_descriptor_writer_init(const struct nvk_physical_device *pdev,
                           struct nvk_descriptor_writer *w)
{
   *w = (struct nvk_descriptor_writer) {
      .pdev = pdev,
      .dirty_start = UINT32_MAX,
      .dirty_end = 0,
   };
}

static void
nvk_descriptor_writer_init_push(const struct nvk_physical_device *pdev,
                                struct nvk_descriptor_writer *w,
                                struct nvk_descriptor_set_layout *layout,
                                struct nvk_push_descriptor_set *push_set)
{
   nvk_descriptor_writer_init(pdev, w);
   w->layout = layout;
   w->set_map = push_set->data;
   w->set_size_B = sizeof(push_set->data);
   push_set->size_B = layout->non_variable_descriptor_buffer_size;
}

static void
nvk_descriptor_writer_init_set(const struct nvk_physical_device *pdev,
                               struct nvk_descriptor_writer *w,
                               struct nvk_descriptor_set *set)
{
   nvk_descriptor_writer_init(pdev, w);
   w->layout = set->layout;
   w->set = set;
   w->set_map = set->map;
   w->set_size_B = set->size_B;
}

/** Lets the GPU see what has been written to a part of a set's memory */
static inline void
nvk_descriptor_set_sync(const struct nvk_physical_device *pdev,
                        const struct nvk_descriptor_set *set,
                        uint32_t start, uint32_t end)
{
   if (!set->needs_sync || start >= end)
      return;

   /* Our flush needs to be aligned */
   const uint32_t align_B = pdev->info.nc_atom_size_B;
   start = ROUND_DOWN_TO(start, align_B);
   end = align(end, align_B);

   nvkmd_mem_sync_map_to_gpu(set->pool->mem, set->mem_offset_B + start,
                             end - start);
}

static void
nvk_descriptor_writer_finish(struct nvk_descriptor_writer *w)
{
   if (w->set != NULL)
      nvk_descriptor_set_sync(w->pdev, w->set, w->dirty_start, w->dirty_end);
}

static void
nvk_descriptor_writer_next_set(struct nvk_descriptor_writer *w,
                               struct nvk_descriptor_set *set)
{
   const struct nvk_physical_device *pdev = w->pdev;

   /* If we're writing to the same set, keep using the original writer as-is
    * so we don't do unnecessary extra flushing in the case where the client
    * has a lot of writes to the same set back-to-back.
    */
   if (w->set == set)
      return;

   if (w->set != NULL)
      nvk_descriptor_writer_finish(w);

   nvk_descriptor_writer_init_set(pdev, w, set);
}

static inline void *
desc_ubo_data(struct nvk_descriptor_writer *w, uint32_t binding,
              uint32_t elem, uint32_t elem_size_B)
{
   const struct nvk_descriptor_set_binding_layout *binding_layout =
      &w->layout->binding[binding];

   uint32_t offset = binding_layout->offset + elem * binding_layout->stride;
   assert(offset + elem_size_B <= w->set_size_B);

   w->dirty_start = MIN2(w->dirty_start, offset);
   w->dirty_end = MAX2(w->dirty_end, offset + elem_size_B);

   return (char *)w->set_map + offset;
}

static void
write_desc(struct nvk_descriptor_writer *w, uint32_t binding, uint32_t elem,
           const void *desc_data, size_t desc_size)
{
   void *dst = desc_ubo_data(w, binding, elem, desc_size);
   memcpy(dst, desc_data, desc_size);
}

static void
get_sampled_image_view_desc(VkDescriptorType descriptor_type,
                            const VkDescriptorImageInfo *const info,
                            struct nvk_sampled_image_descriptor *desc,
                            uint8_t *plane_count)
{
   STATIC_ASSERT(NVK_MAX_SAMPLER_PLANES <= NVK_MAX_IMAGE_PLANES);

   *plane_count = 1;

   if (descriptor_type != VK_DESCRIPTOR_TYPE_SAMPLER &&
       info && info->imageView != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(nvk_image_view, view, info->imageView);

      *plane_count = view->plane_count;
      for (uint8_t plane = 0; plane < *plane_count; plane++) {
         assert(view->planes[plane].sampled_desc_index > 0);
         assert(view->planes[plane].sampled_desc_index < (1 << 20));
         desc[plane].image_index = view->planes[plane].sampled_desc_index;
      }
   }

   if (descriptor_type == VK_DESCRIPTOR_TYPE_SAMPLER ||
       descriptor_type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
      VK_FROM_HANDLE(nvk_sampler, sampler, info->sampler);

      *plane_count = MAX2(*plane_count, sampler->plane_count);

      for (uint8_t plane = 0; plane < *plane_count; plane++) {
         /* We need to replicate the last sampler plane out to all image
          * planes due to sampler table entry limitations. See
          * nvk_CreateSampler in nvk_sampler.c for more details.
          */
         uint8_t sampler_plane = MIN2(plane, sampler->plane_count - 1);
         assert(sampler->planes[sampler_plane].desc_index < (1 << 12));
         desc[plane].sampler_index = sampler->planes[sampler_plane].desc_index;
      }
   }
}

/* An update may spill into consecutive bindings. Immutable sampler
 * arrays are per binding, even when the descriptor storage is contiguous.
 */
static inline const struct nvk_descriptor_set_binding_layout *
image_binding_at(const struct nvk_descriptor_set_layout *layout,
                 uint32_t *binding, uint32_t *elem)
{
   while (unlikely(*elem >= layout->binding[*binding].array_size)) {
      *elem -= layout->binding[*binding].array_size;
      (*binding)++;
      assert(*binding < layout->binding_count);
   }
   return &layout->binding[*binding];
}

static void
write_sampled_image_view_desc(struct nvk_descriptor_writer *w,
                              const VkDescriptorImageInfo *const _info,
                              uint32_t binding, uint32_t elem,
                              VkDescriptorType descriptor_type)
{
   const struct nvk_descriptor_set_binding_layout *binding_layout =
      &w->layout->binding[binding];
   VkDescriptorImageInfo info = { };

   if ((descriptor_type == VK_DESCRIPTOR_TYPE_SAMPLER ||
        descriptor_type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) &&
       binding_layout->immutable_samplers != NULL) {
      binding_layout = image_binding_at(w->layout, &binding, &elem);
      info.sampler = nvk_sampler_to_handle(
         binding_layout->immutable_samplers[elem]);

      /* There may be no info for a sampler which is pushed. */
      if (descriptor_type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
         info.imageView = _info->imageView;
   } else {
      info = *_info;
   }

   uint8_t plane_count;
   struct nvk_sampled_image_descriptor desc[NVK_MAX_IMAGE_PLANES] = { };
   get_sampled_image_view_desc(descriptor_type, &info, desc, &plane_count);
   write_desc(w, binding, elem, desc, plane_count * sizeof(desc[0]));
}

static struct nvk_storage_image_descriptor
get_storage_image_view_desc(const struct nvk_physical_device *pdev,
                            const VkDescriptorImageInfo *const info)
{
   struct nvk_storage_image_descriptor desc = { };
   assert(nvk_cls_eng3d(&pdev->info) >= MAXWELL_A);

   if (info && info->imageView != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(nvk_image_view, view, info->imageView);

      /* Storage images are always single plane */
      assert(view->plane_count == 1);
      uint8_t plane = 0;

      assert(view->planes[plane].storage_desc_index > 0);
      assert(view->planes[plane].storage_desc_index < (1 << 20));

      desc.image_index = view->planes[plane].storage_desc_index;
   }

   return desc;
}

static struct nvk_kepler_storage_image_descriptor
get_kepler_storage_image_view_desc(const struct nvk_physical_device *pdev,
                                   const VkDescriptorImageInfo *const info)
{
   struct nvk_kepler_storage_image_descriptor desc = { };
   assert(nvk_cls_eng3d(&pdev->info) <= MAXWELL_A);

   if (info && info->imageView != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(nvk_image_view, view, info->imageView);

      /* Storage images are always single plane */
      assert(view->plane_count == 1);

      desc.su_info = view->su_info;
   } else {
      desc.su_info = nil_fill_null_su_info(&pdev->info);
   }

   return desc;
}

static void
write_storage_image_view_desc(struct nvk_descriptor_writer *w,
                              const VkDescriptorImageInfo *const info,
                              uint32_t binding, uint32_t elem)
{
   if (nvk_cls_eng3d(&w->pdev->info) >= MAXWELL_A) {
      struct nvk_storage_image_descriptor desc =
         get_storage_image_view_desc(w->pdev, info);
      write_desc(w, binding, elem, &desc, sizeof(desc));
   } else {
      struct nvk_kepler_storage_image_descriptor desc =
         get_kepler_storage_image_view_desc(w->pdev, info);
      write_desc(w, binding, elem, &desc, sizeof(desc));
   }
}

/** Finds where a set remembers a uniform buffer descriptor, or NULL */
static inline union nvk_buffer_descriptor *
get_ubo_copy(struct nvk_descriptor_set *set, uint32_t binding, uint32_t elem)
{
   const struct nvk_descriptor_set_layout *layout = set->layout;
   const struct nvk_descriptor_set_binding_layout *binding_layout =
      &layout->binding[binding];

   /* Updates may run over into the bindings which follow */
   while (unlikely(elem >= binding_layout->array_size)) {
      elem -= binding_layout->array_size;
      binding_layout++;
      if (binding_layout >= &layout->binding[layout->binding_count])
         return NULL;
   }

   if (binding_layout->ubo_copy_index == 0)
      return NULL;

   const uint32_t index = binding_layout->ubo_copy_index - 1 + elem;
   assert(index < set->buffer_count);
   return &set->dynamic_buffers[index];
}

static void
write_ubo_desc(struct nvk_descriptor_writer *w,
               const VkDescriptorBufferInfo *const info,
               uint32_t binding, uint32_t elem)
{
   VK_FROM_HANDLE(vk_buffer, buffer, info->buffer);
   const VkDeviceAddressRangeKHR addr_range =
      vk_device_address_range(buffer, info->offset, info->range);

   const union nvk_buffer_descriptor desc =
      nvk_ubo_descriptor(w->pdev, addr_range);
   write_desc(w, binding, elem, &desc, sizeof(desc));

   if (w->layout->ubo_copy_count > 0) {
      union nvk_buffer_descriptor *copy = get_ubo_copy(w->set, binding, elem);
      if (copy != NULL)
         *copy = desc;
   }
}

static void
write_dynamic_ubo_desc(struct nvk_descriptor_writer *w,
                       const VkDescriptorBufferInfo *const info,
                       uint32_t binding, uint32_t elem)
{
   VK_FROM_HANDLE(vk_buffer, buffer, info->buffer);
   const VkDeviceAddressRangeKHR addr_range =
      vk_device_address_range(buffer, info->offset, info->range);

   const struct nvk_descriptor_set_binding_layout *binding_layout =
      &w->layout->binding[binding];
   w->set->dynamic_buffers[binding_layout->dynamic_buffer_index + elem] =
      nvk_ubo_descriptor(w->pdev, addr_range);
}

static union nvk_buffer_descriptor
ssbo_desc(const struct nvk_physical_device *pdev,
          VkDeviceAddressRangeKHR addr_range)
{
   assert(addr_range.size <= UINT32_MAX);

   return (union nvk_buffer_descriptor) { .addr = {
      .base_addr = addr_range.address,
      .size = addr_range.size,
   }};
}

static void
write_ssbo_desc(struct nvk_descriptor_writer *w,
                const VkDescriptorBufferInfo *const info,
                uint32_t binding, uint32_t elem)
{
   VK_FROM_HANDLE(vk_buffer, buffer, info->buffer);
   const VkDeviceAddressRangeKHR addr_range =
      vk_device_address_range(buffer, info->offset, info->range);

   const union nvk_buffer_descriptor desc = ssbo_desc(w->pdev, addr_range);
   write_desc(w, binding, elem, &desc, sizeof(desc));
}

static void
write_dynamic_ssbo_desc(struct nvk_descriptor_writer *w,
                        const VkDescriptorBufferInfo *const info,
                        uint32_t binding, uint32_t elem)
{
   VK_FROM_HANDLE(vk_buffer, buffer, info->buffer);
   const VkDeviceAddressRangeKHR addr_range =
      vk_device_address_range(buffer, info->offset, info->range);

   const struct nvk_descriptor_set_binding_layout *binding_layout =
      &w->layout->binding[binding];
   w->set->dynamic_buffers[binding_layout->dynamic_buffer_index + elem] =
      ssbo_desc(w->pdev, addr_range);
}

static struct nvk_edb_buffer_view_descriptor
get_edb_buffer_view_desc(struct nvk_device *dev,
                         const VkDescriptorAddressInfoEXT *info)
{
   struct nvk_edb_buffer_view_descriptor desc = { };
   if (info != NULL && info->address != 0) {
      enum pipe_format format = nvk_format_to_pipe_format(info->format);
      desc = nvk_edb_bview_cache_get_descriptor(dev, &dev->edb_bview_cache,
                                                info->address, info->range,
                                                format);
   }
   return desc;
}

static struct nvk_buffer_view_descriptor
get_buffer_view_desc(const VkBufferView bufferView)
{
   VK_FROM_HANDLE(nvk_buffer_view, view, bufferView);
   struct nvk_buffer_view_descriptor desc = { };
   if (view != NULL)
      desc = view->desc;
   return desc;
}

static void
write_buffer_view_desc(struct nvk_descriptor_writer *w,
                       const VkBufferView bufferView,
                       uint32_t binding, uint32_t elem,
                       VkDescriptorType descType)
{
   VK_FROM_HANDLE(nvk_buffer_view, view, bufferView);

   if (nvk_use_edb_buffer_views(w->pdev)) {
      struct nvk_edb_buffer_view_descriptor desc = { };
      if (view != NULL)
         desc = view->edb_desc;
      write_desc(w, binding, elem, &desc, sizeof(desc));
   } else if (nvk_cls_eng3d(&w->pdev->info) >= MAXWELL_A ||
              descType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) {
      struct nvk_buffer_view_descriptor desc =
         get_buffer_view_desc(bufferView);
      write_desc(w, binding, elem, &desc, sizeof(desc));
   } else {// Kepler
      struct nvk_kepler_storage_buffer_view_descriptor desc = { };
      assert(descType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER);

      if (view != NULL)
         desc.su_info = view->su_info;
      else
         desc.su_info = nil_fill_null_su_info(&w->pdev->info);

      write_desc(w, binding, elem, &desc, sizeof(desc));
   }
}

static void
write_inline_uniform_data(struct nvk_descriptor_writer *w,
                          const VkWriteDescriptorSetInlineUniformBlock *info,
                          uint32_t binding, uint32_t offset)
{
   assert(w->layout->binding[binding].stride == 1);
   write_desc(w, binding, offset, info->pData, info->dataSize);
}

/** Writes a descriptor of any type which has an API structure per element */
static void
write_any_desc(struct nvk_descriptor_writer *w, VkDescriptorType type,
               const void *info, uint32_t binding, uint32_t elem)
{
   switch (type) {
   case VK_DESCRIPTOR_TYPE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:
      write_sampled_image_view_desc(w, info, binding, elem, type);
      break;

   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
      write_storage_image_view_desc(w, info, binding, elem);
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      write_buffer_view_desc(w, *(const VkBufferView *)info,
                             binding, elem, type);
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
      write_ubo_desc(w, info, binding, elem);
      break;

   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
      write_ssbo_desc(w, info, binding, elem);
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
      write_dynamic_ubo_desc(w, info, binding, elem);
      break;

   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      write_dynamic_ssbo_desc(w, info, binding, elem);
      break;

   default:
      break;
   }
}

static void
write_any_api_descs(struct nvk_descriptor_writer *w,
                    const VkWriteDescriptorSet *write)
{
   const void *infos;
   size_t info_size;

   switch (write->descriptorType) {
   case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK: {
      const VkWriteDescriptorSetInlineUniformBlock *write_inline =
         vk_find_struct_const(write->pNext,
                              WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK);
      assert(write_inline->dataSize == write->descriptorCount);
      write_inline_uniform_data(w, write_inline, write->dstBinding,
                                write->dstArrayElement);
      return;
   }

   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      infos = write->pBufferInfo;
      info_size = sizeof(*write->pBufferInfo);
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      infos = write->pTexelBufferView;
      info_size = sizeof(*write->pTexelBufferView);
      break;

   default:
      /* pImageInfo is ignored for pushed immutable samplers.  Don't even
       * advance it when updating more than one element.
       */
      if (write->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER &&
          w->layout->binding[write->dstBinding].immutable_samplers) {
         for (uint32_t i = 0; i < write->descriptorCount; i++) {
            write_sampled_image_view_desc(w, NULL, write->dstBinding,
                                          write->dstArrayElement + i,
                                          write->descriptorType);
         }
         return;
      }
      infos = write->pImageInfo;
      info_size = sizeof(*write->pImageInfo);
      break;
   }

   for (uint32_t i = 0; i < write->descriptorCount; i++) {
      write_any_desc(w, write->descriptorType, infos + i * info_size,
                     write->dstBinding, write->dstArrayElement + i);
   }
}

/** Same as nvk_ubo_descriptor() if there are no bindless cbufs */
static ALWAYS_INLINE struct nvk_buffer_address
get_ubo_addr(const VkDescriptorBufferInfo *info)
{
   const uint32_t min_cbuf_alignment = 256;
   VK_FROM_HANDLE(vk_buffer, buffer, info->buffer);
   const VkDeviceAddressRangeKHR addr_range =
      vk_device_address_range(buffer, info->offset, info->range);

   assert(addr_range.address % min_cbuf_alignment == 0);
   assert(addr_range.size <= NVK_MAX_CBUF_SIZE);

   return (struct nvk_buffer_address) {
      .base_addr = ROUND_DOWN_TO(addr_range.address, min_cbuf_alignment),
      .size = align(addr_range.size, min_cbuf_alignment),
      .zero = 0,
   };
}

static ALWAYS_INLINE struct nvk_buffer_address
get_ssbo_addr(const VkDescriptorBufferInfo *info)
{
   VK_FROM_HANDLE(vk_buffer, buffer, info->buffer);
   const VkDeviceAddressRangeKHR addr_range =
      vk_device_address_range(buffer, info->offset, info->range);

   assert(addr_range.size <= UINT32_MAX);

   return (struct nvk_buffer_address) {
      .base_addr = addr_range.address,
      .size = addr_range.size,
      .zero = 0,
   };
}

/* Views and samplers with several planes only go together with immutable
 * samplers, so these descriptors are always one word.
 */
static ALWAYS_INLINE struct nvk_sampled_image_descriptor
get_texture_desc(const VkDescriptorImageInfo *info,
                 bool has_image, bool has_sampler)
{
   struct nvk_sampled_image_descriptor desc = { };

   if (has_image && info->imageView != VK_NULL_HANDLE) {
      VK_FROM_HANDLE(nvk_image_view, view, info->imageView);
      assert(view->plane_count == 1);
      assert(view->planes[0].sampled_desc_index > 0);
      assert(view->planes[0].sampled_desc_index < (1 << 20));
      desc.image_index = view->planes[0].sampled_desc_index;
   }

   if (has_sampler) {
      VK_FROM_HANDLE(nvk_sampler, sampler, info->sampler);
      assert(sampler->plane_count == 1);
      assert(sampler->planes[0].desc_index < (1 << 12));
      desc.sampler_index = sampler->planes[0].desc_index;
   }

   return desc;
}

/** Writes descriptors of any kind except NVK_DESCRIPTOR_KIND_OTHER
 *
 * The memory of sets may be write-combined.  So it gets one whole descriptor
 * after the other and is never read.
 */
static ALWAYS_INLINE void
write_descs(const struct nvk_physical_device *pdev,
            enum nvk_descriptor_kind kind, uint32_t count,
            void *dst, union nvk_buffer_descriptor *buffers,
            const void *infos, size_t info_stride)
{
#define WRITE_DESCS(type, desc)                                               \
   for (; count > 0; count--, infos += info_stride, dst += sizeof(type)) {    \
      const type d = desc;                                                    \
      memcpy(dst, &d, sizeof(d));                                             \
   }

#define WRITE_BUFFERS(desc)                                                   \
   for (; count > 0; count--, infos += info_stride)                           \
      (buffers++)->addr = desc;

   switch (kind) {
   case NVK_DESCRIPTOR_KIND_SSBO:
      WRITE_DESCS(struct nvk_buffer_address, get_ssbo_addr(infos))
      break;

   case NVK_DESCRIPTOR_KIND_UBO:
      WRITE_DESCS(struct nvk_buffer_address, get_ubo_addr(infos))
      break;

   case NVK_DESCRIPTOR_KIND_COPIED_UBO:
      for (; count > 0; count--, infos += info_stride) {
         const struct nvk_buffer_address addr = get_ubo_addr(infos);
         memcpy(dst, &addr, sizeof(addr));
         dst += sizeof(addr);
         (buffers++)->addr = addr;
      }
      break;

   case NVK_DESCRIPTOR_KIND_DYNAMIC_SSBO:
      WRITE_BUFFERS(get_ssbo_addr(infos))
      break;

   case NVK_DESCRIPTOR_KIND_DYNAMIC_UBO:
      WRITE_BUFFERS(get_ubo_addr(infos))
      break;

   case NVK_DESCRIPTOR_KIND_TEXTURE:
      WRITE_DESCS(struct nvk_sampled_image_descriptor,
                  get_texture_desc(infos, true, true))
      break;

   case NVK_DESCRIPTOR_KIND_IMAGE:
      WRITE_DESCS(struct nvk_sampled_image_descriptor,
                  get_texture_desc(infos, true, false))
      break;

   case NVK_DESCRIPTOR_KIND_SAMPLER:
      WRITE_DESCS(struct nvk_sampled_image_descriptor,
                  get_texture_desc(infos, false, true))
      break;

   case NVK_DESCRIPTOR_KIND_STORAGE_IMAGE:
      WRITE_DESCS(struct nvk_storage_image_descriptor,
                  get_storage_image_view_desc(pdev, infos))
      break;

   case NVK_DESCRIPTOR_KIND_BUFFER_VIEW:
      WRITE_DESCS(struct nvk_buffer_view_descriptor,
                  get_buffer_view_desc(*(const VkBufferView *)infos))
      break;

   default:
      UNREACHABLE("Takes write_any_desc()");
   }

#undef WRITE_DESCS
#undef WRITE_BUFFERS
}

/** Whether write_descs() can write these elements of a binding
 *
 * Updates may run over into the bindings which follow, and those of a mutable
 * type have a type of their own.
 */
static ALWAYS_INLINE bool
nvk_binding_has_descs(const struct nvk_descriptor_set_binding_layout *binding,
                      VkDescriptorType type, uint32_t elem, uint32_t count)
{
   return binding->type == type &&
          binding->kind != NVK_DESCRIPTOR_KIND_OTHER &&
          (uint64_t)elem + count <= binding->array_size;
}

/** Writes what vkUpdateDescriptorSets() or vkCmdPushDescriptorSet() gets
 *
 * Returns false if that takes write_any_api_descs().
 */
static ALWAYS_INLINE bool
write_api_descs(const struct nvk_physical_device *pdev,
                const struct nvk_descriptor_set_layout *layout,
                void *map, union nvk_buffer_descriptor *buffers,
                const VkWriteDescriptorSet *write)
{
   const struct nvk_descriptor_set_binding_layout *binding =
      &layout->binding[write->dstBinding];
   const uint32_t elem = write->dstArrayElement;
   const uint32_t count = write->descriptorCount;

   if (unlikely(!nvk_binding_has_descs(binding, write->descriptorType,
                                       elem, count)))
      return false;

   void *dst = map + binding->offset;

   switch (binding->kind) {
#define CASE(kind, desc_type, buffers, array)                                 \
   case NVK_DESCRIPTOR_KIND_##kind:                                           \
      write_descs(pdev, NVK_DESCRIPTOR_KIND_##kind, count,                    \
                  dst + elem * sizeof(desc_type), buffers,                    \
                  write->array, sizeof(*write->array));                       \
      return true;

   CASE(SSBO, struct nvk_buffer_address, NULL, pBufferInfo)
   CASE(UBO, struct nvk_buffer_address, NULL, pBufferInfo)
   CASE(COPIED_UBO, struct nvk_buffer_address,
        &buffers[binding->first_buffer + elem], pBufferInfo)
   CASE(DYNAMIC_SSBO, struct nvk_buffer_address,
        &buffers[binding->first_buffer + elem], pBufferInfo)
   CASE(DYNAMIC_UBO, struct nvk_buffer_address,
        &buffers[binding->first_buffer + elem], pBufferInfo)
   CASE(TEXTURE, struct nvk_sampled_image_descriptor, NULL, pImageInfo)
   CASE(IMAGE, struct nvk_sampled_image_descriptor, NULL, pImageInfo)
   CASE(SAMPLER, struct nvk_sampled_image_descriptor, NULL, pImageInfo)
   CASE(STORAGE_IMAGE, struct nvk_storage_image_descriptor, NULL, pImageInfo)
   CASE(BUFFER_VIEW, struct nvk_buffer_view_descriptor, NULL, pTexelBufferView)
#undef CASE

   default:
      UNREACHABLE("Takes write_any_api_descs()");
   }
}

/* The sampler is part of the destination layout. Copy only the image
 * indices and encode the sampler again, without reading the destination.
 */
static void
copy_immutable_images(struct nvk_descriptor_writer *w,
                      struct nvk_descriptor_writer *r,
                      const VkCopyDescriptorSet *copy)
{
   uint32_t sb = copy->srcBinding, se = copy->srcArrayElement;
   uint32_t db = copy->dstBinding, de = copy->dstArrayElement;
   for (uint32_t i = 0; i < copy->descriptorCount; i++, se++, de++) {
      const struct nvk_descriptor_set_binding_layout *src =
         image_binding_at(r->layout, &sb, &se);
      const struct nvk_descriptor_set_binding_layout *dst =
         image_binding_at(w->layout, &db, &de);
      const struct nvk_sampler *sampler = dst->immutable_samplers[de];
      struct nvk_sampled_image_descriptor desc[NVK_MAX_IMAGE_PLANES];
      const uint32_t size = MIN2(src->stride, dst->stride);
      assert(size <= sizeof(desc) && size % sizeof(desc[0]) == 0);
      memcpy(desc, desc_ubo_data(r, sb, se, size), size);
      for (unsigned p = 0; p < size / sizeof(desc[0]); p++) {
         const unsigned plane = MIN2(p, sampler->plane_count - 1);
         desc[p].sampler_index = sampler->planes[plane].desc_index;
      }
      write_desc(w, db, de, desc, size);
   }
}

static void
copy_descriptor_sets(const struct nvk_physical_device *pdev,
                     uint32_t copy_count, const VkCopyDescriptorSet *copies)
{
   struct nvk_descriptor_writer w;
   nvk_descriptor_writer_init(pdev, &w);

   for (uint32_t i = 0; i < copy_count; i++) {
      const VkCopyDescriptorSet *copy = &copies[i];
      VK_FROM_HANDLE(nvk_descriptor_set, src, copy->srcSet);
      VK_FROM_HANDLE(nvk_descriptor_set, dst, copy->dstSet);

      nvk_descriptor_writer_next_set(&w, dst);

      /* This one is actually a reader */
      struct nvk_descriptor_writer r;
      nvk_descriptor_writer_init_set(pdev, &r, src);

      const struct nvk_descriptor_set_binding_layout *src_binding_layout =
         &src->layout->binding[copy->srcBinding];
      const struct nvk_descriptor_set_binding_layout *dst_binding_layout =
         &dst->layout->binding[copy->dstBinding];

      if (dst_binding_layout->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER &&
          dst_binding_layout->immutable_samplers) {
         copy_immutable_images(&w, &r, copy);
         continue;
      }

      if (dst_binding_layout->stride > 0 && src_binding_layout->stride > 0) {
         for (uint32_t j = 0; j < copy->descriptorCount; j++) {
            const uint32_t copy_size = MIN2(dst_binding_layout->stride,
                                            src_binding_layout->stride);
            const void *src_map = desc_ubo_data(&r, copy->srcBinding,
                                                copy->srcArrayElement + j,
                                                copy_size);
            write_desc(&w, copy->dstBinding,
                       copy->dstArrayElement + j,
                       src_map, copy_size);

            if (dst->layout->ubo_copy_count > 0) {
               union nvk_buffer_descriptor *ubo =
                  get_ubo_copy(dst, copy->dstBinding, copy->dstArrayElement + j);
               if (ubo != NULL) {
                  assert(copy_size == sizeof(*ubo));
                  memcpy(ubo, src_map, sizeof(*ubo));
               }
            }
         }
      }

      if (vk_descriptor_type_is_dynamic(src_binding_layout->type)) {
         const uint32_t dst_dyn_start =
            dst_binding_layout->dynamic_buffer_index + copy->dstArrayElement;
         const uint32_t src_dyn_start =
            src_binding_layout->dynamic_buffer_index + copy->srcArrayElement;
         typed_memcpy(&dst->dynamic_buffers[dst_dyn_start],
                      &src->dynamic_buffers[src_dyn_start],
                      copy->descriptorCount);
      }
   }

   nvk_descriptor_writer_finish(&w);
}

/** Lets the GPU see what writes have changed in memory which isn't coherent */
static void
sync_descriptor_writes(const struct nvk_physical_device *pdev,
                       uint32_t write_count,
                       const VkWriteDescriptorSet *writes)
{
   struct nvk_descriptor_writer w;
   nvk_descriptor_writer_init(pdev, &w);

   for (uint32_t i = 0; i < write_count; i++) {
      const VkWriteDescriptorSet *write = &writes[i];
      VK_FROM_HANDLE(nvk_descriptor_set, set, write->dstSet);
      const struct nvk_descriptor_set_binding_layout *binding_layout =
         &set->layout->binding[write->dstBinding];

      nvk_descriptor_writer_next_set(&w, set);
      desc_ubo_data(&w, write->dstBinding, write->dstArrayElement,
                    write->descriptorCount * binding_layout->stride);
   }

   nvk_descriptor_writer_finish(&w);
}

static void
write_any_set_descs(const struct nvk_physical_device *pdev,
                    struct nvk_descriptor_set *set,
                    const VkWriteDescriptorSet *write)
{
   struct nvk_descriptor_writer w;
   nvk_descriptor_writer_init_set(pdev, &w, set);
   write_any_api_descs(&w, write);
   nvk_descriptor_writer_finish(&w);
}

VKAPI_ATTR void VKAPI_CALL
nvk_UpdateDescriptorSets(VkDevice device,
                         uint32_t descriptorWriteCount,
                         const VkWriteDescriptorSet *pDescriptorWrites,
                         uint32_t descriptorCopyCount,
                         const VkCopyDescriptorSet *pDescriptorCopies)
{
   VK_FROM_HANDLE(nvk_device, dev, device);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   bool needs_sync = false;
   for (uint32_t i = 0; i < descriptorWriteCount; i++) {
      const VkWriteDescriptorSet *write = &pDescriptorWrites[i];
      VK_FROM_HANDLE(nvk_descriptor_set, set, write->dstSet);

      if (likely(write_api_descs(pdev, set->layout, set->map,
                                 set->dynamic_buffers, write)))
         needs_sync |= set->needs_sync;
      else
         write_any_set_descs(pdev, set, write);
   }

   if (unlikely(needs_sync))
      sync_descriptor_writes(pdev, descriptorWriteCount, pDescriptorWrites);

   if (unlikely(descriptorCopyCount > 0))
      copy_descriptor_sets(pdev, descriptorCopyCount, pDescriptorCopies);
}

void
nvk_push_descriptor_set_update(struct nvk_device *dev,
                               struct nvk_push_descriptor_set *push_set,
                               struct nvk_descriptor_set_layout *layout,
                               uint32_t write_count,
                               const VkWriteDescriptorSet *writes)
{
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   assert(layout->non_variable_descriptor_buffer_size < sizeof(push_set->data));
   push_set->size_B = layout->non_variable_descriptor_buffer_size;

   for (uint32_t i = 0; i < write_count; i++) {
      const VkWriteDescriptorSet *write = &writes[i];
      assert(write->dstSet == VK_NULL_HANDLE);

      if (unlikely(!write_api_descs(pdev, layout, push_set->data, NULL,
                                    write))) {
         struct nvk_descriptor_writer w;
         nvk_descriptor_writer_init_push(pdev, &w, layout, push_set);
         write_any_api_descs(&w, write);
      }
   }
}

static void
nvk_descriptor_pool_free(struct nvk_descriptor_pool *pool,
                         uint64_t offset_B, uint64_t size_B);

static void
nvk_descriptor_set_destroy(struct nvk_device *dev,
                           struct nvk_descriptor_pool *pool,
                           struct nvk_descriptor_set *set)
{
   assert(!pool->linear);
   list_del(&set->link);
   if (set->size_B > 0)
      nvk_descriptor_pool_free(pool, set->mem_offset_B, set->size_B);
   vk_descriptor_set_layout_unref(&dev->vk, &set->layout->vk);

   vk_object_free(&dev->vk, NULL, set);
}

static uint32_t
nvk_descriptor_set_host_size_B(uint32_t buffer_count)
{
   const uint32_t size_B = sizeof(struct nvk_descriptor_set) +
                           buffer_count * sizeof(union nvk_buffer_descriptor);
   return align(size_B, alignof(struct nvk_descriptor_pool_block));
}

/** Drops all sets from the given position on */
static void
nvk_descriptor_pool_rewind(struct nvk_device *dev,
                           struct nvk_descriptor_pool *pool,
                           struct nvk_descriptor_pool_block *block,
                           uint32_t block_used_B, uint64_t linear_used_B)
{
   assert(pool->linear);

   /* There can be thousands of sets, so only look at them if they may own
    * something.
    */
   const bool has_extras = vk_device_objects_have_extras(&dev->vk);

   struct nvk_descriptor_pool_block *iter =
      block != NULL ? block : pool->first_block;
   uint32_t offset_B = block != NULL ? block_used_B : 0;
   for (; iter != NULL; iter = iter->next, offset_B = 0) {
      const uint32_t end_B = has_extras ? iter->used_B : offset_B;
      iter->used_B = offset_B;
      while (offset_B < end_B) {
         struct nvk_descriptor_set *set = (void *)&iter->data[offset_B];
         offset_B += nvk_descriptor_set_host_size_B(set->buffer_count);
         vk_object_base_finish(&set->base);
      }

      /* Blocks which come after the current one are empty */
      if (iter == pool->block)
         break;
   }

   pool->block = block != NULL ? block : pool->first_block;
   pool->linear_used_B = linear_used_B;
}

static void
nvk_descriptor_pool_unref_layouts(struct nvk_device *dev,
                                  struct nvk_descriptor_pool *pool)
{
   util_dynarray_foreach(&pool->layouts, struct nvk_descriptor_set_layout *,
                         layout)
      vk_descriptor_set_layout_unref(&dev->vk, &(*layout)->vk);
   util_dynarray_clear(&pool->layouts);
}

static void
nvk_descriptor_pool_reset(struct nvk_device *dev,
                          struct nvk_descriptor_pool *pool)
{
   if (pool->linear) {
      nvk_descriptor_pool_rewind(dev, pool, NULL, 0, 0);
      nvk_descriptor_pool_unref_layouts(dev, pool);
   } else {
      list_for_each_entry_safe(struct nvk_descriptor_set, set,
                               &pool->sets, link)
         nvk_descriptor_set_destroy(dev, pool, set);
   }
}

static void
nvk_destroy_descriptor_pool(struct nvk_device *dev,
                            const VkAllocationCallbacks *pAllocator,
                            struct nvk_descriptor_pool *pool)
{
   nvk_descriptor_pool_reset(dev, pool);

   if (pool->linear) {
      struct nvk_descriptor_pool_block *block = pool->first_block;
      while (block != NULL) {
         struct nvk_descriptor_pool_block *next = block->next;
         vk_free(&dev->vk.alloc, block);
         block = next;
      }
      util_dynarray_fini(&pool->layouts);
   } else {
      util_vma_heap_finish(&pool->heap);
   }

   if (pool->mem != NULL)
      nvkmd_mem_unref(pool->mem);

   if (pool->host_mem != NULL)
      vk_free2(&dev->vk.alloc, pAllocator, pool->host_mem);

   vk_object_free(&dev->vk, pAllocator, pool);
}

#define HEAP_START 0xc0ffee0000000000ull

VKAPI_ATTR VkResult VKAPI_CALL
nvk_CreateDescriptorPool(VkDevice _device,
                         const VkDescriptorPoolCreateInfo *pCreateInfo,
                         const VkAllocationCallbacks *pAllocator,
                         VkDescriptorPool *pDescriptorPool)
{
   VK_FROM_HANDLE(nvk_device, dev, _device);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   struct nvk_descriptor_pool *pool;
   VkResult result;

   pool = vk_object_zalloc(&dev->vk, pAllocator, sizeof(*pool),
                           VK_OBJECT_TYPE_DESCRIPTOR_POOL);
   if (!pool)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   /* This also makes the pool valid for the error paths below */
   pool->linear = !(pCreateInfo->flags &
                    VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT);
   if (pool->linear) {
      util_dynarray_init(&pool->layouts, NULL);
      vk_object_base_init(&dev->vk, &pool->set_base,
                          VK_OBJECT_TYPE_DESCRIPTOR_SET);
   } else {
      list_inithead(&pool->sets);
      util_vma_heap_init(&pool->heap, 0, 0);
   }

   const VkMutableDescriptorTypeCreateInfoEXT *mutable_info =
      vk_find_struct_const(pCreateInfo->pNext,
                           MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT);

   uint32_t max_align = 0;
   for (unsigned i = 0; i < pCreateInfo->poolSizeCount; ++i) {
      const VkMutableDescriptorTypeListEXT *type_list = NULL;
      if (pCreateInfo->pPoolSizes[i].type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT &&
          mutable_info && i < mutable_info->mutableDescriptorTypeListCount)
            type_list = &mutable_info->pMutableDescriptorTypeLists[i];

      uint32_t stride, alignment;
      nvk_descriptor_stride_align_for_type(pdev, 0 /* not DESCRIPTOR_BUFFER */,
                                           pCreateInfo->pPoolSizes[i].type,
                                           type_list, &stride, &alignment);
      max_align = MAX2(max_align, alignment);
   }

   uint64_t mem_size = 0;
   for (unsigned i = 0; i < pCreateInfo->poolSizeCount; ++i) {
      const VkMutableDescriptorTypeListEXT *type_list = NULL;
      if (pCreateInfo->pPoolSizes[i].type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT &&
          mutable_info && i < mutable_info->mutableDescriptorTypeListCount)
            type_list = &mutable_info->pMutableDescriptorTypeLists[i];

      uint32_t stride, alignment;
      nvk_descriptor_stride_align_for_type(pdev, 0 /* not DESCRIPTOR_BUFFER */,
                                           pCreateInfo->pPoolSizes[i].type,
                                           type_list, &stride, &alignment);
      mem_size += MAX2(stride, max_align) *
                 pCreateInfo->pPoolSizes[i].descriptorCount;
   }

   /* Individual descriptor sets are aligned to the min UBO alignment to
    * ensure that we don't end up with unaligned data access in any shaders.
    * This means that each descriptor buffer allocated may burn up to 16B of
    * extra space to get the right alignment.  (Technically, it's at most 28B
    * because we're always going to start at least 4B aligned but we're being
    * conservative here.)  Allocate enough extra space that we can chop it
    * into maxSets pieces and align each one of them to 32B.
    */
   mem_size += nvk_descriptor_set_align_B(pdev) * pCreateInfo->maxSets;

   if (mem_size > 0) {
      if (pCreateInfo->flags & VK_DESCRIPTOR_POOL_CREATE_HOST_ONLY_BIT_EXT) {
         pool->host_mem = vk_zalloc2(&dev->vk.alloc, pAllocator, mem_size,
                                     16, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
         if (pool->host_mem == NULL) {
            nvk_destroy_descriptor_pool(dev, pAllocator, pool);
            return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
         }
         pool->map = pool->host_mem;
      } else {
         enum nvkmd_mem_flags mem_flags = NVKMD_MEM_LOCAL;
         if (dev->cpu_write_mem_uncached)
            mem_flags |= NVKMD_MEM_COHERENT;

         result = nvkmd_dev_alloc_mapped_mem(dev->nvkmd, &dev->vk.base,
                                             mem_size, 0, mem_flags,
                                             NVKMD_MEM_MAP_WR, &pool->mem);
         if (result != VK_SUCCESS) {
            nvk_destroy_descriptor_pool(dev, pAllocator, pool);
            return result;
         }

         /* The BO may be larger thanks to GPU page alignment.  We may as well
          * make that extra space available to the client.
          */
         assert(pool->mem->size_B >= mem_size);
         mem_size = pool->mem->size_B;

         pool->map = pool->mem->map;
         pool->addr = pool->mem->va->addr;
         pool->needs_sync = !(pool->mem->flags & NVKMD_MEM_COHERENT);
      }

      if (!pool->linear) {
         util_vma_heap_finish(&pool->heap);
         util_vma_heap_init(&pool->heap, HEAP_START, mem_size);
      }
   }

   pool->mem_size_B = mem_size;

   *pDescriptorPool = nvk_descriptor_pool_to_handle(pool);
   return VK_SUCCESS;
}

static VkResult
nvk_descriptor_pool_alloc(struct nvk_descriptor_pool *pool,
                          uint64_t size_B, uint64_t align_B,
                          uint64_t *offset_B_out)
{
   assert(!pool->linear);
   assert(size_B > 0);
   assert(size_B % align_B == 0);

   if (size_B > pool->heap.free_size)
      return VK_ERROR_OUT_OF_POOL_MEMORY;

   uint64_t addr = util_vma_heap_alloc(&pool->heap, size_B, align_B);
   if (addr == 0)
      return VK_ERROR_FRAGMENTED_POOL;

   assert(addr >= HEAP_START);
   assert(addr + size_B <= HEAP_START + pool->mem_size_B);
   *offset_B_out = addr - HEAP_START;

   return VK_SUCCESS;
}

static void
nvk_descriptor_pool_free(struct nvk_descriptor_pool *pool,
                         uint64_t offset_B, uint64_t size_B)
{
   assert(!pool->linear);
   assert(size_B > 0);
   assert(offset_B + size_B <= pool->mem_size_B);
   util_vma_heap_free(&pool->heap, HEAP_START + offset_B, size_B);
}

/** Makes a block with room for another set the current one of a linear pool */
static struct nvk_descriptor_pool_block *
nvk_descriptor_pool_next_block(struct nvk_device *dev,
                               struct nvk_descriptor_pool *pool,
                               uint32_t size_B)
{
   struct nvk_descriptor_pool_block *block = pool->block;
   while (block == NULL || size_B > block->size_B - block->used_B) {
      struct nvk_descriptor_pool_block *next =
         block != NULL ? block->next : pool->first_block;
      if (next == NULL) {
         const uint32_t block_size_B =
            MAX2(size_B, 64 * 1024 - sizeof(struct nvk_descriptor_pool_block));
         next = vk_alloc(&dev->vk.alloc, sizeof(*next) + block_size_B,
                         alignof(struct nvk_descriptor_pool_block),
                         VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
         if (next == NULL)
            return NULL;

         next->next = NULL;
         next->size_B = block_size_B;
         next->used_B = 0;
         if (block != NULL)
            block->next = next;
         else
            pool->first_block = next;
      }
      assert(next->used_B == 0);
      pool->block = block = next;
   }

   return block;
}

/** Keeps a layout alive as long as the sets of a linear pool */
static inline bool
nvk_descriptor_pool_ref_layout(struct nvk_descriptor_pool *pool,
                               struct nvk_descriptor_set_layout *layout)
{
   /* Clients rarely use more than a few at a time.  If we miss one, it just
    * gets referenced again.
    */
   struct nvk_descriptor_set_layout **layouts = pool->layouts.data;
   const uint32_t count =
      util_dynarray_num_elements(&pool->layouts,
                                 struct nvk_descriptor_set_layout *);
   for (uint32_t i = 0; i < MIN2(count, 8); i++) {
      if (layouts[count - 1 - i] == layout)
         return true;
   }

   struct nvk_descriptor_set_layout **ref =
      util_dynarray_grow(&pool->layouts, struct nvk_descriptor_set_layout *, 1);
   if (ref == NULL)
      return false;

   vk_descriptor_set_layout_ref(&layout->vk);
   *ref = layout;
   return true;
}

static uint32_t
nvk_descriptor_set_variable_size_B(const struct nvk_physical_device *pdev,
                                   const struct nvk_descriptor_set_layout *layout,
                                   uint32_t variable_count)
{
   return align(layout->non_variable_descriptor_buffer_size +
                layout->variable_stride * variable_count,
                nvk_descriptor_set_align_B(pdev));
}

/** Fills in a set except for its base and dynamic_buffers */
static ALWAYS_INLINE void
nvk_descriptor_set_init(struct nvk_descriptor_set *set,
                        struct nvk_descriptor_pool *pool,
                        struct nvk_descriptor_set_layout *layout,
                        uint64_t mem_offset_B, uint32_t size_B)
{
   set->pool = pool;
   set->layout = layout;
   set->map = pool->map + mem_offset_B;
   set->addr = pool->addr + mem_offset_B;
   set->mem_offset_B = mem_offset_B;
   set->size_B = size_B;
   set->buffer_count = layout->buffer_count;
   set->needs_sync = pool->needs_sync;
}

static void
nvk_descriptor_set_write_immutable_samplers(const struct nvk_physical_device *pdev,
                                            struct nvk_descriptor_set *set,
                                            uint32_t variable_count)
{
   const struct nvk_descriptor_set_layout *layout = set->layout;

   struct nvk_descriptor_writer w;
   nvk_descriptor_writer_init_set(pdev, &w, set);
   for (uint32_t b = 0; b < layout->immutable_sampler_binding_end; b++) {
      if (layout->binding[b].type != VK_DESCRIPTOR_TYPE_SAMPLER &&
          layout->binding[b].type != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
         continue;

      if (layout->binding[b].immutable_samplers == NULL)
         continue;

      uint32_t array_size = layout->binding[b].array_size;
      if (layout->binding[b].flags &
          VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT)
         array_size = variable_count;

      const VkDescriptorImageInfo empty = {};
      for (uint32_t j = 0; j < array_size; j++) {
         write_sampled_image_view_desc(&w, &empty, b, j,
                                       layout->binding[b].type);
      }
   }
   nvk_descriptor_writer_finish(&w);
}

/** Allocates sets from a linear pool
 *
 * Some clients do this for every draw.
 */
static VkResult
nvk_descriptor_pool_alloc_sets(struct nvk_device *dev,
                               struct nvk_descriptor_pool *pool,
                               uint32_t set_count,
                               const VkDescriptorSetLayout *layouts,
                               const uint32_t *variable_counts,
                               VkDescriptorSet *sets)
{
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   VkResult result;

   assert(pool->linear);

   /* Where to go back to if we fail half way through */
   struct nvk_descriptor_pool_block *const old_block = pool->block;
   const uint32_t old_block_used_B =
      old_block != NULL ? old_block->used_B : 0;
   const uint64_t old_used_B = pool->linear_used_B;
   const unsigned old_layouts_size = pool->layouts.size;

   const union nvk_buffer_descriptor null_buffer = pool->null_buffer;

   for (uint32_t i = 0; i < set_count; i++) {
      VK_FROM_HANDLE(nvk_descriptor_set_layout, layout, layouts[i]);
      const uint32_t variable_count =
         variable_counts != NULL ? variable_counts[i] : 0;

      uint32_t size_B = layout->set_size_B;
      if (unlikely(layout->variable_stride > 0)) {
         size_B = nvk_descriptor_set_variable_size_B(pdev, layout,
                                                     variable_count);
      }

      const uint32_t buffer_count = layout->buffer_count;
      const uint32_t host_size_B = nvk_descriptor_set_host_size_B(buffer_count);
      struct nvk_descriptor_pool_block *block = pool->block;
      if (unlikely(block == NULL ||
                   host_size_B > block->size_B - block->used_B)) {
         block = nvk_descriptor_pool_next_block(dev, pool, host_size_B);
         if (block == NULL) {
            result = vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
            goto fail;
         }
      }

      if (unlikely(!nvk_descriptor_pool_ref_layout(pool, layout))) {
         result = vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
         goto fail;
      }

      uint64_t mem_offset_B = 0;
      if (likely(size_B > 0)) {
         mem_offset_B = pool->linear_used_B;
         if (unlikely(size_B > pool->mem_size_B - mem_offset_B)) {
            result = VK_ERROR_OUT_OF_POOL_MEMORY;
            goto fail;
         }
         pool->linear_used_B = mem_offset_B + size_B;
      }

      struct nvk_descriptor_set *set = (void *)&block->data[block->used_B];
      block->used_B += host_size_B;

      set->base = pool->set_base;
      nvk_descriptor_set_init(set, pool, layout, mem_offset_B, size_B);
      for (uint32_t b = 0; b < buffer_count; b++)
         set->dynamic_buffers[b] = null_buffer;

      if (unlikely(layout->immutable_sampler_binding_end > 0)) {
         nvk_descriptor_set_write_immutable_samplers(pdev, set,
                                                     variable_count);
      }

      sets[i] = nvk_descriptor_set_to_handle(set);
   }

   return VK_SUCCESS;

fail:
   nvk_descriptor_pool_rewind(dev, pool, old_block, old_block_used_B,
                              old_used_B);
   /* Only drop references appended by this batch.  Earlier sets may still
    * use the same layouts.
    */
   while (pool->layouts.size > old_layouts_size) {
      struct nvk_descriptor_set_layout *layout =
         util_dynarray_pop(&pool->layouts, struct nvk_descriptor_set_layout *);
      vk_descriptor_set_layout_unref(&dev->vk, &layout->vk);
   }
   return result;
}

/** Allocates a set which can be freed on its own */
static VkResult
nvk_descriptor_set_create(struct nvk_device *dev,
                          struct nvk_descriptor_pool *pool,
                          struct nvk_descriptor_set_layout *layout,
                          uint32_t variable_count,
                          struct nvk_descriptor_set **out_set)
{
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   struct nvk_descriptor_set *set;

   assert(!pool->linear);

   set = vk_object_zalloc(&dev->vk, NULL,
                          nvk_descriptor_set_host_size_B(layout->buffer_count),
                          VK_OBJECT_TYPE_DESCRIPTOR_SET);
   if (!set)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   const uint32_t size_B =
      nvk_descriptor_set_variable_size_B(pdev, layout, variable_count);

   uint64_t mem_offset_B = 0;
   if (size_B > 0) {
      VkResult result = nvk_descriptor_pool_alloc(pool, size_B,
                                                  nvk_descriptor_set_align_B(pdev),
                                                  &mem_offset_B);
      if (result != VK_SUCCESS) {
         vk_object_free(&dev->vk, NULL, set);
         return result;
      }
   }

   nvk_descriptor_set_init(set, pool, layout, mem_offset_B, size_B);
   vk_descriptor_set_layout_ref(&layout->vk);
   if (layout->immutable_sampler_binding_end > 0)
      nvk_descriptor_set_write_immutable_samplers(pdev, set, variable_count);

   list_addtail(&set->link, &pool->sets);
   *out_set = set;

   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
nvk_AllocateDescriptorSets(VkDevice device,
                           const VkDescriptorSetAllocateInfo *pAllocateInfo,
                           VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(nvk_device, dev, device);
   VK_FROM_HANDLE(nvk_descriptor_pool, pool, pAllocateInfo->descriptorPool);
   const uint32_t set_count = pAllocateInfo->descriptorSetCount;
   VkResult result = VK_SUCCESS;

   const VkDescriptorSetVariableDescriptorCountAllocateInfo *var_desc_count =
      vk_find_struct_const(pAllocateInfo->pNext,
                           DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO);

   /* If descriptorSetCount is zero or this structure is not included in
    * the pNext chain, then the variable lengths are considered to be zero.
    */
   const uint32_t *variable_counts =
      var_desc_count != NULL && var_desc_count->descriptorSetCount > 0 ?
      var_desc_count->pDescriptorCounts : NULL;

   if (pool->linear) {
      result = nvk_descriptor_pool_alloc_sets(dev, pool, set_count,
                                              pAllocateInfo->pSetLayouts,
                                              variable_counts,
                                              pDescriptorSets);
   } else {
      for (uint32_t i = 0; i < set_count; i++) {
         VK_FROM_HANDLE(nvk_descriptor_set_layout, layout,
                        pAllocateInfo->pSetLayouts[i]);
         struct nvk_descriptor_set *set = NULL;

         result = nvk_descriptor_set_create(dev, pool, layout,
                                            variable_counts != NULL ?
                                            variable_counts[i] : 0, &set);
         if (result != VK_SUCCESS) {
            nvk_FreeDescriptorSets(device, pAllocateInfo->descriptorPool, i,
                                   pDescriptorSets);
            break;
         }

         pDescriptorSets[i] = nvk_descriptor_set_to_handle(set);
      }
   }

   if (unlikely(result != VK_SUCCESS)) {
      for (uint32_t i = 0; i < set_count; i++)
         pDescriptorSets[i] = VK_NULL_HANDLE;
   }
   return result;
}

VKAPI_ATTR VkResult VKAPI_CALL
nvk_FreeDescriptorSets(VkDevice device,
                       VkDescriptorPool descriptorPool,
                       uint32_t descriptorSetCount,
                       const VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(nvk_device, dev, device);
   VK_FROM_HANDLE(nvk_descriptor_pool, pool, descriptorPool);

   /* Not allowed, but harmless: they go away with the next reset. */
   if (pool->linear)
      return VK_SUCCESS;

   for (uint32_t i = 0; i < descriptorSetCount; i++) {
      VK_FROM_HANDLE(nvk_descriptor_set, set, pDescriptorSets[i]);

      if (set)
         nvk_descriptor_set_destroy(dev, pool, set);
   }
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
nvk_DestroyDescriptorPool(VkDevice device,
                          VkDescriptorPool _pool,
                          const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(nvk_device, dev, device);
   VK_FROM_HANDLE(nvk_descriptor_pool, pool, _pool);

   if (!_pool)
      return;

   nvk_destroy_descriptor_pool(dev, pAllocator, pool);
}

VKAPI_ATTR VkResult VKAPI_CALL
nvk_ResetDescriptorPool(VkDevice device,
                        VkDescriptorPool descriptorPool,
                        VkDescriptorPoolResetFlags flags)
{
   VK_FROM_HANDLE(nvk_device, dev, device);
   VK_FROM_HANDLE(nvk_descriptor_pool, pool, descriptorPool);

   nvk_descriptor_pool_reset(dev, pool);

   return VK_SUCCESS;
}

static void
write_any_template_descs(struct nvk_descriptor_writer *w,
                         const struct vk_descriptor_update_template *template,
                         const void *data)
{
   for (uint32_t i = 0; i < template->entry_count; i++) {
      const struct vk_descriptor_template_entry *entry =
         &template->entries[i];

      if (entry->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
         write_desc(w, entry->binding, entry->array_element,
                    data + entry->offset, entry->array_count);
         continue;
      }

      for (uint32_t j = 0; j < entry->array_count; j++) {
         write_any_desc(w, entry->type,
                        data + entry->offset + j * entry->stride,
                        entry->binding, entry->array_element + j);
      }
   }
}

/** Elements of an update template which write_descs() can write in one go */
struct nvk_descriptor_run {
   size_t info_offset;
   size_t info_stride;
   uint32_t count;
   uint32_t offset;
   enum nvk_descriptor_kind kind;
   /* In nvk_descriptor_set::dynamic_buffers */
   uint8_t buffer;
};

/** What an update template does to sets of the layout it was created for */
struct nvk_descriptor_template {
   /* nvk_descriptor_set_layout::update_id or 0 if the template takes
    * write_any_template_descs()
    */
   uint64_t layout_id;

   /* Which part of a set's memory changes */
   uint32_t dirty_start;
   uint32_t dirty_end;

   uint32_t run_count;
   struct nvk_descriptor_run runs[];
};

static uint32_t
nvk_descriptor_kind_size_B(enum nvk_descriptor_kind kind)
{
   switch (kind) {
   case NVK_DESCRIPTOR_KIND_SSBO:
   case NVK_DESCRIPTOR_KIND_UBO:
   case NVK_DESCRIPTOR_KIND_COPIED_UBO:
      return sizeof(struct nvk_buffer_address);

   case NVK_DESCRIPTOR_KIND_DYNAMIC_SSBO:
   case NVK_DESCRIPTOR_KIND_DYNAMIC_UBO:
      return 0;

   case NVK_DESCRIPTOR_KIND_TEXTURE:
   case NVK_DESCRIPTOR_KIND_IMAGE:
   case NVK_DESCRIPTOR_KIND_SAMPLER:
      return sizeof(struct nvk_sampled_image_descriptor);

   case NVK_DESCRIPTOR_KIND_STORAGE_IMAGE:
      return sizeof(struct nvk_storage_image_descriptor);

   case NVK_DESCRIPTOR_KIND_BUFFER_VIEW:
      return sizeof(struct nvk_buffer_view_descriptor);

   default:
      UNREACHABLE("Has no fixed size");
   }
}

static bool
nvk_descriptor_kind_has_buffers(enum nvk_descriptor_kind kind)
{
   return kind == NVK_DESCRIPTOR_KIND_COPIED_UBO ||
          kind == NVK_DESCRIPTOR_KIND_DYNAMIC_SSBO ||
          kind == NVK_DESCRIPTOR_KIND_DYNAMIC_UBO;
}

/** Adds the next entry of a template to a run if it continues there
 *
 * Templates usually have an entry for each binding, and neighbouring bindings
 * are often of the same type.
 */
static bool
nvk_descriptor_run_add(struct nvk_descriptor_run *run,
                       const struct nvk_descriptor_run *next)
{
   if (next->kind != run->kind || next->count != 1)
      return false;

   if (next->offset != run->offset +
                       run->count * nvk_descriptor_kind_size_B(run->kind))
      return false;

   if (nvk_descriptor_kind_has_buffers(run->kind) &&
       next->buffer != run->buffer + run->count)
      return false;

   if (next->info_offset < run->info_offset)
      return false;

   /* The distance of a single one doesn't matter. */
   const size_t info_stride =
      run->count > 1 ? run->info_stride : next->info_offset - run->info_offset;
   if (next->info_offset != run->info_offset + run->count * info_stride)
      return false;

   run->info_stride = info_stride;
   run->count++;
   return true;
}

static void
nvk_descriptor_template_init(struct nvk_descriptor_template *prepared,
                             const struct nvk_descriptor_set_layout *layout,
                             const struct vk_descriptor_update_template *template)
{
   uint32_t dirty_start = UINT32_MAX, dirty_end = 0;
   uint32_t run_count = 0;

   for (uint32_t i = 0; i < template->entry_count; i++) {
      const struct vk_descriptor_template_entry *entry =
         &template->entries[i];
      const struct nvk_descriptor_set_binding_layout *binding =
         &layout->binding[entry->binding];

      if (!nvk_binding_has_descs(binding, entry->type, entry->array_element,
                                 entry->array_count))
         return;

      const uint32_t size_B = nvk_descriptor_kind_size_B(binding->kind);
      const struct nvk_descriptor_run run = {
         .info_offset = entry->offset,
         .info_stride = entry->stride,
         .count = entry->array_count,
         .offset = binding->offset + entry->array_element * size_B,
         .kind = binding->kind,
         .buffer = nvk_descriptor_kind_has_buffers(binding->kind) ?
                   binding->first_buffer + entry->array_element : 0,
      };

      if (size_B > 0) {
         dirty_start = MIN2(dirty_start, run.offset);
         dirty_end = MAX2(dirty_end, run.offset + run.count * size_B);
      }

      if (run_count == 0 ||
          !nvk_descriptor_run_add(&prepared->runs[run_count - 1], &run))
         prepared->runs[run_count++] = run;
   }

   prepared->layout_id = layout->update_id;
   prepared->dirty_start = dirty_start;
   prepared->dirty_end = dirty_end;
   prepared->run_count = run_count;
}

static ALWAYS_INLINE void
nvk_descriptor_template_write(const struct nvk_physical_device *pdev,
                              const struct nvk_descriptor_template *prepared,
                              void *map, union nvk_buffer_descriptor *buffers,
                              const void *data)
{
   const struct nvk_descriptor_run *run = prepared->runs;
   for (uint32_t i = prepared->run_count; i > 0; i--, run++) {
      write_descs(pdev, run->kind, run->count,
                  map + run->offset, buffers ? buffers + run->buffer : NULL,
                  data + run->info_offset, run->info_stride);
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
nvk_CreateDescriptorUpdateTemplate(
   VkDevice device,
   const VkDescriptorUpdateTemplateCreateInfo *pCreateInfo,
   const VkAllocationCallbacks *pAllocator,
   VkDescriptorUpdateTemplate *pDescriptorUpdateTemplate)
{
   VK_FROM_HANDLE(nvk_device, dev, device);
   struct vk_descriptor_update_template *template;
   const struct nvk_descriptor_set_layout *layout;

   const size_t prepared_size =
      sizeof(struct nvk_descriptor_template) +
      pCreateInfo->descriptorUpdateEntryCount *
      sizeof(struct nvk_descriptor_run);
   VkResult result =
      vk_descriptor_update_template_create(&dev->vk, pCreateInfo,
                                           prepared_size, &template);
   if (result != VK_SUCCESS)
      return result;

   if (template->type == VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET) {
      layout = nvk_descriptor_set_layout_from_handle(
         pCreateInfo->descriptorSetLayout);
   } else {
      VK_FROM_HANDLE(vk_pipeline_layout, pipeline_layout,
                     pCreateInfo->pipelineLayout);
      layout = vk_to_nvk_descriptor_set_layout(
         pipeline_layout->set_layouts[pCreateInfo->set]);
   }
   nvk_descriptor_template_init(template->driver_data, layout, template);

   *pDescriptorUpdateTemplate =
      vk_descriptor_update_template_to_handle(template);

   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
nvk_UpdateDescriptorSetWithTemplate(VkDevice device,
                                    VkDescriptorSet descriptorSet,
                                    VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                    const void *pData)
{
   VK_FROM_HANDLE(nvk_device, dev, device);
   VK_FROM_HANDLE(nvk_descriptor_set, set, descriptorSet);
   VK_FROM_HANDLE(vk_descriptor_update_template, template,
                  descriptorUpdateTemplate);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   const struct nvk_descriptor_template *prepared = template->driver_data;

   if (unlikely(prepared->layout_id != set->layout->update_id)) {
      struct nvk_descriptor_writer w;
      nvk_descriptor_writer_init_set(pdev, &w, set);
      write_any_template_descs(&w, template, pData);
      nvk_descriptor_writer_finish(&w);
      return;
   }

   nvk_descriptor_template_write(pdev, prepared, set->map,
                                 set->dynamic_buffers, pData);

   if (unlikely(set->needs_sync)) {
      nvk_descriptor_set_sync(pdev, set, prepared->dirty_start,
                              prepared->dirty_end);
   }
}

void
nvk_push_descriptor_set_update_template(
   struct nvk_device *dev,
   struct nvk_push_descriptor_set *push_set,
   struct nvk_descriptor_set_layout *layout,
   const struct vk_descriptor_update_template *template,
   const void *data)
{
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);
   const struct nvk_descriptor_template *prepared = template->driver_data;

   if (unlikely(prepared->layout_id != layout->update_id)) {
      struct nvk_descriptor_writer w;
      nvk_descriptor_writer_init_push(pdev, &w, layout, push_set);
      write_any_template_descs(&w, template, data);
      return;
   }

   push_set->size_B = layout->non_variable_descriptor_buffer_size;
   nvk_descriptor_template_write(pdev, prepared, push_set->data, NULL, data);
}

VKAPI_ATTR void VKAPI_CALL
nvk_DestroyDescriptorUpdateTemplate(
   VkDevice device,
   VkDescriptorUpdateTemplate descriptorUpdateTemplate,
   const VkAllocationCallbacks *pAllocator)
{
   vk_common_DestroyDescriptorUpdateTemplate(device, descriptorUpdateTemplate,
                                             pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL
nvk_CreateSamplerYcbcrConversion(
   VkDevice device,
   const VkSamplerYcbcrConversionCreateInfo *pCreateInfo,
   const VkAllocationCallbacks *pAllocator,
   VkSamplerYcbcrConversion *pYcbcrConversion)
{
   return vk_common_CreateSamplerYcbcrConversion(device, pCreateInfo, pAllocator,
                                                 pYcbcrConversion);
}

VKAPI_ATTR void VKAPI_CALL
nvk_DestroySamplerYcbcrConversion(
   VkDevice device,
   VkSamplerYcbcrConversion ycbcrConversion,
   const VkAllocationCallbacks *pAllocator)
{
   vk_common_DestroySamplerYcbcrConversion(device, ycbcrConversion, pAllocator);
}

VKAPI_ATTR void VKAPI_CALL
nvk_GetDescriptorEXT(VkDevice _device,
                     const VkDescriptorGetInfoEXT *pDescriptorInfo,
                     size_t dataSize, void *pDescriptor)
{
   VK_FROM_HANDLE(nvk_device, dev, _device);
   const struct nvk_physical_device *pdev = nvk_device_physical(dev);

   switch (pDescriptorInfo->type) {
   case VK_DESCRIPTOR_TYPE_SAMPLER: {
      const VkDescriptorImageInfo info = {
         .sampler = *pDescriptorInfo->data.pSampler,
      };
      uint8_t plane_count;
      struct nvk_sampled_image_descriptor desc = { };
      get_sampled_image_view_desc(VK_DESCRIPTOR_TYPE_SAMPLER,
                                  &info, &desc, &plane_count);
      assert(plane_count == 1);
      assert(sizeof(desc) <= dataSize);
      memcpy(pDescriptor, &desc, sizeof(desc));
      break;
   }

   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: {
      uint8_t plane_count;
      struct nvk_sampled_image_descriptor desc[NVK_MAX_IMAGE_PLANES] = { };
      get_sampled_image_view_desc(pDescriptorInfo->type,
                                  pDescriptorInfo->data.pCombinedImageSampler,
                                  desc, &plane_count);
      assert(plane_count <= NVK_MAX_IMAGE_PLANES);
      assert(plane_count * sizeof(desc[0]) <= dataSize);
      memcpy(pDescriptor, desc, plane_count * sizeof(desc[0]));
      break;
   }

   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: {
      uint8_t plane_count;
      struct nvk_sampled_image_descriptor desc = {};
      get_sampled_image_view_desc(pDescriptorInfo->type,
                                  pDescriptorInfo->data.pSampledImage,
                                  &desc, &plane_count);
      assert(plane_count == 1);
      assert(sizeof(desc) <= dataSize);
      memcpy(pDescriptor, &desc, sizeof(desc));
      break;
   }

   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
      if (nvk_cls_eng3d(&pdev->info) >= MAXWELL_A) {
         struct nvk_storage_image_descriptor desc =
            get_storage_image_view_desc(pdev, pDescriptorInfo->data.pStorageImage);
         assert(sizeof(desc) <= dataSize);
         memcpy(pDescriptor, &desc, sizeof(desc));
      } else {
         struct nvk_kepler_storage_image_descriptor desc =
            get_kepler_storage_image_view_desc(pdev, pDescriptorInfo->data.pStorageImage);
         assert(sizeof(desc) <= dataSize);
         memcpy(pDescriptor, &desc, sizeof(desc));
      }
      break;

   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: {
      struct nvk_edb_buffer_view_descriptor desc =
         get_edb_buffer_view_desc(dev, pDescriptorInfo->data.pUniformTexelBuffer);
      assert(sizeof(desc) <= dataSize);
      memcpy(pDescriptor, &desc, sizeof(desc));
      break;
   }

   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
      struct nvk_edb_buffer_view_descriptor desc =
         get_edb_buffer_view_desc(dev, pDescriptorInfo->data.pStorageTexelBuffer);
      assert(sizeof(desc) <= dataSize);
      memcpy(pDescriptor, &desc, sizeof(desc));
      break;
   }

   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {
      VkDeviceAddressRangeEXT addr_range = { };
      if (pDescriptorInfo->data.pUniformBuffer != NULL &&
          pDescriptorInfo->data.pUniformBuffer->address != 0) {
         addr_range = (VkDeviceAddressRangeEXT) {
            .address = pDescriptorInfo->data.pUniformBuffer->address,
            .size = pDescriptorInfo->data.pUniformBuffer->range,
         };
      }
      union nvk_buffer_descriptor desc = nvk_ubo_descriptor(pdev, addr_range);
      assert(sizeof(desc) <= dataSize);
      memcpy(pDescriptor, &desc, sizeof(desc));
      break;
   }

   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
      VkDeviceAddressRangeEXT addr_range = { };
      if (pDescriptorInfo->data.pStorageBuffer != NULL &&
          pDescriptorInfo->data.pStorageBuffer->address != 0) {
         addr_range = (VkDeviceAddressRangeEXT) {
            .address = pDescriptorInfo->data.pStorageBuffer->address,
            .size = pDescriptorInfo->data.pStorageBuffer->range,
         };
      }
      union nvk_buffer_descriptor desc = ssbo_desc(pdev, addr_range);
      assert(sizeof(desc) <= dataSize);
      memcpy(pDescriptor, &desc, sizeof(desc));
      break;
   }

   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: {
      uint8_t plane_count;
      struct nvk_sampled_image_descriptor desc = {};
      get_sampled_image_view_desc(pDescriptorInfo->type,
                                  pDescriptorInfo->data.pInputAttachmentImage,
                                  &desc, &plane_count);
      assert(plane_count == 1);
      assert(sizeof(desc) <= dataSize);
      memcpy(pDescriptor, &desc, sizeof(desc));
      break;
   }

   default:
      UNREACHABLE("Unknown descriptor type");
   }
}
