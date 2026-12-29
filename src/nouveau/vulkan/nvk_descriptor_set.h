/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#ifndef NVK_DESCRIPTOR_SET
#define NVK_DESCRIPTOR_SET 1

#include "nvk_private.h"

#include "nvk_descriptor_types.h"
#include "nvk_device.h"
#include "nvk_physical_device.h"
#include "vk_object.h"
#include "vk_descriptor_update_template.h"

#include "util/vma.h"
#include "util/list.h"
#include "util/u_dynarray.h"

struct nvk_descriptor_set_layout;
struct nvkmd_mem;

/** Host memory for the sets of a linear pool */
struct nvk_descriptor_pool_block {
   struct nvk_descriptor_pool_block *next;
   uint32_t size_B;
   uint32_t used_B;
   alignas(8) char data[]; /* as malloc() does it on any system */
};

struct nvk_descriptor_pool {
   struct vk_object_base base;

   uint64_t mem_size_B;
   struct nvkmd_mem *mem;
   void *host_mem;

   /* Of mem, or host_mem which has no address */
   void *map;
   uint64_t addr;

   /* What the CPU writes to mem has to be flushed for the GPU. */
   bool needs_sync;

   /** Whether sets only ever go away all at once
    *
    * Clients which never free single sets typically allocate them for one
    * draw and reset the pool every frame.  Such a pool hands out descriptor
    * memory from start to end, takes the sets from a few host allocations
    * which survive vkResetDescriptorPool() and references a layout once
    * instead of once per set.
    */
   bool linear;

   /* Only if linear */
   uint64_t linear_used_B;
   struct nvk_descriptor_pool_block *first_block;
   struct nvk_descriptor_pool_block *block;
   struct util_dynarray layouts;

   /* The base of each new set.  Has neither private data nor a name. */
   struct vk_object_base set_base;

   /* What each entry of a new set's dynamic_buffers is.  It lives here
    * because compilers turn storing constant zeros in a loop into a call of
    * memset(), which takes longer than the few entries that sets have.
    */
   union nvk_buffer_descriptor null_buffer;

   /* Only if !linear */
   struct list_head sets;
   struct util_vma_heap heap;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(nvk_descriptor_pool, base, VkDescriptorPool,
                               VK_OBJECT_TYPE_DESCRIPTOR_POOL)

struct nvk_descriptor_set {
   struct vk_object_base base;

   struct nvk_descriptor_pool *pool;

   /* Link in nvk_descriptor_pool::sets unless the pool is linear */
   struct list_head link;

   struct nvk_descriptor_set_layout *layout;
   void *map;
   uint64_t addr;
   uint64_t mem_offset_B;
   uint32_t size_B;

   /* Same as in the pool */
   bool needs_sync;

   /* Dynamic buffers, then copies of the uniform buffer descriptors for which
    * nvk_descriptor_set_binding_layout::ubo_copy_index is not zero.
    */
   uint16_t buffer_count;
   union nvk_buffer_descriptor dynamic_buffers[];
};

VK_DEFINE_NONDISP_HANDLE_CASTS(nvk_descriptor_set, base, VkDescriptorSet,
                       VK_OBJECT_TYPE_DESCRIPTOR_SET)

static inline struct nvk_buffer_address
nvk_descriptor_set_addr(const struct nvk_descriptor_set *set)
{
   return (struct nvk_buffer_address) {
      .base_addr = set->addr,
      .size = set->size_B,
   };
}

/** Where the indices of uniform buffers start, see nvk_cbuf::dynamic_idx
 *
 * They tell sets with copies and pushed descriptors apart, so a shader which
 * wants the one finds nothing in the other.  0 is neither.
 */
#define NVK_SET_BUFFERS_START 1
#define NVK_PUSH_BUFFERS_START 256

struct nvk_push_descriptor_set {
   union {
      uint8_t data[NVK_PUSH_DESCRIPTOR_SET_SIZE];

      /* For uniform buffers, see nvk_descriptor_set_binding::buffers */
      union nvk_buffer_descriptor buffers[NVK_PUSH_DESCRIPTOR_SET_SIZE /
                                          sizeof(union nvk_buffer_descriptor)];
   };

   /* Bytes the bound layout actually occupies in data[] */
   uint32_t size_B;
};

/** Makes a uniform buffer descriptor
 *
 * The range has to be aligned to nvk_min_cbuf_alignment().  Its size is
 * rounded up, which robustUniformBufferAccessSizeAlignment allows.
 */
static inline union nvk_buffer_descriptor
nvk_ubo_descriptor(const struct nvk_physical_device *pdev,
                   VkDeviceAddressRangeKHR addr_range)
{
   const uint32_t min_cbuf_alignment = nvk_min_cbuf_alignment(&pdev->info);

   assert(addr_range.address % min_cbuf_alignment == 0);
   assert(addr_range.size <= NVK_MAX_CBUF_SIZE);

   addr_range.address = ROUND_DOWN_TO(addr_range.address, min_cbuf_alignment);
   addr_range.size = align(addr_range.size, min_cbuf_alignment);

   if (nvk_use_bindless_cbuf_2(&pdev->info)) {
      return (union nvk_buffer_descriptor) { .cbuf2 = {
         .base_addr_shift_6 = addr_range.address >> 6,
         .size_shift_4 = addr_range.size >> 4,
      }};
   } else if (nvk_use_bindless_cbuf(&pdev->info)) {
      return (union nvk_buffer_descriptor) { .cbuf = {
         .base_addr_shift_4 = addr_range.address >> 4,
         .size_shift_4 = addr_range.size >> 4,
      }};
   } else {
      return (union nvk_buffer_descriptor) { .addr = {
         .base_addr = addr_range.address,
         .size = addr_range.size,
      }};
   }
}

void
nvk_push_descriptor_set_update(struct nvk_device *dev,
                               struct nvk_push_descriptor_set *push_set,
                               struct nvk_descriptor_set_layout *layout,
                               uint32_t write_count,
                               const VkWriteDescriptorSet *writes);

void
nvk_push_descriptor_set_update_template(
   struct nvk_device *dev,
   struct nvk_push_descriptor_set *push_set,
   struct nvk_descriptor_set_layout *layout,
   const struct vk_descriptor_update_template *template,
   const void *data);

#endif
