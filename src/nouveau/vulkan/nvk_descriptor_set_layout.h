/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#ifndef NVK_DESCRIPTOR_SET_LAYOUT
#define NVK_DESCRIPTOR_SET_LAYOUT 1

#include "nvk_private.h"

#include "vk_descriptor_set_layout.h"
#include "vk_object.h"

#include "util/bitset.h"

struct nvk_device;
struct nvk_physical_device;
struct nvk_sampler;
struct vk_pipeline_layout;

/** What the API structures of descriptors turn into and where that belongs
 *
 * Most descriptors are a few words which are quickly put together.  It takes
 * much longer to find out how that goes, so this is part of the layout.
 */
enum ENUM_PACKED nvk_descriptor_kind {
   /** Anything else, takes write_any_desc() */
   NVK_DESCRIPTOR_KIND_OTHER,

   /** struct nvk_buffer_address in the memory of the set */
   NVK_DESCRIPTOR_KIND_SSBO,
   NVK_DESCRIPTOR_KIND_UBO,

   /** The same with a copy in nvk_descriptor_set::dynamic_buffers */
   NVK_DESCRIPTOR_KIND_COPIED_UBO,

   /** struct nvk_buffer_address in nvk_descriptor_set::dynamic_buffers only */
   NVK_DESCRIPTOR_KIND_DYNAMIC_SSBO,
   NVK_DESCRIPTOR_KIND_DYNAMIC_UBO,

   /** struct nvk_sampled_image_descriptor with both, an image or a sampler */
   NVK_DESCRIPTOR_KIND_TEXTURE,
   NVK_DESCRIPTOR_KIND_IMAGE,
   NVK_DESCRIPTOR_KIND_SAMPLER,

   /** struct nvk_storage_image_descriptor */
   NVK_DESCRIPTOR_KIND_STORAGE_IMAGE,

   /** struct nvk_buffer_view_descriptor */
   NVK_DESCRIPTOR_KIND_BUFFER_VIEW,
};

struct nvk_descriptor_set_binding_layout {
   /* The type of the descriptors in this binding */
   VkDescriptorType type;

   /* Flags provided when this binding was created */
   VkDescriptorBindingFlags flags;

   /* Number of array elements in this binding (or size in bytes for inline
   * uniform data)
   */
   uint32_t array_size;

   /* Offset into the descriptor buffer where this descriptor lives */
   uint32_t offset;

   /* Stride between array elements in the descriptor buffer */
   uint8_t stride;

   /* Index into the dynamic buffer binding array */
   uint8_t dynamic_buffer_index;

   /* One plus the index in nvk_descriptor_set::dynamic_buffers where copies
    * of this binding's uniform buffer descriptors start, or 0 if the CPU can
    * only write them.
    */
   uint8_t ubo_copy_index;

   /* What descriptors of this type are.  The descriptors of such a binding
    * are as far apart as they are large.
    */
   enum nvk_descriptor_kind kind;

   /* Where those of a kind which has something there start in
    * nvk_descriptor_set::dynamic_buffers
    */
   uint8_t first_buffer;

   /* Immutable samplers (or NULL if no immutable samplers) */
   struct nvk_sampler **immutable_samplers;
};

struct nvk_descriptor_set_layout {
   struct vk_descriptor_set_layout vk;

   VkDescriptorSetLayoutCreateFlagBits flags;

   /* Size of the descriptor buffer for this descriptor set */
   /* Does not contain the size needed for variable count descriptors */
   uint32_t non_variable_descriptor_buffer_size;

   /* Maximum possible buffer size for this descriptor set */
   uint32_t max_buffer_size;

   /* Which dynamic buffers are UBOs */
   BITSET_DECLARE(dynamic_ubos, NVK_MAX_DYNAMIC_BUFFERS);

   /* Entries in nvk_descriptor_set::dynamic_buffers which hold copies of
    * uniform buffer descriptors.  They follow the dynamic buffers.
    */
   uint32_t ubo_copy_count;

   /* Number of entries in nvk_descriptor_set::dynamic_buffers */
   uint32_t buffer_count;

   /* Size of a set without variable count descriptors and how much each of
    * those adds, or 0 if the layout has none.  The sum has to be aligned to
    * nvk_descriptor_set_align_B(), the size alone already is.
    */
   uint32_t set_size_B;
   uint32_t variable_stride;

   /* The descriptors live in nvk_root_descriptor_table::dynamic_buffers as an
    * array of 32-bit handles, see struct nvk_tgd3d_handle_set_info.
    */
   bool root_handles;

   /* Update templates are prepared for the layout they are created with.  This
    * tells layouts apart unless both have the same descriptors in the same
    * places.  It is never 0.
    */
   uint64_t update_id;

   /* Number of bindings in this descriptor set */
   uint32_t binding_count;

   /* One past the last immutable sampler binding, or zero when absent. */
   uint32_t immutable_sampler_binding_end;

   /* Address to the embedded sampler descriptor buffer.
    *
    * This is allocated from nvk_device::heap and has the size
    * non_variable_descriptor_buffer_size.
    */
   uint64_t embedded_samplers_addr;

   /* Bindings in this descriptor set */
   struct nvk_descriptor_set_binding_layout binding[0];
};

VK_DEFINE_NONDISP_HANDLE_CASTS(nvk_descriptor_set_layout, vk.base,
                               VkDescriptorSetLayout,
                               VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT)

void
nvk_descriptor_stride_align_for_type(const struct nvk_physical_device *pdev,
                                     VkPipelineLayoutCreateFlags layout_flags,
                                     VkDescriptorType type,
                                     const VkMutableDescriptorTypeListEXT *type_list,
                                     uint32_t *stride, uint32_t *alignment);

/** Alignment of the memory of descriptor sets */
uint32_t
nvk_descriptor_set_align_B(const struct nvk_physical_device *pdev);

static inline struct nvk_descriptor_set_layout *
vk_to_nvk_descriptor_set_layout(struct vk_descriptor_set_layout *layout)
{
   return container_of(layout, struct nvk_descriptor_set_layout, vk);
}

#endif
