/* SPDX-License-Identifier: MIT
 *
 * Usage: nvk-descriptor-check [seeds] [operations]
 *
 * Shaders find descriptors in the memory of sets, and the command stream takes
 * buffers from nvk_descriptor_set::dynamic_buffers.  This goes through random
 * layouts, pools, writes, copies, update templates and pushed descriptors.  It
 * keeps its own account of what has to be where, made from the objects which
 * are written and the rules of the specification, and compares all memory of
 * the pools with it after every operation, including what has to stay as it is.
 *
 * Some pools pretend that the GPU does not see what the CPU writes.  Then what
 * the driver flushes has to be all that has changed.
 *
 * Sets are also bound, several at a time and with pipeline layouts which have
 * only some sets in common.  That has to leave the right root table, both the
 * CPU's copy and what draws send to the GPU, the right constant buffers for
 * anything a shader can ask for, and a mark for each set where the next draw
 * gets other buffers than the last one.
 *
 * Allocations fail on purpose, both for lack of space in the pool and of host
 * memory, and nothing may be left over in the end.
 *
 * The driver is linked statically.  On Linux it takes the DRM shim.
 */
#include "nvk_buffer_view.h"
#include "nvk_cmd_buffer.h"
#include "nvk_descriptor_set.h"
#include "nvk_descriptor_set_layout.h"
#include "nvk_device.h"
#include "nvk_image_view.h"
#include "nvk_sampler.h"

#include "host_arguments.h"
#include "nvk_host.h"

#include "nv_push_cl9097.h"

#include <inttypes.h>
#include <string.h>

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);

#define CHECK_DEVICE_FUNCS(X)                                                 \
   X(CreateBufferView)                                                        \
   X(DestroyBufferView)                                                       \
   X(CreateSamplerYcbcrConversion)                                            \
   X(DestroySamplerYcbcrConversion)                                           \
   X(CreatePrivateDataSlot)                                                   \
   X(DestroyPrivateDataSlot)                                                  \
   X(SetPrivateData)                                                          \
   X(GetPrivateData)                                                          \
   X(SetDebugUtilsObjectNameEXT)                                              \
   X(CmdBindDescriptorSets2KHR)

enum {
   BUFFERS = 4,
   IMAGES = 6,
   SAMPLERS = 5,
   TEXELS = 4,
   PLANAR = 2,

   BINDINGS = 10,
   LAYOUTS = 28,
   TEMPLATES = 40,
   ENTRIES = 10,
   POOLS = 4,
   PLAN = 160,
   LAYOUT_SETS = 4, /* in pipeline layouts for pushes */
   BIND_SETS = 6, /* in those which sets are bound with */
   BIND_LAYOUTS = 4,
   PALETTE = 4,
   MAX_BUFFERS = NVK_PUSH_BUFFERS_START + NVK_PUSH_DESCRIPTOR_SET_SIZE / 16, /* indices in nvk_cbuf::dynamic_idx */
   BATCH = 6,
   PUSH_DESCRIPTORS = 32, /* which any implementation takes */

   SLOT = 32, /* for the API structures an update template reads */
   DATA = 512 * SLOT,

   ALIGNMENT = 256, /* of sets, and of uniform buffers */
};

/* Not a pointer or handle anyone may follow */
#define IGNORED ((void *)(uintptr_t)0x10)

struct planar {
   uint32_t planes;
   VkSamplerYcbcrConversion conversion;
   VkSampler sampler;
   VkImage image;
   VkDeviceMemory memory;
   VkImageView view;
};

struct binding {
   uint32_t number;
   VkDescriptorType type;
   uint32_t count;
   VkDescriptorBindingFlags flags;
   bool immutable;
   int planar; /* index of the format which the immutable samplers are for */
   VkSampler samplers[8];
   uint32_t type_count; /* a mutable descriptor can be */
   VkDescriptorType types[3];
};

struct layout {
   VkDescriptorSetLayout handle;
   const struct nvk_descriptor_set_layout *driver;
   VkDescriptorSetLayoutCreateFlags flags;
   uint32_t binding_count;
   struct binding bindings[BINDINGS]; /* by number */
   uint32_t like; /* index of the layout this was made from, or its own */

   /* For pushes, with the layout at any of the sets */
   VkPipelineLayout pipeline_layout;
   uint32_t set;
};

struct template {
   VkDescriptorUpdateTemplate handle;
   uint32_t layout;
   VkPipelineBindPoint bind_point; /* if the layout is for pushes */
   uint32_t entry_count;
   VkDescriptorUpdateTemplateEntry entries[ENTRIES];
};

struct pool;
struct set {
   VkDescriptorSet handle;
   const struct nvk_descriptor_set *driver;
   const struct layout *layout;
   struct pool *pool;
   uint32_t variable_count;
   uint8_t *bytes; /* in pool::expected */
   uint32_t buffer_count;
   struct nvk_buffer_address *buffers;
   uint64_t private_data;
};

struct pool {
   VkDescriptorPool handle;
   struct nvk_descriptor_pool *driver;
   VkDescriptorPoolCreateFlags flags;
   uint64_t size;
   uint8_t *expected;
   uint8_t *flushed; /* what the GPU sees, or NULL if that's everything */

   /* It has been created with space for exactly these. */
   uint32_t plan_count, plan_used;
   struct {
      const struct layout *layout;
      uint32_t variable_count;
   } plan[PLAN];
   bool freed; /* so there may be holes */

   uint32_t set_count, set_room;
   struct set **sets;
};

/* Where descriptors go to */
struct target {
   const struct layout *layout;
   uint32_t variable_count;
   uint8_t *bytes;
   struct nvk_buffer_address *buffers;
   bool pushed;
};

struct position {
   uint32_t binding; /* index */
   uint32_t element;
};

struct value {
   VkDescriptorBufferInfo buffer;
   VkDescriptorImageInfo image;
   VkBufferView texel;
};

static struct nvk_host host;
static struct {
#define X(name) PFN_vk##name name;
   CHECK_DEVICE_FUNCS(X)
#undef X
} vk;

static struct nvk_host_buffer buffers[BUFFERS];
static struct nvk_host_image images[IMAGES];
static VkSampler samplers[SAMPLERS];
static VkBuffer texel_buffer;
static VkDeviceMemory texel_memory;
static VkBufferView texels[TEXELS];
static struct planar planar[PLANAR];

static struct layout layouts[LAYOUTS];
static struct template templates[TEMPLATES];
static struct pool pools[POOLS];
static uint32_t pool_count;

static VkCommandPool command_pool;
static VkCommandBuffer command_buffer;
static VkCommandBuffer secondary; /* with nothing in it */
static struct {
   bool used;
   bool uploaded; /* since the last push */
   uint32_t size;
   uint8_t bytes[NVK_PUSH_DESCRIPTOR_SET_SIZE];
} pushed[2][BIND_SETS];

struct pipeline_layout {
   VkPipelineLayout handle;
   uint32_t set_count;
   const struct layout *sets[BIND_SETS]; /* NULL where it says nothing about the set */
   uint32_t starts[BIND_SETS + 1]; /* of the dynamic buffers of each set */
};

/* What is bound to graphics and compute */
static struct bound {
   const struct pipeline_layout *layout; /* NULL if there is nothing one may use */
   const struct set *set; /* NULL if that has been bound or pushed */
   struct nvk_buffer_address dynamic[NVK_MAX_DYNAMIC_BUFFERS]; /* with the offsets */
} bound[2][BIND_SETS];

/* What the last draw or dispatch has left behind */
static struct taken {
   bool any;
   struct nvk_root_reads reads;
   uint32_t memory_sets;
   struct nvk_root_descriptor_table root; /* which the GPU has */
   struct nvk_buffer_address sets[BIND_SETS];
   struct nvk_buffer_address dynamic[BIND_SETS][NVK_MAX_DYNAMIC_BUFFERS];
   struct nvk_buffer_address buffers[BIND_SETS][MAX_BUFFERS];
} taken[2];

static VkPrivateDataSlot private_slot;
static bool use_names;

static uint32_t seed_number, operation_number;
static const char *operation_name = "";

static struct {
   uint64_t sets, full, out_of_memory, resets, writes, run_over, copies, templates, foreign, pushes, flushed;
   uint64_t binds, draws, executed;
} counted;

#define FAIL(...)                                                             \
   do {                                                                       \
      printf("FAIL: seed %u operation %u (%s): ", seed_number,                \
             operation_number, operation_name);                               \
      printf(__VA_ARGS__);                                                    \
      printf("\n");                                                           \
      exit(1);                                                                \
   } while (0)
