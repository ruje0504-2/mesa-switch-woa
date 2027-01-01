/* SPDX-License-Identifier: MIT
 *
 * Read-only access to the few NVK internals a stream check needs: where a
 * compiled shader expects to find each uniform buffer.
 */
#ifndef NVK_PROBE_H
#define NVK_PROBE_H

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A dispatch gets its constant buffers from its description in memory.  The
 * stream model keeps them as if they were a group behind those for draws. */
#define NVK_PROBE_COMPUTE_GROUP 5

struct nvk_probe_shader {
   const void *shader;
   uint32_t group;     /* constant-buffer group of its stage */
   uint32_t program;   /* offset programmed into SET_PIPELINE_PROGRAM */
   uint32_t registers; /* which each thread needs */
   uint32_t bindings;  /* hardware constant-buffer slots in use */
};

struct nvk_probe_shader nvk_probe_shader_object(VkShaderEXT handle);
VkShaderEXT nvk_probe_shader_handle(const struct nvk_probe_shader *shader);
/* What a command buffer being recorded would draw or dispatch with.  Used to
 * find the shaders inside pipelines. */
struct nvk_probe_shader nvk_probe_bound_shader(VkCommandBuffer cmd, VkShaderStageFlagBits stage);

/* The one which vkCmdCopyQueryPoolResults runs, once it has been used. */
bool nvk_probe_query_copy_shader(VkDevice device, struct nvk_probe_shader *shader);

/* What has been recorded into a command buffer, in the pieces in which the
 * driver submits it. */
struct nvk_probe_push {
   const uint32_t *words; /* NULL for the arguments of an indirect call */
   uint64_t address;      /* of the arguments */
   uint32_t bytes;
   bool incomplete;       /* arguments follow */
   bool has_header;       /* submit may write before words */
};
/* Returns how many there are, and fills in as many as fit. */
uint32_t nvk_probe_pushes(VkCommandBuffer cmd, struct nvk_probe_push *pushes, uint32_t max);

/* NAK's listing, NULL unless the shader was created with
 * VK_SHADER_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_MESA. */
const char *nvk_probe_shader_asm(const struct nvk_probe_shader *shader);
/* The code itself, which another compiler may have made */
const uint64_t *nvk_probe_shader_code(const struct nvk_probe_shader *shader, uint32_t *bytes);
/* Does the driver know that the shader reads these bytes of the root table?
 * True as well if the driver always keeps them current. */
bool nvk_probe_root_read_known(const struct nvk_probe_shader *shader, uint32_t offset, uint32_t bytes);

struct nvk_probe_binding {
   VkDescriptorType type;
   uint32_t offset, stride, count;
};
/* Returns how many bindings a set of the layout has, and fills in as many as
 * fit. */
uint32_t nvk_probe_layout_bindings(VkPipelineLayout layout, uint32_t set, struct nvk_probe_binding *bindings,
                                   uint32_t max);

/* Offset of a binding's descriptor within its set's memory. */
uint32_t nvk_probe_binding_offset(VkDescriptorSetLayout layout, uint32_t binding, uint32_t index);
/* Index among the set's dynamic buffers, or -1. */
int nvk_probe_binding_dynamic(VkDescriptorSetLayout layout, uint32_t binding, uint32_t index);

/* Hardware slot which holds the whole buffer for this binding, or -1 when
 * the shader loads the descriptor and reads the buffer through memory. */
int nvk_probe_ubo_slot(const struct nvk_probe_shader *shader, uint32_t set,
                       uint32_t desc_offset, int dynamic_index);
/* Hardware slot which holds the memory of a descriptor set, or -1. */
int nvk_probe_set_slot(const struct nvk_probe_shader *shader, uint32_t set);
/* Hardware slot of the shader's own constant data and where that lies, or -1. */
int nvk_probe_data_slot(const struct nvk_probe_shader *shader, uint64_t *address);

/* Two scratch registers for the high and the low half of the address which the
 * macros put in place of empty vertex and index buffers. */
uint32_t nvk_probe_empty_buffer_register(void);

/* Does this macro remember in scratch registers what the hardware holds? Then
 * its registers and constants stay known from one command buffer to the next. */
bool nvk_probe_macro_keeps_state(uint32_t macro);

/* Where a bound buffer or the first plane of a bound image lies. */
uint64_t nvk_probe_buffer_address(VkBuffer buffer);
uint64_t nvk_probe_image_address(VkImage image);
/* There, which is less than the memory it needs if that holds other data. */
uint64_t nvk_probe_image_bytes(VkImage image);
/* What the copy engine has to know about a level, in elements as they lie in
 * memory.  Blocks are the word of SET_DST_BLOCK_SIZE. */
struct nvk_probe_level {
   uint32_t level, layer;
   uint64_t offset;      /* from the beginning of the layer to the address */
   uint32_t row_stride;  /* in bytes */
   uint32_t height, depth, element_bytes;
   uint32_t blocks;
   bool linear;
};
/* Which one of the image is at this address? */
bool nvk_probe_image_level(VkImage image, uint64_t address, struct nvk_probe_level *level);
/* The descriptor which lets shaders write to an image */
uint32_t nvk_probe_storage_image(VkImageView view);

/* Byte offsets inside the root table bound to slot 0. */
uint32_t nvk_probe_root_set(uint32_t set);
uint32_t nvk_probe_root_dynamic_start(uint32_t set);
uint32_t nvk_probe_root_dynamic_buffer(uint32_t component, uint32_t index);
uint32_t nvk_probe_root_push(void);
/* Written by the driver's draw macros. */
uint32_t nvk_probe_root_base_vertex(void);
uint32_t nvk_probe_root_base_instance(void);
uint32_t nvk_probe_root_view_index(void);
/* Three words each, what a dispatch starts with and how large it is. */
uint32_t nvk_probe_root_base_group(void);
uint32_t nvk_probe_root_group_count(void);
uint32_t nvk_probe_root_size(void);
/* How far a read with a dynamic index can get which starts at this offset:
 * to the end of what the driver keeps for draws or of an array. */
uint32_t nvk_probe_root_part_end(uint32_t offset);

#ifdef __cplusplus
}
#endif
#endif
