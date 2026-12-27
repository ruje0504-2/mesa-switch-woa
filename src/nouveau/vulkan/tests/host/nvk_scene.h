/* SPDX-License-Identifier: MIT
 *
 * Objects shared by the recording benchmark and the stream checks.
 */
#ifndef NVK_SCENE_H
#define NVK_SCENE_H

#include "nvk_host.h"

enum scene_ubo_mode {
   SCENE_UBO_SET,       /* ordinary descriptor sets (DXVK, native Vulkan) */
   SCENE_UBO_DYNAMIC,   /* dynamic offsets */
   SCENE_UBO_PUSH,      /* push descriptors */
   SCENE_UBO_VULKAN_MODES,
   /* The private interface for tgd3d.  Only if the driver has it. */
   SCENE_UBO_DIRECT = SCENE_UBO_VULKAN_MODES,
   SCENE_UBO_MODES,
};

enum {
   SCENE_UBOS = 3, SCENE_TEXTURES = 8, SCENE_SETS = 256, SCENE_STEP = 1024,
   SCENE_RESET_SETS = 16,
   /* Bindings of the handle set: two samplers, then their images */
   SCENE_HANDLES = 4,
   /* Bindings of the shader which needs more than the hardware has slots */
   SCENE_MANY_UBOS = 18,
};

/* Vertex and fragment shaders */
enum scene_program {
   SCENE_BASIC,
   SCENE_CONSTANTS,  /* with push constants */
   SCENE_MATERIAL,   /* reads other uniform buffers most */
   SCENE_PROGRAMS,
};

enum scene_pipeline {
   SCENE_PIPELINE_BASIC,
   SCENE_PIPELINE_BLENDED,  /* SCENE_CONSTANTS, and other state */
   SCENE_PIPELINE_MATERIAL, /* only has other shaders than the first */
   SCENE_PIPELINE_FRAGMENT, /* only has another fragment shader */
   SCENE_PIPELINES,
};

struct scene_layout {
   VkDescriptorSetLayout ubo, texture;
   VkPipelineLayout pipeline;
   VkShaderEXT shaders[SCENE_PROGRAMS][2];
   VkPipeline pipelines[SCENE_PIPELINES];
};

struct scene_many {
   VkDescriptorSetLayout ubo;
   VkPipelineLayout pipeline;
   VkShaderEXT shaders[2];
};

struct scene {
   struct nvk_host *host;
   unsigned modes; /* how many of the layouts exist */
   struct scene_layout layouts[SCENE_UBO_MODES];
   struct scene_many many[2]; /* ordinary set, push descriptors */
   VkDescriptorSet many_set;
   VkDescriptorSetLayout compute_set;
   VkPipelineLayout compute_layout;
   VkPipeline compute[2]; /* the second one reads push constants */

   struct nvk_host_buffer constants; /* SCENE_STEP-spaced uniform data */
   struct nvk_host_buffer geometry;
   struct nvk_host_buffer storage;
   struct nvk_host_image color[2], depth;
   struct nvk_host_image textures[SCENE_TEXTURES];
   VkSampler samplers[2];

   VkDescriptorPool pool;
   VkDescriptorPool free_pool; /* every other uniform buffer set, can be freed */
   VkDescriptorPool reset_pool; /* the first SCENE_RESET_SETS */
   VkDescriptorUpdateTemplate ubo_template; /* SCENE_UBOS buffer infos */
   VkDescriptorSet ubo_sets[SCENE_SETS];
   VkDescriptorSet dynamic_set;
   VkDescriptorSet texture_sets[SCENE_TEXTURES];
   VkDescriptorSet compute_sets[2];

   VkCommandPool commands;
};

void scene_create(struct scene *scene, struct nvk_host *host, const char *shader_dir);
/* Only the buffers, the pools and what a dispatch needs, which takes a single
 * shader. The rest stays zero. */
void scene_create_compute(struct scene *scene, struct nvk_host *host, const char *shader_dir);
void scene_destroy(struct scene *scene);

/* Complete dynamic state for shader objects, or the subset pipelines leave
 * dynamic.  Matches what a D3D frontend emits for a new command buffer. */
void scene_default_state(struct scene *scene, VkCommandBuffer cmd);
void scene_begin_rendering(struct scene *scene, VkCommandBuffer cmd, unsigned target);
void scene_bind(struct scene *scene, VkCommandBuffer cmd, enum scene_ubo_mode mode);

VkDescriptorPool scene_ubo_set_pool(struct scene *scene, unsigned set);
void scene_allocate_ubo_set(struct scene *scene, unsigned set);

/* What handles SCENE_UBO_DIRECT has to set for scene->texture_sets[i] */
void scene_handles(struct scene *scene, unsigned i, uint32_t handles[SCENE_HANDLES]);

#endif