#define CHECK(expr)                                                           \
   do {                                                                       \
      if (!(expr))                                                            \
         FAIL("line %d: %s", __LINE__, #expr);                                \
   } while (0)

static uint64_t random_state;

static uint32_t
pick(uint32_t n)
{
   random_state ^= random_state << 13;
   random_state ^= random_state >> 7;
   random_state ^= random_state << 17;
   return (random_state >> 32) % n;
}

/* Host memory.  New memory is not zero, and any allocation can fail. */

static int64_t memory_live;
static int64_t memory_left = INT64_MAX;

struct block {
   size_t size, start;
};

static void *VKAPI_PTR
memory_allocate(void *user, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   if (memory_left <= 0)
      return NULL;
   memory_left--;
   alignment = MAX2(alignment, 16);
   uint8_t *start = malloc(size + sizeof(struct block) + alignment);
   NVK_HOST_CHECK(start);
   uint8_t *data = (uint8_t *)align64((uintptr_t)start + sizeof(struct block), alignment);
   ((struct block *)data)[-1] = (struct block) {size, data - start};
   memset(data, 0xa5, size);
   memory_live++;
   return data;
}

static void VKAPI_PTR
memory_free(void *user, void *data)
{
   if (!data)
      return;
   const struct block block = ((struct block *)data)[-1];
   memset(data, 0x5a, block.size);
   memory_live--;
   free((uint8_t *)data - block.start);
}

static void *VKAPI_PTR
memory_reallocate(void *user, void *old, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   if (!size) {
      memory_free(user, old);
      return NULL;
   }
   void *data = memory_allocate(user, size, alignment, scope);
   if (data && old) {
      memcpy(data, old, MIN2(size, ((struct block *)old)[-1].size));
      memory_free(user, old);
   }
   return data;
}

static const VkAllocationCallbacks callbacks = {
   .pfnAllocation = memory_allocate,
   .pfnReallocation = memory_reallocate,
   .pfnFree = memory_free,
};

/* Flushes */

void __real_nvkmd_mem_sync_to_gpu(struct nvkmd_mem *mem, bool client_map, uint64_t offset, uint64_t bytes);
void __wrap_nvkmd_mem_sync_to_gpu(struct nvkmd_mem *mem, bool client_map, uint64_t offset, uint64_t bytes);
void
__wrap_nvkmd_mem_sync_to_gpu(struct nvkmd_mem *mem, bool client_map, uint64_t offset, uint64_t bytes)
{
   for (uint32_t i = 0; i < pool_count; i++) {
      struct pool *pool = &pools[i];
      if (!pool->flushed || pool->driver->mem != mem)
         continue;
      const uint32_t atom = mem->dev->pdev->dev_info.nc_atom_size_B;
      if (client_map || !bytes || offset % atom || bytes % atom || offset + bytes > pool->size)
         FAIL("flushes %" PRIu64 " bytes at %" PRIu64, bytes, offset);
      memcpy(pool->flushed + offset, (uint8_t *)mem->map + offset, bytes);
      counted.flushed += bytes;
      return;
   }
   __real_nvkmd_mem_sync_to_gpu(mem, client_map, offset, bytes);
}

/* Layouts */

static bool
is_dynamic(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

static bool
is_buffer(VkDescriptorType type)
{
   return is_dynamic(type) || type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
}

static bool
is_texel(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
}

static uint32_t
element_count(const struct target *t, uint32_t b)
{
   const struct binding *binding = &t->layout->bindings[b];
   return binding->flags & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT ? t->variable_count : binding->count;
}

/* The bytes of one descriptor */
static uint32_t
descriptor_size(const struct binding *binding)
{
   switch (binding->type) {
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
      return 16;
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC:
      return 0;
   case VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK:
      return 1;
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
      return binding->planar >= 0 ? 4 * planar[binding->planar].planes : 4;
   case VK_DESCRIPTOR_TYPE_MUTABLE_EXT: {
      uint32_t size = 0;
      for (uint32_t i = 0; i < binding->type_count; i++)
         size = MAX2(size, descriptor_size(&(struct binding) {.type = binding->types[i], .planar = -1}));
      return size;
   }
   default:
      return 4;
   }
}

static uint32_t
descriptor_alignment(const struct binding *binding)
{
   return binding->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ? 4 :
          binding->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK ? ALIGNMENT : descriptor_size(binding);
}

static VkResult
create_layout_handle(struct layout *l)
{
   VkDescriptorSetLayoutBinding bindings[BINDINGS];
   VkDescriptorBindingFlags flags[BINDINGS];
   VkMutableDescriptorTypeListEXT lists[BINDINGS];
   uint32_t order[BINDINGS];
   for (uint32_t b = 0; b < l->binding_count; b++) {
      const uint32_t other = pick(b + 1);
      order[b] = b;
      SWAP(order[b], order[other]);
   }
   for (uint32_t i = 0; i < l->binding_count; i++) {
      const struct binding *binding = &l->bindings[order[i]];
      bindings[i] = (VkDescriptorSetLayoutBinding) {
         .binding = binding->number,
         .descriptorType = binding->type,
         .descriptorCount = binding->count,
         .stageFlags = VK_SHADER_STAGE_ALL,
         .pImmutableSamplers = binding->immutable ? binding->samplers : NULL,
      };
      flags[i] = binding->flags;
      lists[i] = (VkMutableDescriptorTypeListEXT) {binding->type_count, binding->types};
   }
   const VkMutableDescriptorTypeCreateInfoEXT mutable_info = {
      .sType = VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT,
      .mutableDescriptorTypeListCount = l->binding_count,
      .pMutableDescriptorTypeLists = lists,
   };
   return host.CreateDescriptorSetLayout(host.device, &(VkDescriptorSetLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .pNext = &(VkDescriptorSetLayoutBindingFlagsCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
         .pNext = &mutable_info,
         .bindingCount = l->binding_count,
         .pBindingFlags = flags,
      },
      .flags = l->flags,
      .bindingCount = l->binding_count,
      .pBindings = bindings,
   }, NULL, &l->handle);
}

/* Everything has a place of its own, in the order of the bindings. */
static void
check_layout(const struct layout *l)
{
   const struct nvk_descriptor_set_layout *driver = l->driver;
   uint32_t end = 0, dynamic = 0;
   bool copied[NVK_MAX_DYNAMIC_BUFFERS + NVK_MAX_CBUF_DESCRIPTORS] = {false};
   uint32_t variable = 0;
   for (uint32_t b = 0; b < l->binding_count; b++) {
      const struct binding *binding = &l->bindings[b];
      if (!binding->count)
         continue;
      CHECK(binding->number < driver->binding_count);
      const struct nvk_descriptor_set_binding_layout *place = &driver->binding[binding->number];
      const bool padded = (l->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT) &&
                          is_texel(binding->type);
      const uint32_t size = padded ? 16 : descriptor_size(binding);
      const uint32_t alignment = padded ? 16 : descriptor_alignment(binding);
      CHECK(place->type == binding->type && place->array_size == binding->count && place->flags == binding->flags);
      if (is_dynamic(binding->type)) {
         CHECK(place->dynamic_buffer_index == dynamic);
         dynamic += binding->count;
         continue;
      }
      CHECK(place->stride == size);
      CHECK(place->offset >= end && place->offset % alignment == 0);
      if (binding->flags & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT)
         variable = place->offset + size * binding->count;
      else
         end = place->offset + size * binding->count;
   }
   CHECK(driver->non_variable_descriptor_buffer_size >= end);
   CHECK(driver->non_variable_descriptor_buffer_size < end + ALIGNMENT);
   CHECK(driver->max_buffer_size >= MAX2(end, variable));
   for (uint32_t b = 0; b < l->binding_count; b++) {
      const struct binding *binding = &l->bindings[b];
      if (!binding->count || !driver->binding[binding->number].ubo_copy_index)
         continue;
      /* Nobody may look at what can still change after it has been bound. */
      CHECK(binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && !binding->flags);
      CHECK(!(l->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT));
      const uint32_t first = driver->binding[binding->number].ubo_copy_index - 1;
      for (uint32_t i = first; i < first + binding->count; i++) {
         CHECK(i >= dynamic && i < driver->buffer_count && !copied[i]);
         copied[i] = true;
      }
   }
   CHECK(driver->buffer_count == dynamic + driver->ubo_copy_count);
}

static void
random_layout(struct layout *l, bool push)
{
   static const VkDescriptorType types[] = {
      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
      VK_DESCRIPTOR_TYPE_SAMPLER, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
      VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
      /* not for pushes from here on */
      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
      VK_DESCRIPTOR_TYPE_MUTABLE_EXT, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK,
   };
   const uint32_t type_count = push ? 13 : 17;
   const bool late = !push && !pick(3); /* may be updated after it has been bound */

   *l = (struct layout) {
      .flags = push ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT :
               late ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0,
      .binding_count = pick(20) ? 1 + pick(BINDINGS) : 0,
   };

   /* Pushed texel views still use a single word, but their stride is
    * larger with descriptor buffer layouts.  Exercise both packing rules.
    */
   if (push && (seed_number & 1))
      l->flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;

   uint32_t number = pick(3) ? 0 : pick(4), total = 0;
   uint32_t dynamic_uniform = 0, dynamic_storage = 0;
   for (uint32_t b = 0; b < l->binding_count; b++) {
      struct binding *binding = &l->bindings[b];
      const bool again = b > 0 && pick(5) < 2;
      if (again) {
         *binding = binding[-1];
      } else {
         *binding = (struct binding) {.type = types[pick(type_count)], .planar = -1};
         if (late && is_dynamic(binding->type))
            binding->type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
         if (late && pick(2) && binding->type != VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT)
            binding->flags |= VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
         if (!push && !pick(5))
            binding->flags |= VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
      }
      binding->number = number;
      number += pick(4) ? 1 : 1 + pick(4);

      binding->count = !pick(12) ? 0 : pick(2) ? 1 : 1 + pick(6);
      if (binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && !push && !pick(8))
         binding->count = 20 + pick(130); /* more than sets keep copies of */
      if (binding->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)
         binding->count = 4 + 4 * pick(20);
      if (push)
         binding->count = MIN2(binding->count, PUSH_DESCRIPTORS - total);
      if (binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
         binding->count = MIN2(binding->count, 32 - dynamic_uniform);
         dynamic_uniform += binding->count;
      }
      if (binding->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
         binding->count = MIN2(binding->count, 32 - dynamic_storage);
         dynamic_storage += binding->count;
      }
      total += binding->count;

      if (binding->type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT && !again) {
         static const VkDescriptorType mutable_types[] = {
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_SAMPLER,
         };
         const uint32_t first = pick(ARRAY_SIZE(mutable_types));
         binding->type_count = 1 + pick(3);
         for (uint32_t i = 0; i < binding->type_count; i++)
            binding->types[i] = mutable_types[(first + i) % ARRAY_SIZE(mutable_types)];
      }

      const bool samples = binding->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                           binding->type == VK_DESCRIPTOR_TYPE_SAMPLER;
      if (samples && !again && !pick(4)) {
         binding->immutable = true;
         if (binding->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && pick(2))
            binding->planar = pick(PLANAR);
      }
      if (binding->immutable) {
         for (uint32_t i = 0; i < ARRAY_SIZE(binding->samplers); i++)
            binding->samplers[i] = binding->planar >= 0 ? planar[binding->planar].sampler : samplers[pick(SAMPLERS)];
      }
   }

   if (l->binding_count && !push && !pick(3)) {
      struct binding *last = &l->bindings[l->binding_count - 1];
      if (!is_dynamic(last->type) && last->count)
         last->flags |= VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
   }
}

static void
finish_layout(struct layout *l, uint32_t like)
{
   NVK_HOST_VK(create_layout_handle(l));
   l->driver = nvk_descriptor_set_layout_from_handle(l->handle);
   l->like = like;
   check_layout(l);

   /* The sets in front of it are empty. */
   l->set = pick(LAYOUT_SETS);
   VkDescriptorSetLayout handles[LAYOUT_SETS];
   VkDescriptorSetLayout empty;
   NVK_HOST_VK(host.CreateDescriptorSetLayout(host.device, &(VkDescriptorSetLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = l->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT,
   }, NULL, &empty));
   for (uint32_t i = 0; i < l->set; i++)
      handles[i] = empty;
   handles[l->set] = l->handle;
   NVK_HOST_VK(host.CreatePipelineLayout(host.device, &(VkPipelineLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = l->set + 1,
      .pSetLayouts = handles,
   }, NULL, &l->pipeline_layout));
   host.DestroyDescriptorSetLayout(host.device, empty, NULL);
}

static bool
is_push(const struct layout *l)
{
   return l->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
}

/* What a descriptor has to be */

static struct nvk_buffer_address
expected_buffer(VkDescriptorType type, const VkDescriptorBufferInfo *info)
{
   struct nvk_buffer_address address = {.size = 0};
   if (!info->buffer)
      return address;
   const struct nvk_host_buffer *buffer = NULL;
   for (uint32_t i = 0; i < BUFFERS; i++) {
      if (buffers[i].handle == info->buffer)
         buffer = &buffers[i];
   }
   NVK_HOST_CHECK(buffer);
   address.base_addr = buffer->address + info->offset;
   address.size = info->range == VK_WHOLE_SIZE ? buffer->size - info->offset : info->range;
   if (type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
      address.size = (address.size + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
   return address;
}

static void
expect(const struct target *t, struct position p, VkDescriptorType type, const struct value *v)
{
   const struct binding *binding = &t->layout->bindings[p.binding];
   const struct nvk_descriptor_set_binding_layout *place = &t->layout->driver->binding[binding->number];
   uint8_t *bytes = t->bytes + place->offset + p.element * place->stride;
   NVK_HOST_CHECK(p.element < element_count(t, p.binding));

   if (is_buffer(type)) {
      const struct nvk_buffer_address address = expected_buffer(type, &v->buffer);
      if (is_dynamic(type))
         t->buffers[place->dynamic_buffer_index + p.element] = address;
      else
         memcpy(bytes, &address, sizeof(address));
      if (type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && place->ubo_copy_index)
         t->buffers[place->ubo_copy_index - 1 + p.element] = address;
      return;
   }

   if (is_texel(type)) {
      VK_FROM_HANDLE(nvk_buffer_view, view, v->texel);
      uint32_t word = 0;
      STATIC_ASSERT(sizeof(view->desc) == sizeof(word));
      if (view)
         memcpy(&word, &view->desc, sizeof(word));
      memcpy(bytes, &word, sizeof(word));
      return;
   }

   VK_FROM_HANDLE(nvk_image_view, view, type == VK_DESCRIPTOR_TYPE_SAMPLER ? VK_NULL_HANDLE : v->image.imageView);
   if (type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
      const uint32_t word = view ? view->planes[0].storage_desc_index : 0;
      memcpy(bytes, &word, sizeof(word));
      return;
   }

   VkSampler handle = VK_NULL_HANDLE;
   if (type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)
      handle = binding->immutable ? binding->samplers[p.element % ARRAY_SIZE(binding->samplers)] : v->image.sampler;
   VK_FROM_HANDLE(nvk_sampler, sampler, handle);
   uint32_t planes = view ? view->plane_count : 1;
   if (sampler)
      planes = MAX2(planes, sampler->plane_count);
   for (uint32_t i = 0; i < planes; i++) {
      uint32_t word = view && i < view->plane_count ? view->planes[i].sampled_desc_index : 0;
      if (sampler)
         word |= sampler->planes[MIN2(i, sampler->plane_count - 1)].desc_index << 20;
      memcpy(bytes + 4 * i, &word, sizeof(word));
   }
}

/* Goes to the next element, which may be in another binding of the same kind.
 * Bindings without descriptors are skipped. */
static bool
next_position(const struct target *t, struct position *p)
{
   if (++p->element < element_count(t, p->binding))
      return true;
   const struct binding *from = &t->layout->bindings[p->binding];
   if (from->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK || from->type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT)
      return false;
   for (uint32_t b = p->binding + 1; b < t->layout->binding_count; b++) {
      const struct binding *to = &t->layout->bindings[b];
      if (!to->count)
         continue;
      if (to->type != from->type || to->flags != from->flags || to->immutable != from->immutable ||
          to->planar != from->planar || !element_count(t, b))
         return false;
      *p = (struct position) {b, 0};
      return true;
   }
   return false;
}

/* A random range of descriptors, or 0 if there is none */
static uint32_t
random_range(const struct target *t, struct position *start)
{
   if (!t->layout->binding_count)
      return 0;
   const uint32_t b = pick(t->layout->binding_count), count = element_count(t, b);
   const struct binding *binding = &t->layout->bindings[b];
   if (!count)
      return 0;
   if (binding->type == VK_DESCRIPTOR_TYPE_SAMPLER && binding->immutable && !t->pushed)
      return 0;
   *start = (struct position) {b, pick(count)};
   if (binding->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
      start->element &= ~3u;
      return 4 + 4 * pick((count - start->element) / 4);
   }
   uint32_t room = count - start->element;
   if (room > 16)
      return 1 + pick(16);
   if (!pick(4)) {
      struct position p = {b, count - 1};
      while (next_position(t, &p) && room < 24)
         room++;
      const uint32_t range = 1 + pick(room);
      counted.run_over += range > count - start->element;
      return range;
   }
   return 1 + pick(room);
}

static VkDescriptorType
written_type(const struct binding *binding)
{
   return binding->type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT ? binding->types[pick(binding->type_count)] : binding->type;
}

static struct value
random_value(const struct binding *binding, VkDescriptorType type)
{
   struct value v = {
      .buffer = {.buffer = (VkBuffer)IGNORED, .offset = 1, .range = 1},
      .image = {.sampler = (VkSampler)IGNORED, .imageView = (VkImageView)IGNORED},
      .texel = (VkBufferView)IGNORED,
   };
   const bool null = !pick(12);
   if (is_buffer(type)) {
      const bool uniform = type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
      if (null) {
         v.buffer = (VkDescriptorBufferInfo) {.range = VK_WHOLE_SIZE};
         return v;
      }
      const struct nvk_host_buffer *buffer = &buffers[pick(BUFFERS)];
      const VkPhysicalDeviceLimits *limits = &host.properties.limits;
      const uint32_t alignment = uniform ? limits->minUniformBufferOffsetAlignment :
                                           limits->minStorageBufferOffsetAlignment;
      const VkDeviceSize max = uniform ? limits->maxUniformBufferRange : limits->maxStorageBufferRange;
      v.buffer.buffer = buffer->handle;
      v.buffer.offset = pick(buffer->size / alignment) * alignment;
      const VkDeviceSize room = buffer->size - v.buffer.offset;
      v.buffer.range = room <= max && pick(2) ? VK_WHOLE_SIZE : pick(3) ? 1 + pick(MIN2(room, max)) : MIN2(room, max);
      return v;
   }
   if (is_texel(type)) {
      v.texel = null ? VK_NULL_HANDLE : texels[pick(TEXELS)];
      return v;
   }
   if (type != VK_DESCRIPTOR_TYPE_SAMPLER) {
      v.image.imageView = null ? VK_NULL_HANDLE :
                          binding->planar >= 0 ? planar[binding->planar].view : images[pick(IMAGES)].view;
   }
   if ((type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) && !binding->immutable)
      v.image.sampler = samplers[pick(SAMPLERS)];
   return v;
}

/* Comparisons */

static const struct set *
set_at(const struct pool *pool, uint64_t offset)
{
   for (uint32_t i = 0; i < pool->set_count; i++) {
      const uint64_t start = pool->sets[i]->bytes - pool->expected;
      if (offset >= start && offset < start + pool->sets[i]->driver->size_B)
         return pool->sets[i];
   }
   return NULL;
}

static void
check_memory(const struct pool *pool, const uint8_t *memory, const char *what)
{
   if (!memcmp(memory, pool->expected, pool->size))
      return;
   uint64_t at = 0;
   while (memory[at] == pool->expected[at])
      at++;
   const struct set *set = set_at(pool, at);
   if (!set)
      FAIL("%s of pool %td at %" PRIu64 ", in no set, is %02x instead of %02x", what, pool - pools, at, memory[at],
           pool->expected[at]);
   const uint64_t offset = at - (set->bytes - pool->expected);
   const struct nvk_descriptor_set_layout *driver = set->layout->driver;
   uint32_t b = 0;
   for (uint32_t i = 0; i < driver->binding_count; i++) {
      if (driver->binding[i].array_size && driver->binding[i].stride && driver->binding[i].offset <= offset)
         b = i;
   }
   const uint64_t word = at & ~3ull;
   FAIL("%s of pool %td, a set of layout %td at %" PRIu64 ", binding %u of type %u element %" PRIu64
        ": %08x instead of %08x", what, pool - pools, set->layout - layouts, offset, b, driver->binding[b].type,
        (offset - driver->binding[b].offset) / MAX2(driver->binding[b].stride, 1), *(const uint32_t *)(memory + word),
        *(const uint32_t *)(pool->expected + word));
}

static void
check_everything(void)
{
   for (uint32_t i = 0; i < pool_count; i++) {
      const struct pool *pool = &pools[i];
      if (!pool->handle)
         continue;
      check_memory(pool, pool->driver->map, "memory");
      if (pool->flushed)
         check_memory(pool, pool->flushed, "what the GPU sees");
      uint64_t host_bytes = 0;
      for (uint32_t s = 0; s < pool->set_count; s++) {
         const struct set *set = pool->sets[s];
         host_bytes += align(sizeof(*set->driver) + set->buffer_count * sizeof(set->driver->dynamic_buffers[0]), 16);
         for (uint32_t b = 0; b < set->buffer_count; b++) {
            const struct nvk_buffer_address *is = &set->driver->dynamic_buffers[b].addr, *should = &set->buffers[b];
            if (memcmp(is, should, sizeof(*is)))
               FAIL("buffer %u of a set of layout %td is %" PRIx64 "+%x instead of %" PRIx64 "+%x", b,
                    set->layout - layouts, is->base_addr, is->size, should->base_addr, should->size);
         }
      }
      if (pool->driver->linear) {
         /* All host memory which isn't part of a set can be used again. */
         for (const struct nvk_descriptor_pool_block *block = pool->driver->first_block; block; block = block->next)
            host_bytes -= block->used_B;
         CHECK(!host_bytes);
      }
   }
   for (uint32_t c = 0; c < 2; c++) {
      VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command_buffer);
      const struct nvk_descriptor_state *desc = c ? &cmd->state.cs.descriptors : &cmd->state.gfx.descriptors;
      for (uint32_t s = 0; s < BIND_SETS; s++) {
         if (!pushed[c][s].used)
            continue;
         CHECK(desc->sets[s].type == NVK_DESCRIPTOR_SET_TYPE_PUSH && !desc->sets[s].set);
         CHECK(!(desc->push_dirty & (1u << s)) == pushed[c][s].uploaded);
         CHECK(desc->sets[s].push->size_B == pushed[c][s].size);
         for (uint32_t i = 0; i < NVK_PUSH_DESCRIPTOR_SET_SIZE; i++) {
            if (desc->sets[s].push->data[i] != pushed[c][s].bytes[i])
               FAIL("byte %u of the pushed set %u is %02x instead of %02x", i, s, desc->sets[s].push->data[i],
                    pushed[c][s].bytes[i]);
         }
      }
   }
}

/* Pools and sets */

static uint32_t
set_size(const struct layout *l, uint32_t variable_count)
{
   uint32_t end = 0;
   const struct target t = {.layout = l, .variable_count = variable_count};
   for (uint32_t b = 0; b < l->binding_count; b++) {
      const struct nvk_descriptor_set_binding_layout *place = &l->driver->binding[l->bindings[b].number];
      if (l->bindings[b].count && place->stride)
         end = MAX2(end, place->offset + place->stride * element_count(&t, b));
   }
   return (end + ALIGNMENT - 1) / ALIGNMENT * ALIGNMENT;
}

static const struct layout *
random_set_layout(const struct pool *pool)
{
   for (;;) {
      const struct layout *l = &layouts[pick(LAYOUTS)];
      if (!is_push(l) && (!l->flags || pool->flags & VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT))
         return l;
   }
}

static uint32_t
random_variable_count(const struct layout *l)
{
   if (!l->binding_count)
      return 0;
   const struct binding *last = &l->bindings[l->binding_count - 1];
   if (!(last->flags & VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT))
      return 0;
   const uint32_t count = pick(last->count + 1);
   return last->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK ? count & ~3u : count;
}

static VkResult
create_pool(struct pool *pool)
{
   /* One size for each binding: the same type can come up several times. */
   VkDescriptorPoolSize sizes[PLAN * 2];
   VkMutableDescriptorTypeListEXT lists[PLAN * 2];
   uint32_t size_count = 0, blocks = 0;

   for (uint32_t i = 0; i < pool->plan_count; i++) {
      const struct layout *l = pool->plan[i].layout;
      const struct target t = {.layout = l, .variable_count = pool->plan[i].variable_count};
      for (uint32_t b = 0; b < l->binding_count; b++) {
         const struct binding *binding = &l->bindings[b];
         const uint32_t planes = binding->planar >= 0 ? planar[binding->planar].planes : 1;
         const uint32_t count = element_count(&t, b) * planes;
         if (!count)
            continue;
         blocks += binding->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
         uint32_t s = 0;
         while (s < size_count && (sizes[s].type != binding->type ||
                                   (binding->type == VK_DESCRIPTOR_TYPE_MUTABLE_EXT &&
                                    (lists[s].descriptorTypeCount != binding->type_count ||
                                     lists[s].pDescriptorTypes[0] != binding->types[0]))))
            s++;
         if (s == size_count) {
            NVK_HOST_CHECK(size_count < ARRAY_SIZE(sizes));
            sizes[size_count] = (VkDescriptorPoolSize) {.type = binding->type};
            lists[size_count++] = (VkMutableDescriptorTypeListEXT) {binding->type_count, binding->types};
         }
         sizes[s].descriptorCount += count;
      }
   }

   const VkMutableDescriptorTypeCreateInfoEXT mutable_info = {
      .sType = VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT,
      .mutableDescriptorTypeListCount = size_count,
      .pMutableDescriptorTypeLists = lists,
   };
   return host.CreateDescriptorPool(host.device, &(VkDescriptorPoolCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .pNext = &(VkDescriptorPoolInlineUniformBlockCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO,
         .pNext = &mutable_info,
         .maxInlineUniformBlockBindings = blocks,
      },
      .flags = pool->flags,
      .maxSets = pool->plan_count,
      .poolSizeCount = size_count,
      .pPoolSizes = sizes,
   }, NULL, &pool->handle);
}

static void
begin_pool(struct pool *pool)
{
   *pool = (struct pool) {.plan_count = 1 + pick(pick(3) ? 30 : PLAN)};
   if (pick(2))
      pool->flags |= VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
   if (!pick(3))
      pool->flags |= VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
   if (!pick(5))
      pool->flags |= VK_DESCRIPTOR_POOL_CREATE_HOST_ONLY_BIT_EXT;
   for (uint32_t i = 0; i < pool->plan_count; i++) {
      pool->plan[i].layout = random_set_layout(pool);
      pool->plan[i].variable_count = random_variable_count(pool->plan[i].layout);
   }

   /* Fails with every allocation it makes first */
   const int64_t live = memory_live;
   for (int64_t left = 0;; left++) {
      memory_left = left;
      const VkResult result = create_pool(pool);
      const bool enough = memory_left > 0;
      memory_left = INT64_MAX;
      if (result == VK_SUCCESS)
         break;
      CHECK(result == VK_ERROR_OUT_OF_HOST_MEMORY && !enough && memory_live == live);
      counted.out_of_memory++;
   }

   pool->driver = nvk_descriptor_pool_from_handle(pool->handle);
   pool->size = pool->driver->mem_size_B;
   pool->expected = malloc(pool->size);
   NVK_HOST_CHECK(pool->expected);
   memcpy(pool->expected, pool->driver->map, pool->size);
   if (pool->driver->mem && pick(2)) {
      pool->driver->needs_sync = true;
      pool->flushed = malloc(pool->size);
      NVK_HOST_CHECK(pool->flushed);
      memcpy(pool->flushed, pool->expected, pool->size);
   }
}

static void
forget_set(struct pool *pool, uint32_t i)
{
   free(pool->sets[i]->buffers);
   free(pool->sets[i]);
   pool->sets[i] = pool->sets[--pool->set_count];
}

static void
reset_pool(struct pool *pool)
{
   NVK_HOST_VK(host.ResetDescriptorPool(host.device, pool->handle, 0));
   while (pool->set_count)
      forget_set(pool, 0);
   pool->plan_used = 0;
   pool->freed = false;
   counted.resets++;
}

static void
end_pool(struct pool *pool)
{
   host.DestroyDescriptorPool(host.device, pool->handle, NULL);
   while (pool->set_count)
      forget_set(pool, 0);
   free(pool->sets);
   free(pool->expected);
   free(pool->flushed);
   memset(pool, 0, sizeof(*pool));
}

static void
add_set(struct pool *pool, const struct layout *l, uint32_t variable_count, VkDescriptorSet handle)
{
   CHECK(handle != VK_NULL_HANDLE);
   const struct nvk_descriptor_set *driver = nvk_descriptor_set_from_handle(handle);
   const uint32_t size = set_size(l, variable_count);
   const uint64_t offset = driver->mem_offset_B;
   CHECK(driver->layout == l->driver && driver->pool == pool->driver);
   CHECK(driver->base.type == VK_OBJECT_TYPE_DESCRIPTOR_SET && driver->base.client_visible);
   CHECK(!driver->base.object_name && driver->base.device == pool->driver->base.device);
   CHECK(driver->size_B == size && offset % ALIGNMENT == 0 && offset + size <= pool->size);
   if (size)
      CHECK(driver->map == (uint8_t *)pool->driver->map + offset);
   if (size && pool->driver->mem)
      CHECK(driver->addr == pool->driver->mem->va->addr + offset);
   CHECK(driver->buffer_count == l->driver->buffer_count);
   CHECK(driver->needs_sync == !!pool->flushed);

   /* Neither the memory nor the driver's structures of sets overlap. */
   const uintptr_t start = (uintptr_t)driver, end = (uintptr_t)&driver->dynamic_buffers[driver->buffer_count];
   for (uint32_t i = 0; i < pool->set_count; i++) {
      const struct nvk_descriptor_set *other = pool->sets[i]->driver;
      CHECK(!size || offset + size <= other->mem_offset_B || offset >= other->mem_offset_B + other->size_B);
      CHECK(end <= (uintptr_t)other || start >= (uintptr_t)&other->dynamic_buffers[other->buffer_count]);
   }

   struct set *set = calloc(1, sizeof(*set));
   NVK_HOST_CHECK(set);
   *set = (struct set) {
      .handle = handle, .driver = driver, .layout = l, .pool = pool, .variable_count = variable_count,
      .bytes = pool->expected + offset, .buffer_count = driver->buffer_count,
      .buffers = calloc(MAX2(driver->buffer_count, 1), sizeof(struct nvk_buffer_address)),
   };
   if (pool->set_count == pool->set_room) {
      pool->set_room = MAX2(2 * pool->set_room, 64);
      pool->sets = realloc(pool->sets, pool->set_room * sizeof(*pool->sets));
      NVK_HOST_CHECK(pool->sets);
   }
   pool->sets[pool->set_count++] = set;
   counted.sets++;

   /* Immutable samplers are there from the beginning. */
   const struct target t = {l, variable_count, set->bytes, set->buffers, false};
   for (uint32_t b = 0; b < l->binding_count; b++) {
      if (!l->bindings[b].immutable)
         continue;
      const struct value v = {.image = {.imageView = VK_NULL_HANDLE}};
      for (uint32_t e = 0; e < element_count(&t, b); e++)
         expect(&t, (struct position) {b, e}, l->bindings[b].type, &v);
   }

   if (private_slot) {
      uint64_t data;
      vk.GetPrivateData(host.device, VK_OBJECT_TYPE_DESCRIPTOR_SET, (uint64_t)handle, private_slot, &data);
      if (data)
         FAIL("a new set has private data %" PRIx64, data);
   }
}

/* A call which fails half way through may have written samplers to memory which
 * is still free. */
static void
accept_free_memory(struct pool *pool)
{
   uint64_t start = 0;
   while (start < pool->size) {
      uint64_t end = pool->size, next = pool->size;
      for (uint32_t i = 0; i < pool->set_count; i++) {
         const uint64_t offset = pool->sets[i]->bytes - pool->expected, size = pool->sets[i]->driver->size_B;
         if (offset + size > start && offset < end) {
            end = MAX2(offset, start);
            next = offset + size;
         }
      }
      memcpy(pool->expected + start, (uint8_t *)pool->driver->map + start, end - start);
      if (pool->flushed)
         memcpy(pool->flushed + start, (uint8_t *)pool->driver->map + start, end - start);
      start = next;
   }
}

static VkResult
allocate_sets(struct pool *pool, uint32_t count, const struct layout **wanted, const uint32_t *variable_counts,
              VkDescriptorSet *handles)
{
   VkDescriptorSetLayout set_layouts[BATCH];
   bool variable = false;
   for (uint32_t i = 0; i < count; i++) {
      set_layouts[i] = wanted[i]->handle;
      variable |= variable_counts[i] > 0;
      handles[i] = (VkDescriptorSet)IGNORED;
   }
   /* Without this all counts are 0. */
   const VkDescriptorSetVariableDescriptorCountAllocateInfo info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO,
      .descriptorSetCount = variable || pick(2) ? count : 0,
      .pDescriptorCounts = variable_counts,
   };
   const unsigned layout_bytes = pool->driver->layouts.size;
   const VkResult result = host.AllocateDescriptorSets(host.device, &(VkDescriptorSetAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .pNext = variable || pick(2) ? &info : NULL,
      .descriptorPool = pool->handle,
      .descriptorSetCount = count,
      .pSetLayouts = set_layouts,
   }, handles);
   /* A failed batch must not pin layouts until the next reset. */
   if (result != VK_SUCCESS && pool->driver->linear)
      CHECK(pool->driver->layouts.size == layout_bytes);
   return result;
}

static void
op_allocate(struct pool *pool)
{
   const struct layout *wanted[BATCH];
   uint32_t variable_counts[BATCH], count = 1 + pick(BATCH);
   VkDescriptorSet handles[BATCH];
   const bool planned = pool->plan_used < pool->plan_count;
   if (planned)
      count = MIN2(count, pool->plan_count - pool->plan_used);
   for (uint32_t i = 0; i < count; i++) {
      wanted[i] = planned ? pool->plan[pool->plan_used + i].layout : random_set_layout(pool);
      variable_counts[i] = planned ? pool->plan[pool->plan_used + i].variable_count : random_variable_count(wanted[i]);
   }

   const bool linear = !(pool->flags & VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT);
   if (!pick(6)) {
      /* Without enough host memory there are no sets at all, and the pool is
       * as good as before. */
      const int64_t live = memory_live;
      memory_left = pick(count);
      const VkResult result = allocate_sets(pool, count, wanted, variable_counts, handles);
      const bool enough = memory_left > 0;
      memory_left = INT64_MAX;
      if (result == VK_SUCCESS) {
         for (uint32_t i = 0; i < count; i++)
            add_set(pool, wanted[i], variable_counts[i], handles[i]);
         pool->plan_used += planned ? count : 0;
         return;
      }
      if (result == VK_ERROR_OUT_OF_HOST_MEMORY) {
         CHECK(!enough);
         counted.out_of_memory++;
      }
      for (uint32_t i = 0; i < count; i++)
         CHECK(handles[i] == VK_NULL_HANDLE);
      if (!linear)
         CHECK(memory_live == live);
      accept_free_memory(pool);
      check_everything();
   }

   const uint64_t used = linear ? pool->driver->linear_used_B : pool->driver->heap.free_size;
   const VkResult result = allocate_sets(pool, count, wanted, variable_counts, handles);
   if (result == VK_SUCCESS) {
      for (uint32_t i = 0; i < count; i++)
         add_set(pool, wanted[i], variable_counts[i], handles[i]);
      pool->plan_used += planned ? count : 0;
      return;
   }

   if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)
      FAIL("result %d", result);
   if (planned && !pool->freed)
      FAIL("%u sets of %u the pool has been created for don't fit after %u", count, pool->plan_count, pool->plan_used);
   for (uint32_t i = 0; i < count; i++)
      CHECK(handles[i] == VK_NULL_HANDLE);
   CHECK(used == (linear ? pool->driver->linear_used_B : pool->driver->heap.free_size));
   counted.full++;
   accept_free_memory(pool);
   if (pick(3))
      reset_pool(pool);
   else
      pool->freed = true;
}

static void
op_free(struct pool *pool)
{
   if (pool->flags & VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT && pool->set_count && pick(4)) {
      VkDescriptorSet handles[BATCH];
      const uint32_t wanted = 1 + pick(BATCH), count = MIN2(wanted, pool->set_count);
      for (uint32_t i = 0; i < count; i++) {
         const uint32_t s = pick(pool->set_count);
         handles[i] = pool->sets[s]->handle;
         forget_set(pool, s);
      }
      if (count > 1 && !pick(4)) {
         host.FreeDescriptorSets(host.device, pool->handle, 1, &handles[count - 1]);
         handles[count - 1] = VK_NULL_HANDLE; /* which is ignored */
      }
      NVK_HOST_VK(host.FreeDescriptorSets(host.device, pool->handle, count, handles));
      pool->freed = true;
      /* What was planned last fits again if all sets are gone. */
      if (!pool->set_count) {
         pool->plan_used = 0;
         pool->freed = false;
      }
   } else if (!pick(8)) {
      reset_pool(pool);
   }
}

static struct set *
random_set(void)
{
   uint32_t count = 0;
   for (uint32_t i = 0; i < pool_count; i++)
      count += pools[i].set_count;
   if (!count)
      return NULL;
   for (;;) {
      struct pool *pool = &pools[pick(pool_count)];
      /* Mostly the latest ones */
      if (pool->set_count)
         return pool->sets[pick(2) ? pool->set_count - 1 - pick(MIN2(pool->set_count, 4)) : pick(pool->set_count)];
   }
}

static struct target
set_target(const struct set *set)
{
   return (struct target) {set->layout, set->variable_count, set->bytes, set->buffers, false};
}

/* Writes */

struct update {
   VkWriteDescriptorSet write;
   VkWriteDescriptorSetInlineUniformBlock block;
   VkDescriptorBufferInfo buffer[24];
   VkDescriptorImageInfo image[24];
   VkBufferView texel[24];
   uint32_t data[80];
};

static bool
random_write(const struct target *t, VkDescriptorSet handle, struct update *u)
{
   struct position p;
   const uint32_t count = random_range(t, &p);
   if (!count)
      return false;
   const struct binding *binding = &t->layout->bindings[p.binding];
   const VkDescriptorType type = written_type(binding);
   u->write = (VkWriteDescriptorSet) {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = handle,
      .dstBinding = binding->number,
      .dstArrayElement = p.element,
      .descriptorCount = count,
      .descriptorType = type,
      .pImageInfo = IGNORED,
      .pBufferInfo = IGNORED,
      .pTexelBufferView = IGNORED,
   };
   counted.writes++;
   if (type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
      NVK_HOST_CHECK(count <= sizeof(u->data));
      for (uint32_t i = 0; i < count / 4; i++)
         u->data[i] = pick(UINT32_MAX);
      u->block = (VkWriteDescriptorSetInlineUniformBlock) {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK,
         .dataSize = count,
         .pData = u->data,
      };
      u->write.pNext = &u->block;
      memcpy(t->bytes + t->layout->driver->binding[binding->number].offset + p.element, u->data, count);
      return true;
   }

   NVK_HOST_CHECK(count <= ARRAY_SIZE(u->buffer));
   for (uint32_t i = 0; i < count; i++) {
      if (i)
         NVK_HOST_CHECK(next_position(t, &p));
      const struct value v = random_value(&t->layout->bindings[p.binding], type);
      u->buffer[i] = v.buffer;
      u->image[i] = v.image;
      u->texel[i] = v.texel;
      expect(t, p, type, &v);
   }
   if (is_buffer(type))
      u->write.pBufferInfo = u->buffer;
   else if (is_texel(type))
      u->write.pTexelBufferView = u->texel;
   else if (type == VK_DESCRIPTOR_TYPE_SAMPLER && binding->immutable)
      u->write.pImageInfo = NULL; /* which only happens in pushes */
   else
      u->write.pImageInfo = u->image;
   return true;
}

static bool
random_copy(const struct set *from, const struct set *to, VkCopyDescriptorSet *copy)
{
   struct target s = set_target(from), d = set_target(to);
   struct position sp, dp;
   const uint32_t source_count = random_range(&s, &sp);
   const uint32_t target_count = random_range(&d, &dp);
   if (!source_count || !target_count || from->layout->flags != to->layout->flags)
      return false;
   const struct binding *sb = &s.layout->bindings[sp.binding], *db = &d.layout->bindings[dp.binding];
   if (sb->type != db->type || sb->planar != db->planar || sb->type_count != db->type_count ||
       (sb->type_count && memcmp(sb->types, db->types, sizeof(sb->types))))
      return false;
   uint32_t count = MIN2(source_count, target_count);
   if (sb->immutable || db->immutable)
      count = MIN2(count, MIN2(element_count(&s, sp.binding) - sp.element, element_count(&d, dp.binding) - dp.element));

   /* They must not overlap. */
   if (from == to) {
      struct position a = sp;
      for (uint32_t i = 0; i < count; i++) {
         struct position b = dp;
         for (uint32_t j = 0; j < count; j++) {
            if (a.binding == b.binding && a.element == b.element)
               return false;
            if (j + 1 < count)
               next_position(&d, &b);
         }
         if (i + 1 < count)
            next_position(&s, &a);
      }
   }

   *copy = (VkCopyDescriptorSet) {
      .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
      .srcSet = from->handle, .srcBinding = sb->number, .srcArrayElement = sp.element,
      .dstSet = to->handle, .dstBinding = db->number, .dstArrayElement = dp.element,
      .descriptorCount = count,
   };
   counted.copies++;
   for (uint32_t i = 0; i < count; i++) {
      const struct nvk_descriptor_set_binding_layout *source = &s.layout->driver->binding[s.layout->bindings[sp.binding].number];
      const struct nvk_descriptor_set_binding_layout *target = &d.layout->driver->binding[d.layout->bindings[dp.binding].number];
      if (is_dynamic(sb->type)) {
         d.buffers[target->dynamic_buffer_index + dp.element] = s.buffers[source->dynamic_buffer_index + sp.element];
      } else {
         const uint8_t *descriptor = s.bytes + source->offset + sp.element * source->stride;
         uint8_t *dest = d.bytes + target->offset + dp.element * target->stride;
         memcpy(dest, descriptor, target->stride);
         if (db->immutable) {
            CHECK(db->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
            VK_FROM_HANDLE(nvk_sampler, sampler, db->samplers[dp.element]);
            for (unsigned p = 0; p < target->stride / 4; p++) {
               uint32_t word;
               memcpy(&word, dest + 4 * p, sizeof(word));
               const unsigned plane = MIN2(p, sampler->plane_count - 1);
               word = (word & 0xfffff) | (sampler->planes[plane].desc_index << 20);
               memcpy(dest + 4 * p, &word, sizeof(word));
            }
         }
         if (target->ubo_copy_index)
            memcpy(&d.buffers[target->ubo_copy_index - 1 + dp.element], descriptor, sizeof(d.buffers[0]));
      }
      if (i + 1 < count)
         NVK_HOST_CHECK(next_position(&s, &sp) && next_position(&d, &dp));
   }
   return true;
}

static void
op_update(void)
{
   static struct update updates[8];
   VkWriteDescriptorSet writes[ARRAY_SIZE(updates)];
   VkCopyDescriptorSet copies[4];
   uint32_t write_count = 0, copy_count = 0;
   struct set *set = random_set();
   if (!set)
      return;
   for (uint32_t i = pick(ARRAY_SIZE(updates) + 1); i > 0; i--) {
      if (!pick(3))
         set = random_set();
      const struct target t = set_target(set);
      if (random_write(&t, set->handle, &updates[write_count])) {
         writes[write_count] = updates[write_count].write;
         write_count++;
      }
   }
   /* Copies come after all writes. */
   if (!pick(3)) {
      for (uint32_t tries = 0; tries < 40 && copy_count < ARRAY_SIZE(copies); tries++) {
         const struct set *from = random_set(), *to = pick(3) ? random_set() : from;
         copy_count += random_copy(from, to, &copies[copy_count]);
      }
   }
   host.UpdateDescriptorSets(host.device, write_count, write_count ? writes : NULL, copy_count,
                             copy_count ? copies : NULL);
}

/* Update templates */

static uint32_t
info_size(VkDescriptorType type)
{
   return is_buffer(type) ? sizeof(VkDescriptorBufferInfo) :
          is_texel(type) ? sizeof(VkBufferView) : sizeof(VkDescriptorImageInfo);
}

/* Looks for unused slots at regular distances */
static bool
place_entry(bool *used, uint32_t slots, VkDescriptorUpdateTemplateEntry *entry)
{
   if (entry->descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
      const uint32_t count = DIV_ROUND_UP(entry->descriptorCount, SLOT);
      const uint32_t first = pick(slots - count);
      for (uint32_t i = 0; i < count; i++) {
         if (used[first + i])
            return false;
      }
      memset(used + first, true, count);
      entry->offset = first * SLOT + 4 * pick(count * SLOT / 4 - entry->descriptorCount / 4 + 1);
      entry->stride = pick(100); /* ignored */
      return true;
   }

   const uint32_t distance = pick(8) ? 1 + pick(3) : 0;
   const uint32_t span = (entry->descriptorCount - 1) * distance;
   if (span >= slots)
      return false;
   const uint32_t first = pick(slots - span);
   for (uint32_t i = 0; i < entry->descriptorCount; i++) {
      if (used[first + i * distance])
         return false;
      if (!distance)
         break;
   }
   for (uint32_t i = 0; i < entry->descriptorCount; i++)
      used[first + i * distance] = true;
   const uint32_t shift = 8 * pick((SLOT - info_size(entry->descriptorType)) / 8 + 1);
   entry->offset = first * SLOT + shift;
   entry->stride = distance * SLOT;
   return true;
}

static void
random_template(struct template *template)
{
   *template = (struct template) {.layout = pick(LAYOUTS)};
   const struct layout *l = &layouts[template->layout];
   /* Whatever the count of a set, this has to be there. */
   const struct target t = {.layout = l, .variable_count = 0, .pushed = is_push(l)};
   if (!l->binding_count)
      return;

   bool used[DATA / SLOT] = {false};
   if (pick(2)) {
      /* The common kind: all bindings one after the other, with the data in
       * an array or a structure */
      const uint32_t size = pick(2) ? 24 : 32;
      uint32_t offset = 0;
      for (uint32_t b = 0; b < l->binding_count && template->entry_count < ENTRIES; b++) {
         const struct binding *binding = &l->bindings[b];
         const uint32_t count = element_count(&t, b);
         if (!count || count > 16 || !pick(8) || binding->type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK ||
             (binding->type == VK_DESCRIPTOR_TYPE_SAMPLER && binding->immutable && !t.pushed))
            continue;
         /* Either one entry or one for each descriptor */
         const bool each = pick(2);
         for (uint32_t e = 0; e < (each ? count : 1) && template->entry_count < ENTRIES; e++) {
            template->entries[template->entry_count++] = (VkDescriptorUpdateTemplateEntry) {
               .dstBinding = binding->number,
               .dstArrayElement = e,
               .descriptorCount = each ? 1 : count,
               .descriptorType = written_type(binding),
               .offset = offset + e * size,
               .stride = each && pick(2) ? 0 : size,
            };
         }
         offset += count * size;
      }
   } else {
      const uint32_t slots = 8 + pick(ARRAY_SIZE(used) - 8);
      for (uint32_t tries = 0; tries < 40 && template->entry_count < ENTRIES; tries++) {
         struct position p;
         const uint32_t count = random_range(&t, &p);
         if (!count)
            continue;
         const struct binding *binding = &l->bindings[p.binding];
         VkDescriptorUpdateTemplateEntry entry = {
            .dstBinding = binding->number,
            .dstArrayElement = p.element,
            .descriptorCount = count,
            .descriptorType = written_type(binding),
         };
         if (place_entry(used, slots, &entry))
            template->entries[template->entry_count++] = entry;
         if (!pick(6))
            break;
      }
   }
   if (!template->entry_count)
      return;

   template->bind_point = pick(2) ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
   const VkDescriptorUpdateTemplateCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
      .descriptorUpdateEntryCount = template->entry_count,
      .pDescriptorUpdateEntries = template->entries,
      .templateType = is_push(l) ? VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR :
                                   VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
      .descriptorSetLayout = is_push(l) ? (VkDescriptorSetLayout)IGNORED : l->handle,
      .pipelineBindPoint = template->bind_point,
      .pipelineLayout = is_push(l) ? l->pipeline_layout : (VkPipelineLayout)IGNORED,
      .set = is_push(l) ? l->set : UINT32_MAX,
   };
   const int64_t live = memory_live;
   for (int64_t left = 0;; left++) {
      memory_left = left;
      const VkResult result = host.CreateDescriptorUpdateTemplate(host.device, &info, NULL, &template->handle);
      memory_left = INT64_MAX;
      if (result == VK_SUCCESS)
         break;
      CHECK(result == VK_ERROR_OUT_OF_HOST_MEMORY && memory_live == live);
      counted.out_of_memory++;
   }
}

static int
binding_index(const struct layout *l, uint32_t number)
{
   for (uint32_t b = 0; b < l->binding_count; b++) {
      if (l->bindings[b].number == number)
         return b;
   }
   abort();
}

/* Whether a layout which is like the one of the template may take it.  Its
 * samplers can be others. */
static bool
template_fits(const struct template *template, const struct target *t)
{
   for (uint32_t i = 0; i < template->entry_count; i++) {
      const VkDescriptorUpdateTemplateEntry *entry = &template->entries[i];
      struct position p = {binding_index(t->layout, entry->dstBinding), entry->dstArrayElement};
      if (entry->descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK)
         continue;
      for (uint32_t j = 1; j < entry->descriptorCount; j++) {
         if (!next_position(t, &p))
            return false;
      }
   }
   return true;
}

/* Fills in the data of all entries */
static void
apply_template(const struct template *template, const struct target *t, uint8_t *data)
{
   for (uint32_t i = 0; i < DATA; i++)
      data[i] = pick(256);
   for (uint32_t i = 0; i < template->entry_count; i++) {
      const VkDescriptorUpdateTemplateEntry *entry = &template->entries[i];
      struct position p = {binding_index(t->layout, entry->dstBinding), entry->dstArrayElement};
      const struct binding *binding = &t->layout->bindings[p.binding];
      if (entry->descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) {
         memcpy(t->bytes + t->layout->driver->binding[binding->number].offset + p.element, data + entry->offset,
                entry->descriptorCount);
         continue;
      }
      struct value v;
      for (uint32_t j = 0; j < entry->descriptorCount; j++) {
         if (j)
            NVK_HOST_CHECK(next_position(t, &p));
         if (!j || entry->stride) {
            v = random_value(&t->layout->bindings[p.binding], entry->descriptorType);
            uint8_t *info = data + entry->offset + j * entry->stride;
            NVK_HOST_CHECK(info + info_size(entry->descriptorType) <= data + DATA);
            if (is_buffer(entry->descriptorType))
               memcpy(info, &v.buffer, sizeof(v.buffer));
            else if (is_texel(entry->descriptorType))
               memcpy(info, &v.texel, sizeof(v.texel));
            else
               memcpy(info, &v.image, sizeof(v.image));
         }
         expect(t, p, entry->descriptorType, &v);
      }
   }
}

static uint8_t template_data[DATA] __attribute__((aligned(16)));

static void
op_template(void)
{
   /* A set whose layout has the same descriptors will do as well */
   for (uint32_t tries = 0; tries < 60; tries++) {
      const struct template *template = &templates[pick(TEMPLATES)];
      const struct set *set = random_set();
      if (!set)
         return;
      const struct layout *l = &layouts[template->layout];
      if (!template->handle || is_push(l) || set->layout->like != l->like)
         continue;
      const struct target t = set_target(set);
      if (!template_fits(template, &t))
         continue;
      apply_template(template, &t, template_data);
      host.UpdateDescriptorSetWithTemplate(host.device, set->handle, template->handle, template_data);
      counted.templates++;
      counted.foreign += set->layout != l;
      return;
   }
}

/* Pushes */

/* Neither a new command buffer nor one that has executed others has any
 * bindings.
 */
static void
forget_bindings(void)
{
   memset(pushed, 0, sizeof(pushed));
   memset(bound, 0, sizeof(bound));
   memset(taken, 0, sizeof(taken));
   /* Other command buffers may have left anything there. */
   for (uint32_t c = 0; c < 2; c++) {
      for (uint32_t i = 0; i < sizeof(taken[c].root); i++)
         ((uint8_t *)&taken[c].root)[i] = pick(256);
   }
}

static void
begin_commands(void)
{
   nvk_host_begin(&host, command_buffer);
   forget_bindings();
}

static void
execute_commands(void)
{
   host.CmdExecuteCommands(command_buffer, 1, &secondary);
   forget_bindings();
   counted.executed++;
}

static void
op_push(void)
{
   if (!pick(40)) {
      NVK_HOST_VK(host.EndCommandBuffer(command_buffer));
      begin_commands();
   }
   const struct template *template = NULL;
   const struct layout *l;
   if (pick(2)) {
      uint32_t tries = 0;
      do {
         template = &templates[pick(TEMPLATES)];
         l = &layouts[template->layout];
         if (++tries > 100)
            return;
      } while (!is_push(l) || !template->handle);
   } else {
      do {
         l = &layouts[pick(LAYOUTS)];
      } while (!is_push(l));
   }
   const VkPipelineBindPoint bind_point = template ? template->bind_point :
                                          pick(2) ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
   if (template && pick(2)) {
      const struct layout *other = &layouts[pick(LAYOUTS)];
      if (other->like == l->like && template_fits(template, &(struct target) {.layout = other, .pushed = true})) {
         counted.foreign += other != l;
         l = other;
      }
   }
   uint8_t *bytes = pushed[bind_point == VK_PIPELINE_BIND_POINT_COMPUTE][l->set].bytes;
   const struct target t = {.layout = l, .bytes = bytes, .pushed = true};
   if (template) {
      apply_template(template, &t, template_data);
      host.CmdPushDescriptorSetWithTemplateKHR(command_buffer, template->handle, l->pipeline_layout, l->set,
                                               template_data);
   } else {
      static struct update updates[6];
      VkWriteDescriptorSet writes[ARRAY_SIZE(updates)];
      uint32_t count = 0;
      for (uint32_t i = 1 + pick(ARRAY_SIZE(updates)); i > 0; i--) {
         if (random_write(&t, VK_NULL_HANDLE, &updates[count])) {
            writes[count] = updates[count].write;
            count++;
         }
      }
      if (!count)
         return;
      host.CmdPushDescriptorSetKHR(command_buffer, bind_point, l->pipeline_layout, l->set, count, writes);
   }
   pushed[bind_point == VK_PIPELINE_BIND_POINT_COMPUTE][l->set].used = true;
   pushed[bind_point == VK_PIPELINE_BIND_POINT_COMPUTE][l->set].size = l->driver->non_variable_descriptor_buffer_size;
   counted.pushes++;
}

/* Binding sets */

static struct nvk_descriptor_state *
descriptor_state(uint32_t c)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command_buffer);
   return c ? &cmd->state.cs.descriptors : &cmd->state.gfx.descriptors;
}

static uint32_t
dynamic_count(const struct layout *l, VkDescriptorType type)
{
   uint32_t count = 0;
   for (uint32_t b = 0; l && b < l->binding_count; b++) {
      if (l->bindings[b].type == type)
         count += l->bindings[b].count;
   }
   return count;
}

/* The layouts come from the palette, so the same sets fit into different
 * places.  Often the first ones are those of another pipeline layout. */
static void
random_pipeline_layout(struct pipeline_layout *p, const struct pipeline_layout *like,
                       const struct layout *const *palette)
{
   *p = (struct pipeline_layout) {.set_count = 1 + pick(BIND_SETS)};
   const uint32_t common = like ? pick(like->set_count + 1) : 0;
   uint32_t uniform = 0, storage = 0;
   bool push = false;
   for (uint32_t s = 0; s < p->set_count; s++) {
      const struct layout *l = s < common ? like->sets[s] : pick(8) ? palette[pick(PALETTE)] : NULL;
      const uint32_t uniforms = dynamic_count(l, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC);
      const uint32_t storages = dynamic_count(l, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC);
      if (uniform + uniforms > host.properties.limits.maxDescriptorSetUniformBuffersDynamic ||
          storage + storages > host.properties.limits.maxDescriptorSetStorageBuffersDynamic ||
          (l && is_push(l) && push)) {
         p->starts[s + 1] = p->starts[s];
         continue;
      }
      push |= l && is_push(l);
      uniform += uniforms;
      storage += storages;
      p->sets[s] = l;
      p->starts[s + 1] = uniform + storage;
   }
   VkDescriptorSetLayout handles[BIND_SETS];
   for (uint32_t s = 0; s < p->set_count; s++)
      handles[s] = p->sets[s] ? p->sets[s]->handle : VK_NULL_HANDLE;
   NVK_HOST_VK(host.CreatePipelineLayout(host.device, &(VkPipelineLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = p->set_count,
      .pSetLayouts = handles,
   }, NULL, &p->handle));
}

/* Pipeline layouts are compatible for a set if they are the same up to there. */
static bool
compatible(const struct pipeline_layout *a, const struct pipeline_layout *b, uint32_t set)
{
   for (uint32_t s = 0; s <= set; s++) {
      if (s >= a->set_count || s >= b->set_count || a->sets[s] != b->sets[s])
         return false;
   }
   return true;
}

static void
bound_with(uint32_t c, uint32_t set, const struct pipeline_layout *layout)
{
   for (uint32_t s = 0; s < BIND_SETS; s++) {
      if (bound[c][s].layout && !compatible(bound[c][s].layout, layout, MIN2(s, set)))
         bound[c][s].layout = NULL;
   }
   bound[c][set] = (struct bound) {.layout = layout};
}

/* An offset which leaves the buffer within the one it is in: at least first
 * times the alignment, and at most last times */
static uint32_t
random_offset(VkDescriptorType type, const struct nvk_buffer_address *address, uint32_t first, uint32_t last)
{
   const uint32_t steps = first + pick(last - first + 1);
   const VkPhysicalDeviceLimits *limits = &host.properties.limits;
   const uint32_t alignment = type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ?
                              limits->minUniformBufferOffsetAlignment : limits->minStorageBufferOffsetAlignment;
   for (uint32_t i = 0; i < BUFFERS; i++) {
      const uint64_t start = address->base_addr - buffers[i].address, end = start + address->size;
      if (address->base_addr < buffers[i].address || end > buffers[i].size)
         continue;
      return alignment * MIN2(steps, (buffers[i].size - end) / alignment);
   }
   return alignment * steps; /* no buffer */
}

static const struct set *
random_set_with(const struct layout *l, bool any)
{
   const struct set *found = NULL;
   uint32_t count = 0;
   for (uint32_t i = 0; i < pool_count; i++) {
      if (pools[i].flags & VK_DESCRIPTOR_POOL_CREATE_HOST_ONLY_BIT_EXT)
         continue;
      for (uint32_t s = 0; s < pools[i].set_count; s++) {
         if (pools[i].sets[s]->layout == l && (!count++ || (any && !pick(count))))
            found = pools[i].sets[s];
      }
   }
   return found;
}

/* With little choice, sets often take the place of others with just the same
 * buffers. */
static void
bind_sets(const struct pipeline_layout *layout, bool little_choice)
{
   /* Neither is possible for sets which are pushed. */
   uint32_t first = pick(layout->set_count), end = first;
   const uint32_t wanted = first + 1 + pick(layout->set_count - first);
   while (end < wanted && !(layout->sets[end] && is_push(layout->sets[end])))
      end++;
   if (first == end)
      return;

   const bool both = !pick(4);
   const uint32_t points = both ? 3 : 1 << pick(2);
   VkDescriptorSet handles[BIND_SETS];
   const struct set *sets[BIND_SETS];
   uint32_t offsets[NVK_MAX_DYNAMIC_BUFFERS], offset_count = 0;
   const uint32_t first_step = little_choice ? pick(2) : 0;
   const uint32_t last_step = little_choice ? first_step : pick(2) ? 2 : 1000;
   for (uint32_t s = first; s < end; s++) {
      sets[s] = layout->sets[s] && pick(8) ? random_set_with(layout->sets[s], !little_choice) : NULL;
      handles[s] = sets[s] ? sets[s]->handle : VK_NULL_HANDLE;
      struct bound b = {.layout = layout, .set = sets[s]};
      const struct layout *l = sets[s] ? sets[s]->layout : NULL;
      for (uint32_t i = 0, d = 0; l && i < l->binding_count; i++) {
         if (!is_dynamic(l->bindings[i].type))
            continue;
         for (uint32_t e = 0; e < l->bindings[i].count; e++, d++) {
            const uint32_t offset = random_offset(l->bindings[i].type, &sets[s]->buffers[d], first_step, last_step);
            offsets[offset_count++] = offset;
            b.dynamic[d] = sets[s]->buffers[d];
            b.dynamic[d].base_addr += offset;
         }
      }
      for (uint32_t c = 0; c < 2; c++) {
         if (!(points & (1u << c)))
            continue;
         bound_with(c, s, layout);
         bound[c][s] = b;
         pushed[c][s].used = false;
      }
   }

   if (both || pick(2)) {
      vk.CmdBindDescriptorSets2KHR(command_buffer, &(VkBindDescriptorSetsInfoKHR) {
         .sType = VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO_KHR,
         .stageFlags = (points & 1 ? VK_SHADER_STAGE_FRAGMENT_BIT : 0) | (points & 2 ? VK_SHADER_STAGE_COMPUTE_BIT : 0),
         .layout = layout->handle,
         .firstSet = first,
         .descriptorSetCount = end - first,
         .pDescriptorSets = handles + first,
         .dynamicOffsetCount = offset_count,
         .pDynamicOffsets = offset_count ? offsets : IGNORED,
      });
   } else {
      host.CmdBindDescriptorSets(command_buffer,
                                 points & 1 ? VK_PIPELINE_BIND_POINT_GRAPHICS : VK_PIPELINE_BIND_POINT_COMPUTE,
                                 layout->handle, first, end - first, handles + first, offset_count,
                                 offset_count ? offsets : IGNORED);
   }
   counted.binds += end - first;
}

/* Returns whether the command buffer has run out of memory. */
static bool
push_descriptors(const struct pipeline_layout *layout)
{
   for (uint32_t s = 0; s < layout->set_count; s++) {
      if (!layout->sets[s] || !is_push(layout->sets[s]))
         continue;
      const uint32_t c = pick(2);
      const struct target t = {.layout = layout->sets[s], .bytes = pushed[c][s].bytes, .pushed = true};
      static struct update update;
      if (!random_write(&t, VK_NULL_HANDLE, &update))
         return false;
      /* The first push needs memory.  Without it nothing changes. */
      const bool fails = !descriptor_state(c)->sets[s].push && !pick(8);
      memory_left = fails ? 0 : INT64_MAX;
      host.CmdPushDescriptorSetKHR(command_buffer, c ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS,
                                   layout->handle, s, 1, &update.write);
      memory_left = INT64_MAX;
      if (fails) {
         memset(pushed[c][s].bytes, 0, sizeof(pushed[c][s].bytes));
         counted.out_of_memory++;
         return true;
      }
      bound_with(c, s, layout);
      pushed[c][s].used = true;
      pushed[c][s].uploaded = false;
      pushed[c][s].size = t.layout->driver->non_variable_descriptor_buffer_size;
      counted.pushes++;
      return false;
   }
   return false;
}

/* The buffer in a slot of a shader */
static struct nvk_buffer_address
slot_buffer(uint32_t c, enum nvk_cbuf_type type, uint32_t set, uint32_t index)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command_buffer);
   const struct nvk_cbuf slot = {
      .type = type,
      .desc_set = set,
      .dynamic_idx = index,
      .desc_offset = type == NVK_CBUF_TYPE_UBO_DESC && index >= NVK_PUSH_BUFFERS_START ?
                     (index - NVK_PUSH_BUFFERS_START) * 16 : 0,
   };
   return nvk_cmd_buffer_get_cbuf_addr(nvk_device_physical(nvk_cmd_buffer_device(cmd)), descriptor_state(c), NULL,
                                       &slot);
}

/* A buffer has to be the right one, and if the last draw had another, the set
 * has to be marked. */
static void
check_slot(uint32_t c, enum nvk_cbuf_type type, uint32_t set, uint32_t index,
           const struct nvk_buffer_address *should, const struct nvk_buffer_address *before)
{
   const struct nvk_descriptor_state *desc = descriptor_state(c);
   const struct nvk_buffer_address is = slot_buffer(c, type, set, index);
   if (is.base_addr != should->base_addr || is.size != should->size)
      FAIL("%s: slot of type %u for set %u index %u is %" PRIx64 "+%x instead of %" PRIx64 "+%x",
           c ? "compute" : "graphics", type, set, index, is.base_addr, is.size, should->base_addr, should->size);
   if (!c && taken[c].any && (before->base_addr != is.base_addr || before->size != is.size) &&
       (!(desc->sets_dirty & (1u << set)) || !(desc->flush & NVK_DESCRIPTOR_FLUSH_CBUFS)))
      FAIL("nothing tells the next draw that the slot of type %u for set %u index %u is %" PRIx64 "+%x now, not %"
           PRIx64 "+%x", type, set, index, is.base_addr, is.size, before->base_addr, before->size);
}

static void
check_root_words(uint32_t c, const char *what, uint32_t set, const void *is, const void *should, uint32_t bytes)
{
   for (uint32_t i = 0; i < bytes / 4; i++) {
      uint32_t a, b;
      memcpy(&a, (const uint8_t *)is + 4 * i, sizeof(a));
      memcpy(&b, (const uint8_t *)should + 4 * i, sizeof(b));
      if (a != b)
         FAIL("%s: root table: %s of set %u, word %u is %x instead of %x", c ? "compute" : "graphics", what, set, i,
              a, b);
   }
}

/* Compares a root table with everything that is bound, or with those parts of
 * it which shaders read. */
static void
check_root(uint32_t c, const struct nvk_root_descriptor_table *root, const struct nvk_root_reads *reads)
{
   for (uint32_t s = 0; s < BIND_SETS; s++) {
      const struct bound *b = &bound[c][s];
      if (!b->layout)
         continue;
      if ((!reads || reads->sets & (1u << s)) && !pushed[c][s].used) {
         struct nvk_buffer_address address = {.size = 0};
         if (b->set) {
            address.base_addr = b->set->driver->addr;
            address.size = b->set->driver->size_B;
         }
         check_root_words(c, "address", s, &root->sets[s], &address, sizeof(address));
      }
      const uint32_t start = b->layout->starts[s], end = b->layout->starts[s + 1];
      if (start == end)
         continue;
      if ((!reads || reads->dynamic_starts) && root->set_dynamic_buffer_start[s] != start)
         FAIL("%s: root table: dynamic buffers of set %u start at %u instead of %u", c ? "compute" : "graphics", s,
              root->set_dynamic_buffer_start[s], start);
      for (uint32_t d = start; (!reads || reads->dynamic_buffers) && d < end; d++) {
         uint32_t words[4];
         for (uint32_t k = 0; k < 4; k++)
            words[k] = root->dynamic_buffers[k][d];
         check_root_words(c, "dynamic buffers", s, words, &b->dynamic[d - start], sizeof(words));
      }
   }
}

static void
check_bound(uint32_t c)
{
   const struct taken *t = &taken[c];
   check_root(c, nvk_descriptor_state_root(descriptor_state(c)), NULL);
   for (uint32_t s = 0; s < BIND_SETS; s++) {
      const struct bound *b = &bound[c][s];
      if (!b->layout)
         continue;
      const struct layout *l = b->layout->sets[s];
      for (uint32_t i = 0, d = 0; l && i < l->binding_count; i++) {
         for (uint32_t e = 0; is_dynamic(l->bindings[i].type) && e < l->bindings[i].count; e++, d++) {
            if (l->bindings[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
               check_slot(c, NVK_CBUF_TYPE_DYNAMIC_UBO, s, d, &b->dynamic[d], &t->dynamic[s][d]);
         }
      }

      const struct nvk_buffer_address none = {.size = 0};
      if (pushed[c][s].used) {
         for (uint32_t i = 0; i < l->binding_count; i++) {
            if (l->bindings[i].type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
               continue;
            for (uint32_t e = 0; e < l->bindings[i].count; e++) {
               const uint32_t offset = l->driver->binding[l->bindings[i].number].offset + 16 * e;
               const uint32_t index = NVK_PUSH_BUFFERS_START + offset / 16;
               struct nvk_buffer_address address;
               memcpy(&address, pushed[c][s].bytes + offset, sizeof(address));
               check_slot(c, NVK_CBUF_TYPE_UBO_DESC, s, index, &address, &t->buffers[s][index]);
            }
         }
         check_slot(c, NVK_CBUF_TYPE_UBO_DESC, s, NVK_SET_BUFFERS_START, &none, &t->buffers[s][NVK_SET_BUFFERS_START]);
         continue;
      }

      /* The size of a set is a multiple of the alignment. */
      check_slot(c, NVK_CBUF_TYPE_DESC_SET, s, 0, &nvk_descriptor_state_root(descriptor_state(c))->sets[s],
                 &t->sets[s]);
      const uint32_t count = b->set ? b->set->buffer_count : 0;
      for (uint32_t i = count ? b->layout->starts[s + 1] - b->layout->starts[s] : 0; i < count; i++) {
         const uint32_t index = NVK_SET_BUFFERS_START + i;
         check_slot(c, NVK_CBUF_TYPE_UBO_DESC, s, index, &b->set->buffers[i], &t->buffers[s][index]);
      }
      const uint32_t end = NVK_SET_BUFFERS_START + count;
      check_slot(c, NVK_CBUF_TYPE_UBO_DESC, s, end, &none, &t->buffers[s][end]);
      check_slot(c, NVK_CBUF_TYPE_UBO_DESC, s, NVK_PUSH_BUFFERS_START, &none, &t->buffers[s][NVK_PUSH_BUFFERS_START]);
   }
}

/* What has been pushed has to be where the root table says. */
static void
check_uploads(uint32_t c, uint32_t sets)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command_buffer);
   for (uint32_t s = 0; s < BIND_SETS; s++) {
      if (!pushed[c][s].used || !(sets & (1u << s)))
         continue;
      const struct nvk_buffer_address address = nvk_descriptor_state_root(descriptor_state(c))->sets[s];
      const uint8_t *found = NULL;
      list_for_each_entry(struct nvk_cmd_mem, mem, &cmd->owned_mem, link) {
         const uint64_t offset = address.base_addr - mem->mem->va->addr;
         if (address.base_addr >= mem->mem->va->addr && offset + address.size <= mem->mem->size_B)
            found = (const uint8_t *)mem->map + offset;
      }
      CHECK(found && address.size >= pushed[c][s].size && address.base_addr % ALIGNMENT == 0);
      CHECK(!memcmp(found, pushed[c][s].bytes, pushed[c][s].size));
      pushed[c][s].uploaded = true;
   }
}

/* Does with the descriptors what a draw or dispatch does.  Instead of shaders
 * there are random numbers for what they read. */
static void
draw_or_dispatch(uint32_t c)
{
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, command_buffer);
   struct nvk_descriptor_state *desc = descriptor_state(c);
   struct nvk_root_tracking *tracking = &desc->tracking;
   const struct nvk_root_descriptor_table *root = nvk_descriptor_state_root(desc);
   struct taken *t = &taken[c];

   if (!t->any || !pick(3)) {
      t->reads = (struct nvk_root_reads) {
         .sets = pick(1 << BIND_SETS), .dynamic_starts = pick(2), .dynamic_buffers = pick(2),
      };
      t->memory_sets = pick(1 << BIND_SETS);
      if (!c) {
         /* See nvk_descriptor_state_check_flush() */
         desc->reads = t->reads;
         desc->memory_sets = t->reads.sets | t->memory_sets;
         if (tracking->sets_stale & t->reads.sets || (tracking->starts_stale && t->reads.dynamic_starts) ||
             (tracking->dynamic_stale && t->reads.dynamic_buffers))
            desc->flush |= NVK_DESCRIPTOR_FLUSH_ROOT;
         if (desc->push_dirty & desc->memory_sets)
            desc->flush |= NVK_DESCRIPTOR_FLUSH_PUSH_SETS;
      }
   }

   const uint32_t memory_sets = t->reads.sets | t->memory_sets;
   if (c || desc->flush & NVK_DESCRIPTOR_FLUSH_PUSH_SETS) {
      desc->flush &= ~NVK_DESCRIPTOR_FLUSH_PUSH_SETS;
      nvk_cmd_buffer_flush_push_descriptors(cmd, desc, memory_sets);
   }
   check_uploads(c, memory_sets);

   if (desc->flush & NVK_DESCRIPTOR_FLUSH_ROOT) {
      if (c) {
         /* See nvk_cmd_flush_compute_root() */
         u_foreach_bit(s, tracking->sets_stale)
            t->root.sets[s] = root->sets[s];
         if (tracking->starts_stale)
            memcpy(t->root.set_dynamic_buffer_start, root->set_dynamic_buffer_start, NVK_MAX_SETS);
         if (tracking->dynamic_stale)
            memcpy(t->root.dynamic_buffers, root->dynamic_buffers, sizeof(root->dynamic_buffers));
         tracking->sets_stale = 0;
         tracking->starts_stale = false;
         tracking->dynamic_stale = 0;
         desc->flush &= ~NVK_DESCRIPTOR_FLUSH_ROOT;
      } else {
         const uint32_t *word = nvk_cmd_buffer_push(cmd, NVK_CMD_BUFFER_MAX_PUSH)->end;
         nvk_cmd_flush_gfx_root(cmd, &desc->reads);
         while (word < cmd->push.end) {
            const uint32_t count = word[0] >> 16 & 0x1fff;
            CHECK(word[0] >> 29 == 5 && (word[0] & 0xfff) * 4 == NV9097_LOAD_CONSTANT_BUFFER_OFFSET && count > 1);
            CHECK(word[1] + 4 * (count - 1) <= sizeof(t->root));
            memcpy((uint8_t *)&t->root + word[1], word + 2, 4 * (count - 1));
            word += 1 + count;
         }
         CHECK(word == cmd->push.end);
      }
   }
   check_root(c, &t->root, &t->reads);
   for (uint32_t s = 0; s < BIND_SETS; s++) {
      if (pushed[c][s].used && t->reads.sets & (1u << s))
         check_root_words(c, "address", s, &t->root.sets[s], &root->sets[s], sizeof(root->sets[s]));
   }

   t->any = true;
   counted.draws++;
   if (c)
      return; /* It looks at all slots every time. */
   for (uint32_t s = 0; s < BIND_SETS; s++) {
      t->sets[s] = slot_buffer(c, NVK_CBUF_TYPE_DESC_SET, s, 0);
      for (uint32_t d = 0; d + root->set_dynamic_buffer_start[s] < NVK_MAX_DYNAMIC_BUFFERS; d++)
         t->dynamic[s][d] = slot_buffer(c, NVK_CBUF_TYPE_DYNAMIC_UBO, s, d);
      for (uint32_t i = 1; i < MAX_BUFFERS; i++)
         t->buffers[s][i] = slot_buffer(c, NVK_CBUF_TYPE_UBO_DESC, s, i);
   }
   /* See nvk_cmd_flush_gfx_cbufs() */
   desc->sets_dirty = 0;
   desc->dynamic_dirty = 0;
   desc->flush &= ~NVK_DESCRIPTOR_FLUSH_CBUFS;
}

static void
op_bind(void)
{
   const bool little_choice = pick(2);
   const struct layout *palette[PALETTE];
   for (uint32_t i = 0; i < PALETTE; i++) {
      if (little_choice && i >= 2) {
         palette[i] = palette[i - 2];
         continue;
      }
      for (uint32_t tries = 0; tries < 6; tries++) {
         const struct set *set = pick(8) ? random_set() : NULL;
         palette[i] = set ? set->layout : &layouts[pick(LAYOUTS)];
         if (dynamic_count(palette[i], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC))
            break;
      }
   }
   static struct pipeline_layout made[BIND_LAYOUTS];
   for (uint32_t i = 0; i < BIND_LAYOUTS; i++)
      random_pipeline_layout(&made[i], i ? &made[pick(i)] : NULL, palette);

   /* What is bound must not change until the end, so it starts and ends here. */
   NVK_HOST_VK(host.EndCommandBuffer(command_buffer));
   begin_commands();
   bool failed = false;
   for (uint32_t i = 1 + pick(40); i > 0; i--) {
      const uint32_t what = pick(10);
      const struct pipeline_layout *layout = &made[pick(BIND_LAYOUTS)];
      if (!pick(30))
         execute_commands();
      else if (what < 6)
         bind_sets(layout, little_choice);
      else if (what < 7)
         failed |= push_descriptors(layout);
      else
         draw_or_dispatch(pick(3) == 0);
      check_bound(0);
      check_bound(1);
   }
   check_everything();
   CHECK(host.EndCommandBuffer(command_buffer) == (failed ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_SUCCESS));
   begin_commands();
   for (uint32_t i = 0; i < BIND_LAYOUTS; i++)
      host.DestroyPipelineLayout(host.device, made[i].handle, NULL);
}

/* What an application can attach to a set, which goes away with it */
static void
op_attach(void)
{
   struct set *set = random_set();
   if (!set)
      return;
   if (use_names) {
      NVK_HOST_VK(vk.SetDebugUtilsObjectNameEXT(host.device, &(VkDebugUtilsObjectNameInfoEXT) {
         .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
         .objectType = VK_OBJECT_TYPE_DESCRIPTOR_SET,
         .objectHandle = (uint64_t)set->handle,
         .pObjectName = "a set",
      }));
   }
   if (private_slot) {
      set->private_data = 1 + pick(UINT32_MAX);
      NVK_HOST_VK(vk.SetPrivateData(host.device, VK_OBJECT_TYPE_DESCRIPTOR_SET, (uint64_t)set->handle, private_slot,
                                    set->private_data));
      set = random_set();
      uint64_t data;
      vk.GetPrivateData(host.device, VK_OBJECT_TYPE_DESCRIPTOR_SET, (uint64_t)set->handle, private_slot, &data);
      CHECK(data == set->private_data);
   }
}

static void
create_planar(struct planar *p, VkFormat format, uint32_t planes)
{
   p->planes = planes;
   NVK_HOST_VK(vk.CreateSamplerYcbcrConversion(host.device, &(VkSamplerYcbcrConversionCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
      .format = format,
      .ycbcrModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709,
      .ycbcrRange = VK_SAMPLER_YCBCR_RANGE_ITU_NARROW,
      .chromaFilter = VK_FILTER_LINEAR,
   }, NULL, &p->conversion));
   const VkSamplerYcbcrConversionInfo conversion = {
      .sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO,
      .conversion = p->conversion,
   };
   NVK_HOST_VK(host.CreateSampler(host.device, &(VkSamplerCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .pNext = &conversion,
      .magFilter = VK_FILTER_LINEAR,
      .minFilter = VK_FILTER_LINEAR,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
   }, NULL, &p->sampler));
   NVK_HOST_VK(host.CreateImage(host.device, &(VkImageCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = format,
      .extent = {64, 64, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
   }, NULL, &p->image));
   VkMemoryRequirements req;
   host.GetImageMemoryRequirements(host.device, p->image, &req);
   NVK_HOST_VK(host.AllocateMemory(host.device, &(VkMemoryAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = __builtin_ctz(req.memoryTypeBits),
   }, NULL, &p->memory));
   NVK_HOST_VK(host.BindImageMemory(host.device, p->image, p->memory, 0));
   NVK_HOST_VK(host.CreateImageView(host.device, &(VkImageViewCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .pNext = &conversion,
      .image = p->image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1},
   }, NULL, &p->view));
   CHECK(nvk_image_view_from_handle(p->view)->plane_count == planes);
}

static void
create_objects(void)
{
   static const VkDeviceSize sizes[BUFFERS] = {4096, 65536, 65536 + 512, 1u << 20};
   for (uint32_t i = 0; i < BUFFERS; i++)
      buffers[i] = nvk_host_buffer_create(&host, sizes[i]);
   for (uint32_t i = 0; i < IMAGES; i++) {
      images[i] = nvk_host_image_create(&host, VK_FORMAT_R8G8B8A8_UNORM, 32, 32, VK_SAMPLE_COUNT_1_BIT,
                                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                                        VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
   }
   for (uint32_t i = 0; i < SAMPLERS; i++) {
      NVK_HOST_VK(host.CreateSampler(host.device, &(VkSamplerCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
         .mipLodBias = i,
      }, NULL, &samplers[i]));
   }
   NVK_HOST_VK(host.CreateBuffer(host.device, &(VkBufferCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = 65536,
      .usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT,
   }, NULL, &texel_buffer));
   VkMemoryRequirements req;
   host.GetBufferMemoryRequirements(host.device, texel_buffer, &req);
   NVK_HOST_VK(host.AllocateMemory(host.device, &(VkMemoryAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = host.host_type,
   }, NULL, &texel_memory));
   NVK_HOST_VK(host.BindBufferMemory(host.device, texel_buffer, texel_memory, 0));
   for (uint32_t i = 0; i < TEXELS; i++) {
      NVK_HOST_VK(vk.CreateBufferView(host.device, &(VkBufferViewCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
         .buffer = texel_buffer,
         .format = VK_FORMAT_R32G32B32A32_SFLOAT,
         .offset = 1024 * i,
         .range = 4096,
      }, NULL, &texels[i]));
   }
   create_planar(&planar[0], VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, 2);
   create_planar(&planar[1], VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM, 3);
   command_pool = nvk_host_command_pool(&host);
   command_buffer = nvk_host_command_buffer(&host, command_pool);
   NVK_HOST_VK(host.AllocateCommandBuffers(host.device, &(VkCommandBufferAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = command_pool,
      .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY,
      .commandBufferCount = 1,
   }, &secondary));
   NVK_HOST_VK(host.BeginCommandBuffer(secondary, &(VkCommandBufferBeginInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT,
      .pInheritanceInfo = &(VkCommandBufferInheritanceInfo) {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
      },
   }));
   NVK_HOST_VK(host.EndCommandBuffer(secondary));
}

static void
destroy_objects(void)
{
   host.DestroyCommandPool(host.device, command_pool, NULL);
   for (uint32_t i = 0; i < PLANAR; i++) {
      host.DestroyImageView(host.device, planar[i].view, NULL);
      host.DestroyImage(host.device, planar[i].image, NULL);
      host.FreeMemory(host.device, planar[i].memory, NULL);
      host.DestroySampler(host.device, planar[i].sampler, NULL);
      vk.DestroySamplerYcbcrConversion(host.device, planar[i].conversion, NULL);
   }
   for (uint32_t i = 0; i < TEXELS; i++)
      vk.DestroyBufferView(host.device, texels[i], NULL);
   host.DestroyBuffer(host.device, texel_buffer, NULL);
   host.FreeMemory(host.device, texel_memory, NULL);
   for (uint32_t i = 0; i < SAMPLERS; i++)
      host.DestroySampler(host.device, samplers[i], NULL);
   for (uint32_t i = 0; i < IMAGES; i++)
      nvk_host_image_finish(&host, &images[i]);
   for (uint32_t i = 0; i < BUFFERS; i++)
      nvk_host_buffer_finish(&host, &buffers[i]);
}

static void
run_seed(uint32_t operations)
{
   operation_name = "layouts";
   for (uint32_t i = 0; i < LAYOUTS; i++) {
      const uint32_t other = pick(i + 1);
      if (i && other < i && pick(2)) {
         /* The same once more, in half of the cases with other samplers */
         layouts[i] = layouts[other];
         const bool changes = pick(2);
         for (uint32_t b = 0; b < layouts[i].binding_count; b++) {
            struct binding *binding = &layouts[i].bindings[b];
            const bool samples = binding->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                                 (binding->type == VK_DESCRIPTOR_TYPE_SAMPLER && is_push(&layouts[i]));
            if (!changes || !samples || binding->planar >= 0)
               continue;
            binding->immutable = pick(2);
            for (uint32_t s = 0; s < ARRAY_SIZE(binding->samplers); s++)
               binding->samplers[s] = samplers[pick(SAMPLERS)];
         }
         finish_layout(&layouts[i], layouts[other].like);
      } else {
         random_layout(&layouts[i], i % 4 == 3);
         finish_layout(&layouts[i], i);
      }
   }

   /* Without any of these the driver can drop sets without looking at them. */
   use_names = !pick(3);
   const bool use_private = !pick(3);
   if (use_private) {
      NVK_HOST_VK(vk.CreatePrivateDataSlot(host.device, &(VkPrivateDataSlotCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PRIVATE_DATA_SLOT_CREATE_INFO,
      }, NULL, &private_slot));
   }

   operation_name = "templates";
   for (uint32_t i = 0; i < TEMPLATES; i++)
      random_template(&templates[i]);
   operation_name = "pools";
   for (pool_count = 0; pool_count < POOLS; pool_count++)
      begin_pool(&pools[pool_count]);
   begin_commands();

   for (operation_number = 0; operation_number < operations; operation_number++) {
      const uint32_t what = pick(110);
      struct pool *pool = &pools[pick(POOLS)];
      if (what < 30) {
         operation_name = "update";
         op_update();
      } else if (what < 55) {
         operation_name = "template";
         op_template();
      } else if (what < 75) {
         operation_name = "push";
         op_push();
      } else if (what < 92) {
         operation_name = "allocate";
         op_allocate(pool);
      } else if (what < 96) {
         operation_name = "free";
         op_free(pool);
      } else if (what < 99) {
         operation_name = "attach";
         op_attach();
      } else if (what < 109) {
         operation_name = "bind";
         op_bind();
      } else {
         operation_name = "pool";
         end_pool(pool);
         begin_pool(pool);
      }
      check_everything();
   }

   operation_name = "end";
   NVK_HOST_VK(host.EndCommandBuffer(command_buffer));
   memset(pushed, 0, sizeof(pushed));
   /* Neither sets nor templates need the handles of their layouts. */
   for (uint32_t i = 0; i < LAYOUTS; i++) {
      host.DestroyPipelineLayout(host.device, layouts[i].pipeline_layout, NULL);
      host.DestroyDescriptorSetLayout(host.device, layouts[i].handle, NULL);
   }
   for (uint32_t i = 0; i < 40; i++) {
      op_update();
      op_template();
      check_everything();
   }
   for (uint32_t i = 0; i < TEMPLATES; i++)
      host.DestroyDescriptorUpdateTemplate(host.device, templates[i].handle, NULL);
   for (uint32_t i = 0; i < POOLS; i++)
      end_pool(&pools[i]);
   pool_count = 0;
   if (use_private)
      vk.DestroyPrivateDataSlot(host.device, private_slot, NULL);
   private_slot = VK_NULL_HANDLE;
}

/* Copy between different immutable samplers, including an update
 * spanning bindings. Each pair of consecutive bindings uses the same
 * immutable sampler array. The image comes from the source, while the
 * sampler always comes from the destination layout.
 */
static void
check_immutable_copy(void)
{
   const VkDescriptorType type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
   /* The starting bindings are live. Both immutable ranges span an
    * empty binding, and the input array need not be in binding order.
    */
   const unsigned slot[] = {0, 1, 3, 4, 6};
   VkDescriptorSetLayoutBinding bindings[ARRAY_SIZE(slot)];
   for (unsigned i = 0; i < ARRAY_SIZE(bindings); i++) {
      bindings[i] = (VkDescriptorSetLayoutBinding) {
         .binding = slot[i], .descriptorType = type, .descriptorCount = 2,
         .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
         .pImmutableSamplers = i == 0 ? NULL : &samplers[i < 3 ? 0 : 2],
      };
   }

   const VkDescriptorSetLayoutBinding order[] = {
      bindings[4], bindings[0], {.binding = 2, .descriptorType = type},
      bindings[3], bindings[2], {.binding = 5, .descriptorType = type}, bindings[1],
   };
   VkDescriptorSetLayout layout;
   NVK_HOST_VK(host.CreateDescriptorSetLayout(host.device, &(VkDescriptorSetLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = ARRAY_SIZE(order), .pBindings = order,
   }, NULL, &layout));
   VkDescriptorPool pool;
   NVK_HOST_VK(host.CreateDescriptorPool(host.device, &(VkDescriptorPoolCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1, .poolSizeCount = 1,
      .pPoolSizes = &(VkDescriptorPoolSize) {type, 2 * ARRAY_SIZE(bindings)},
   }, NULL, &pool));
   VkDescriptorSet set;
   NVK_HOST_VK(host.AllocateDescriptorSets(host.device, &(VkDescriptorSetAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &layout,
   }, &set));

   VkDescriptorImageInfo info[2];
   for (unsigned i = 0; i < 2; i++) {
      info[i] = (VkDescriptorImageInfo) {
         .sampler = samplers[4], .imageView = images[i].view,
         .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      };
   }
   VkWriteDescriptorSet write = {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = set, .descriptorCount = 2, .descriptorType = type, .pImageInfo = info,
   };
   VkCopyDescriptorSet copies[2] = {
      {
         .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, .descriptorCount = 2,
         .srcSet = set, .srcBinding = 0,
         .dstSet = set, .dstBinding = 1, .dstArrayElement = 1,
      }, {
         .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, .descriptorCount = 2,
         .srcSet = set, .srcBinding = 1, .srcArrayElement = 1,
         .dstSet = set, .dstBinding = 4, .dstArrayElement = 1,
      },
   };
   VK_FROM_HANDLE(nvk_descriptor_set, driver, set);
   for (unsigned pass = 0; pass < 2; pass++) {
      if (pass == 0) {
         host.UpdateDescriptorSets(host.device, 1, &write, 2, copies);
      } else {
         write.dstBinding = 1;
         write.dstArrayElement = 1;
         info[0].imageView = images[1].view;
         info[1].imageView = images[0].view;
         host.UpdateDescriptorSets(host.device, 1, &write, 1, &copies[1]);
      }
      for (unsigned b = 1; b < ARRAY_SIZE(bindings); b++) {
         const unsigned elem = b & 1;
         const struct nvk_descriptor_set_binding_layout *place = &driver->layout->binding[slot[b]];
         VK_FROM_HANDLE(nvk_image_view, view, info[1 - elem].imageView);
         VK_FROM_HANDLE(nvk_sampler, sampler, bindings[b].pImmutableSamplers[elem]);
         const uint32_t expected = view->planes[0].sampled_desc_index |
                                   (sampler->planes[0].desc_index << 20);
         uint32_t word;
         memcpy(&word, (const uint8_t *)driver->map + place->offset + elem * place->stride, sizeof(word));
         if (word != expected)
            FAIL("immutable copy pass %u binding %u: %#x instead of %#x", pass, slot[b], word, expected);
      }
   }
   host.DestroyDescriptorPool(host.device, pool, NULL);
   host.DestroyDescriptorSetLayout(host.device, layout, NULL);
}

int
main(int argc, char **argv)
{
   const uint32_t seeds = host_count(argc, argv, 1, 40);
   const uint32_t operations = host_count(argc, argv, 2, 2000);

   static const char *const instance_extensions[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
   nvk_host_init_instance(&host, vk_icdGetInstanceProcAddr, ARRAY_SIZE(instance_extensions), instance_extensions);
   host.extensions[host.extension_count++] = VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME;
   host.extensions[host.extension_count++] = VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME;
   host.allocator = &callbacks;

   /* Whether a device has seen names or private data never changes back, so
    * every seed gets a device of its own.
    */
   for (seed_number = 0; seed_number < seeds; seed_number++) {
      random_state = 0x9e3779b97f4a7c15ull * (seed_number + 1);
      operation_name = "device";
      NVK_HOST_VK(nvk_host_create_device(&host, &(VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT) {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT,
         .pNext = &(VkPhysicalDeviceDescriptorBufferFeaturesEXT) {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT,
         },
         .mutableDescriptorType = true,
      }));
#define X(name)                                                               \
      vk.name = (PFN_vk##name)host.GetDeviceProcAddr(host.device, "vk" #name); \
      NVK_HOST_CHECK(vk.name);
      CHECK_DEVICE_FUNCS(X)
#undef X
      create_objects();
      if (!seed_number)
         check_immutable_copy();
      const int64_t live = memory_live;
      run_seed(operations);
      const int64_t left = memory_live - live;
      destroy_objects();
      nvk_host_destroy_device(&host);
      if (memory_live)
         FAIL("%" PRId64 " allocations are left, %" PRId64 " before the command pool went", memory_live, left);
   }
   nvk_host_close_instance(&host);

   printf("PASS: %" PRIu64 " sets, %" PRIu64 " resets, %" PRIu64 " times a full pool and %" PRIu64
          " times no memory, %" PRIu64 " writes (%" PRIu64 " into several bindings), %" PRIu64 " copies, %" PRIu64
          " updates with templates (%" PRIu64 " of another layout), %" PRIu64 " pushes, %" PRIu64 " bytes flushed, %" PRIu64
          " binds, %" PRIu64 " draws and dispatches and %" PRIu64 " executed command buffers\n",
          counted.sets, counted.resets, counted.full, counted.out_of_memory, counted.writes, counted.run_over,
          counted.copies, counted.templates, counted.foreign, counted.pushes, counted.flushed, counted.binds,
          counted.draws, counted.executed);
   return 0;
}
