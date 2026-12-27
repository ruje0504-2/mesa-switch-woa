/* SPDX-License-Identifier: MIT */
#include "nvk_scene.h"

#include <string.h>

static void *
read_file(const char *dir, const char *name, size_t *size)
{
   char path[1024];
   snprintf(path, sizeof(path), "%s/%s.spv", dir, name);
   FILE *f = fopen(path, "rb");
   if (!f) {
      fprintf(stderr, "cannot open %s\n", path);
      abort();
   }
   fseek(f, 0, SEEK_END);
   *size = ftell(f);
   rewind(f);
   void *data = malloc(*size);
   NVK_HOST_CHECK(data && fread(data, 1, *size, f) == *size);
   fclose(f);
   return data;
}

static VkShaderModule
module(struct nvk_host *host, const void *code, size_t size)
{
   VkShaderModule handle;
   NVK_HOST_VK(host->CreateShaderModule(host->device, &(VkShaderModuleCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = size,
      .pCode = code,
   }, NULL, &handle));
   return handle;
}

static VkPipeline
graphics_pipeline(struct scene *s, const struct scene_layout *layout, bool blended,
                  VkShaderModule vertex, VkShaderModule fragment)
{
   struct nvk_host *host = s->host;
   const VkPipelineShaderStageCreateInfo stages[2] = {
      {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vertex,
         .pName = "main",
      }, {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
         .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = fragment,
         .pName = "main",
      },
   };
   const VkVertexInputBindingDescription binding = {0, 32, VK_VERTEX_INPUT_RATE_VERTEX};
   const VkVertexInputAttributeDescription attributes[2] = {
      {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
      {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16},
   };
   const VkDynamicState dynamic[] = {
      VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT,
      VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
      VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
   };
   const VkPipelineColorBlendAttachmentState blend = {
      .blendEnable = blended,
      .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
      .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
      .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
      .colorWriteMask = 0xf,
   };
   VkPipeline pipeline;
   NVK_HOST_VK(host->CreateGraphicsPipelines(host->device, VK_NULL_HANDLE, 1, &(VkGraphicsPipelineCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .pNext = &(VkPipelineRenderingCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
         .colorAttachmentCount = 1,
         .pColorAttachmentFormats = &s->color[0].format,
         .depthAttachmentFormat = s->depth.format,
      },
      .stageCount = 2,
      .pStages = stages,
      .pVertexInputState = &(VkPipelineVertexInputStateCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
         .vertexBindingDescriptionCount = 1,
         .pVertexBindingDescriptions = &binding,
         .vertexAttributeDescriptionCount = 2,
         .pVertexAttributeDescriptions = attributes,
      },
      .pInputAssemblyState = &(VkPipelineInputAssemblyStateCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
         .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
      },
      .pViewportState = &(VkPipelineViewportStateCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      },
      .pRasterizationState = &(VkPipelineRasterizationStateCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
         .polygonMode = VK_POLYGON_MODE_FILL,
         .cullMode = blended ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT,
         .frontFace = VK_FRONT_FACE_CLOCKWISE,
         .lineWidth = 1.0f,
      },
      .pMultisampleState = &(VkPipelineMultisampleStateCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
      },
      .pDepthStencilState = &(VkPipelineDepthStencilStateCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
         .depthTestEnable = VK_TRUE,
         .depthWriteEnable = !blended,
         .depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL,
      },
      .pColorBlendState = &(VkPipelineColorBlendStateCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
         .attachmentCount = 1,
         .pAttachments = &blend,
      },
      .pDynamicState = &(VkPipelineDynamicStateCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
         .dynamicStateCount = sizeof(dynamic) / sizeof(dynamic[0]),
         .pDynamicStates = dynamic,
      },
      .layout = layout->pipeline,
   }, NULL, &pipeline));
   return pipeline;
}

struct program_code {
   void *code[2];
   size_t size[2];
   VkShaderModule modules[2];
};

/* SCENE_UBO_DIRECT has samplers and images in bindings of their own. */
static void
load_programs(struct nvk_host *host, const char *dir, bool separate, struct program_code programs[SCENE_PROGRAMS])
{
   static const char *const names[SCENE_PROGRAMS][3] = {
      [SCENE_BASIC] = {"scene.vert", "scene.frag", "scene_separate.frag"},
      [SCENE_CONSTANTS] = {"scene_pc.vert", "scene.frag", "scene_separate.frag"},
      [SCENE_MATERIAL] = {"scene_material.vert", "scene_frame.frag", "scene_frame_separate.frag"},
   };
   for (unsigned p = 0; p < SCENE_PROGRAMS; p++) {
      for (unsigned i = 0; i < 2; i++) {
         programs[p].code[i] = read_file(dir, names[p][i + (i && separate)], &programs[p].size[i]);
         programs[p].modules[i] = module(host, programs[p].code[i], programs[p].size[i]);
      }
   }
}

static void
free_programs(struct nvk_host *host, struct program_code programs[SCENE_PROGRAMS])
{
   for (unsigned p = 0; p < SCENE_PROGRAMS; p++) {
      for (unsigned i = 0; i < 2; i++) {
         host->DestroyShaderModule(host->device, programs[p].modules[i], NULL);
         free(programs[p].code[i]);
      }
   }
}

static void
create_layout(struct scene *s, enum scene_ubo_mode mode, const struct program_code programs[SCENE_PROGRAMS])
{
   struct nvk_host *host = s->host;
   struct scene_layout *layout = &s->layouts[mode];
   const bool push = mode == SCENE_UBO_PUSH || mode == SCENE_UBO_DIRECT;
   VkDescriptorSetLayoutBinding bindings[SCENE_UBOS];
   for (uint32_t i = 0; i < SCENE_UBOS; i++) {
      bindings[i] = (VkDescriptorSetLayoutBinding) {
         .binding = i,
         .descriptorType = mode == SCENE_UBO_DYNAMIC ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC :
                                                       VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS,
      };
   }
   NVK_HOST_VK(host->CreateDescriptorSetLayout(host->device, &(VkDescriptorSetLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = push ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
      .bindingCount = SCENE_UBOS,
      .pBindings = bindings,
   }, NULL, &layout->ubo));

   if (mode == SCENE_UBO_DIRECT) {
#ifdef NVK_TGD3D_BINDING_VERSION
      const VkDescriptorSetLayoutBinding handles[SCENE_HANDLES] = {
         {0, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
         {1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
         {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
         {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
      };
      NVK_HOST_VK(host->CreateDescriptorSetLayout(host->device, &(VkDescriptorSetLayoutCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .pNext = &(struct nvk_tgd3d_handle_set_info) {
            .sType = VK_STRUCTURE_TYPE_NVK_TGD3D_HANDLE_SET_INFO_MESA,
         },
         .bindingCount = SCENE_HANDLES,
         .pBindings = handles,
      }, NULL, &layout->texture));
#endif
   } else {
      const VkDescriptorSetLayoutBinding textures[2] = {
         {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
         {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
      };
      NVK_HOST_VK(host->CreateDescriptorSetLayout(host->device, &(VkDescriptorSetLayoutCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .bindingCount = 2,
         .pBindings = textures,
      }, NULL, &layout->texture));
   }

   const VkDescriptorSetLayout sets[2] = {layout->ubo, layout->texture};
   const VkPushConstantRange range = {VK_SHADER_STAGE_VERTEX_BIT, 0, 64};
   NVK_HOST_VK(host->CreatePipelineLayout(host->device, &(VkPipelineLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 2,
      .pSetLayouts = sets,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &range,
   }, NULL, &layout->pipeline));

   for (unsigned p = 0; p < SCENE_PROGRAMS; p++) {
      for (unsigned i = 0; i < 2; i++) {
         NVK_HOST_VK(host->CreateShadersEXT(host->device, 1, &(VkShaderCreateInfoEXT) {
            .sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
            .flags = VK_SHADER_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_MESA,
            .stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT,
            .nextStage = i ? 0 : VK_SHADER_STAGE_FRAGMENT_BIT,
            .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
            .codeSize = programs[p].size[i],
            .pCode = programs[p].code[i],
            .pName = "main",
            .setLayoutCount = 2,
            .pSetLayouts = sets,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
         }, NULL, &layout->shaders[p][i]));
      }
   }
   const VkShaderModule *basic = programs[SCENE_BASIC].modules;
   const VkShaderModule *constants = programs[SCENE_CONSTANTS].modules;
   const VkShaderModule *material = programs[SCENE_MATERIAL].modules;
   layout->pipelines[SCENE_PIPELINE_BASIC] = graphics_pipeline(s, layout, false, basic[0], basic[1]);
   layout->pipelines[SCENE_PIPELINE_BLENDED] = graphics_pipeline(s, layout, true, constants[0], constants[1]);
   layout->pipelines[SCENE_PIPELINE_MATERIAL] = graphics_pipeline(s, layout, false, material[0], material[1]);
   layout->pipelines[SCENE_PIPELINE_FRAGMENT] = graphics_pipeline(s, layout, false, basic[0], material[1]);
}

static void
create_many(struct scene *s, struct scene_many *many, bool push, void *const code[2], const size_t size[2])
{
   struct nvk_host *host = s->host;
   VkDescriptorSetLayoutBinding bindings[SCENE_MANY_UBOS];
   for (uint32_t i = 0; i < SCENE_MANY_UBOS; i++) {
      bindings[i] = (VkDescriptorSetLayoutBinding) {
         i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, NULL,
      };
   }
   NVK_HOST_VK(host->CreateDescriptorSetLayout(host->device, &(VkDescriptorSetLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = push ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0,
      .bindingCount = SCENE_MANY_UBOS,
      .pBindings = bindings,
   }, NULL, &many->ubo));
   NVK_HOST_VK(host->CreatePipelineLayout(host->device, &(VkPipelineLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &many->ubo,
   }, NULL, &many->pipeline));
   for (unsigned i = 0; i < 2; i++) {
      NVK_HOST_VK(host->CreateShadersEXT(host->device, 1, &(VkShaderCreateInfoEXT) {
         .sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT,
         .flags = VK_SHADER_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_MESA,
         .stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT,
         .nextStage = i ? 0 : VK_SHADER_STAGE_FRAGMENT_BIT,
         .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT,
         .codeSize = size[i],
         .pCode = code[i],
         .pName = "main",
         .setLayoutCount = 1,
         .pSetLayouts = &many->ubo,
      }, NULL, &many->shaders[i]));
   }
}

VkDescriptorPool
scene_ubo_set_pool(struct scene *s, unsigned set)
{
   return set < SCENE_RESET_SETS ? s->reset_pool : set & 1 ? s->free_pool : s->pool;
}

void
scene_allocate_ubo_set(struct scene *s, unsigned set)
{
   NVK_HOST_VK(s->host->AllocateDescriptorSets(s->host->device, &(VkDescriptorSetAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = scene_ubo_set_pool(s, set),
      .descriptorSetCount = 1,
      .pSetLayouts = &s->layouts[SCENE_UBO_SET].ubo,
   }, &s->ubo_sets[set]));
}

void
scene_handles(struct scene *s, unsigned i, uint32_t handles[SCENE_HANDLES])
{
#ifdef NVK_TGD3D_BINDING_VERSION
   const struct nvk_tgd3d_binding_api *api = &s->host->binding;
   handles[0] = api->get_sampler_handle(s->samplers[i & 1]);
   handles[1] = api->get_sampler_handle(s->samplers[0]);
   handles[2] = api->get_image_handle(s->textures[i].view);
   handles[3] = api->get_image_handle(s->textures[(i + 1) % SCENE_TEXTURES].view);
#endif
}

void
scene_create_compute(struct scene *s, struct nvk_host *host, const char *shader_dir)
{
   memset(s, 0, sizeof(*s));
   s->host = host;

   s->constants = nvk_host_buffer_create(host, (SCENE_SETS + 8) * SCENE_STEP);
   s->geometry = nvk_host_buffer_create(host, 1 << 20);
   s->storage = nvk_host_buffer_create(host, 1 << 16);

   const VkDescriptorSetLayoutBinding compute_bindings[2] = {
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
   };
   NVK_HOST_VK(host->CreateDescriptorSetLayout(host->device, &(VkDescriptorSetLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 2,
      .pBindings = compute_bindings,
   }, NULL, &s->compute_set));
   NVK_HOST_VK(host->CreatePipelineLayout(host->device, &(VkPipelineLayoutCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1,
      .pSetLayouts = &s->compute_set,
      .pushConstantRangeCount = 1,
      .pPushConstantRanges = &(VkPushConstantRange) {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16},
   }, NULL, &s->compute_layout));
   for (unsigned i = 0; i < 2; i++) {
      size_t size;
      void *code = read_file(shader_dir, i ? "work_push.comp" : "work.comp", &size);
      VkShaderModule compute = module(host, code, size);
      free(code);
      NVK_HOST_VK(host->CreateComputePipelines(host->device, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
         .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = compute,
            .pName = "main",
         },
         .layout = s->compute_layout,
      }, NULL, &s->compute[i]));
      host->DestroyShaderModule(host->device, compute, NULL);
   }

   const VkDescriptorPoolSize sizes[] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4 * SCENE_SETS},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 8},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4 * SCENE_TEXTURES},
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8},
   };
   VkDescriptorPool *const pools[3] = {&s->pool, &s->free_pool, &s->reset_pool};
   for (unsigned i = 0; i < 3; i++) {
      NVK_HOST_VK(host->CreateDescriptorPool(host->device, &(VkDescriptorPoolCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
         .flags = i == 1 ? VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT : 0,
         .maxSets = SCENE_SETS + SCENE_TEXTURES + 8,
         .poolSizeCount = sizeof(sizes) / sizeof(sizes[0]),
         .pPoolSizes = sizes,
      }, NULL, pools[i]));
   }

   for (unsigned i = 0; i < 2; i++) {
      NVK_HOST_VK(host->AllocateDescriptorSets(host->device, &(VkDescriptorSetAllocateInfo) {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
         .descriptorPool = s->pool,
         .descriptorSetCount = 1,
         .pSetLayouts = &s->compute_set,
      }, &s->compute_sets[i]));
      const VkDescriptorBufferInfo infos[2] = {
         {s->constants.handle, i * SCENE_STEP, SCENE_STEP}, {s->storage.handle, i * 8192, 8192},
      };
      const VkWriteDescriptorSet writes[2] = {
         {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->compute_sets[i], .dstBinding = 0,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &infos[0],
         }, {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->compute_sets[i], .dstBinding = 1,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[1],
         },
      };
      host->UpdateDescriptorSets(host->device, 2, writes, 0, NULL);
   }
   s->commands = nvk_host_command_pool(host);
}

void
scene_create(struct scene *s, struct nvk_host *host, const char *shader_dir)
{
   scene_create_compute(s, host, shader_dir);

   struct program_code programs[SCENE_PROGRAMS];
   load_programs(host, shader_dir, false, programs);

   for (unsigned i = 0; i < 2; i++) {
      s->color[i] = nvk_host_image_create(host, VK_FORMAT_B8G8R8A8_UNORM, 1280, 720, VK_SAMPLE_COUNT_1_BIT,
                                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
   }
   s->depth = nvk_host_image_create(host, VK_FORMAT_D24_UNORM_S8_UINT, 1280, 720, VK_SAMPLE_COUNT_1_BIT,
                                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
   for (unsigned i = 0; i < SCENE_TEXTURES; i++) {
      s->textures[i] = nvk_host_image_create(host, VK_FORMAT_R8G8B8A8_UNORM, 64, 64, VK_SAMPLE_COUNT_1_BIT,
                                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   }
   for (unsigned i = 0; i < 2; i++) {
      NVK_HOST_VK(host->CreateSampler(host->device, &(VkSamplerCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
         .magFilter = i ? VK_FILTER_NEAREST : VK_FILTER_LINEAR,
         .minFilter = VK_FILTER_LINEAR,
         .mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
         .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
         .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
         .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
         .maxLod = 16.0f,
      }, NULL, &s->samplers[i]));
   }

   s->modes = SCENE_UBO_VULKAN_MODES;
   for (unsigned mode = 0; mode < SCENE_UBO_VULKAN_MODES; mode++)
      create_layout(s, mode, programs);
#ifdef NVK_TGD3D_BINDING_VERSION
   if (host->binding.owner) {
      struct program_code direct[SCENE_PROGRAMS];
      load_programs(host, shader_dir, true, direct);
      create_layout(s, SCENE_UBO_DIRECT, direct);
      free_programs(host, direct);
      s->modes = SCENE_UBO_MODES;
   }
#endif
   size_t many_size;
   void *many = read_file(shader_dir, "many.frag", &many_size);
   for (unsigned i = 0; i < 2; i++)
      create_many(s, &s->many[i], i, (void *[2]) {programs[SCENE_BASIC].code[0], many},
                  (const size_t[2]) {programs[SCENE_BASIC].size[0], many_size});
   free(many);
   free_programs(host, programs);

   VkDescriptorUpdateTemplateEntry entries[SCENE_UBOS];
   for (unsigned b = 0; b < SCENE_UBOS; b++) {
      entries[b] = (VkDescriptorUpdateTemplateEntry) {
         .dstBinding = b,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .offset = b * sizeof(VkDescriptorBufferInfo),
         .stride = sizeof(VkDescriptorBufferInfo),
      };
   }
   NVK_HOST_VK(host->CreateDescriptorUpdateTemplate(host->device, &(VkDescriptorUpdateTemplateCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
      .descriptorUpdateEntryCount = SCENE_UBOS,
      .pDescriptorUpdateEntries = entries,
      .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
      .descriptorSetLayout = s->layouts[SCENE_UBO_SET].ubo,
   }, NULL, &s->ubo_template));

   for (unsigned i = 0; i < SCENE_SETS + 1; i++) {
      const bool dynamic = i == SCENE_SETS;
      VkDescriptorSet *set = dynamic ? &s->dynamic_set : &s->ubo_sets[i];
      if (dynamic) {
         NVK_HOST_VK(host->AllocateDescriptorSets(host->device, &(VkDescriptorSetAllocateInfo) {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = s->pool,
            .descriptorSetCount = 1,
            .pSetLayouts = &s->layouts[SCENE_UBO_DYNAMIC].ubo,
         }, set));
      } else {
         scene_allocate_ubo_set(s, i);
      }
      VkDescriptorBufferInfo infos[SCENE_UBOS];
      VkWriteDescriptorSet writes[SCENE_UBOS];
      for (unsigned b = 0; b < SCENE_UBOS; b++) {
         infos[b] = (VkDescriptorBufferInfo) {s->constants.handle, dynamic ? 0 : (i + b) * SCENE_STEP, SCENE_STEP};
         writes[b] = (VkWriteDescriptorSet) {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = *set,
            .dstBinding = b,
            .descriptorCount = 1,
            .descriptorType = dynamic ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC :
                                        VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .pBufferInfo = &infos[b],
         };
      }
      host->UpdateDescriptorSets(host->device, SCENE_UBOS, writes, 0, NULL);
   }
   NVK_HOST_VK(host->AllocateDescriptorSets(host->device, &(VkDescriptorSetAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = s->pool,
      .descriptorSetCount = 1,
      .pSetLayouts = &s->many[0].ubo,
   }, &s->many_set));
   for (unsigned i = 0; i < SCENE_TEXTURES; i++) {
      NVK_HOST_VK(host->AllocateDescriptorSets(host->device, &(VkDescriptorSetAllocateInfo) {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
         .descriptorPool = s->pool,
         .descriptorSetCount = 1,
         .pSetLayouts = &s->layouts[0].texture,
      }, &s->texture_sets[i]));
      const VkDescriptorImageInfo infos[2] = {
         {s->samplers[i & 1], s->textures[i].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
         {s->samplers[0], s->textures[(i + 1) % SCENE_TEXTURES].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      };
      host->UpdateDescriptorSets(host->device, 1, &(VkWriteDescriptorSet) {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = s->texture_sets[i],
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .pImageInfo = &infos[0],
      }, 0, NULL);
      host->UpdateDescriptorSets(host->device, 1, &(VkWriteDescriptorSet) {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = s->texture_sets[i],
         .dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .pImageInfo = &infos[1],
      }, 0, NULL);
   }
}

void
scene_destroy(struct scene *s)
{
   struct nvk_host *host = s->host;
   host->DeviceWaitIdle(host->device); /* unless the device is lost */
   host->DestroyCommandPool(host->device, s->commands, NULL);
   host->DestroyDescriptorPool(host->device, s->pool, NULL);
   host->DestroyDescriptorPool(host->device, s->free_pool, NULL);
   host->DestroyDescriptorPool(host->device, s->reset_pool, NULL);
   host->DestroyDescriptorUpdateTemplate(host->device, s->ubo_template, NULL);
   for (unsigned i = 0; i < 2; i++)
      host->DestroyPipeline(host->device, s->compute[i], NULL);
   host->DestroyPipelineLayout(host->device, s->compute_layout, NULL);
   host->DestroyDescriptorSetLayout(host->device, s->compute_set, NULL);
   for (unsigned mode = 0; mode < s->modes; mode++) {
      struct scene_layout *layout = &s->layouts[mode];
      for (unsigned i = 0; i < SCENE_PIPELINES; i++)
         host->DestroyPipeline(host->device, layout->pipelines[i], NULL);
      for (unsigned p = 0; p < SCENE_PROGRAMS; p++) {
         for (unsigned i = 0; i < 2; i++)
            host->DestroyShaderEXT(host->device, layout->shaders[p][i], NULL);
      }
      host->DestroyPipelineLayout(host->device, layout->pipeline, NULL);
      host->DestroyDescriptorSetLayout(host->device, layout->ubo, NULL);
      host->DestroyDescriptorSetLayout(host->device, layout->texture, NULL);
   }
   for (unsigned v = 0; v < 2; v++) {
      for (unsigned i = 0; i < 2; i++)
         host->DestroyShaderEXT(host->device, s->many[v].shaders[i], NULL);
      host->DestroyPipelineLayout(host->device, s->many[v].pipeline, NULL);
      host->DestroyDescriptorSetLayout(host->device, s->many[v].ubo, NULL);
      host->DestroySampler(host->device, s->samplers[v], NULL);
      nvk_host_image_finish(host, &s->color[v]);
   }
   for (unsigned i = 0; i < SCENE_TEXTURES; i++)
      nvk_host_image_finish(host, &s->textures[i]);
   nvk_host_image_finish(host, &s->depth);
   nvk_host_buffer_finish(host, &s->constants);
   nvk_host_buffer_finish(host, &s->geometry);
   nvk_host_buffer_finish(host, &s->storage);
}

void
scene_begin_rendering(struct scene *s, VkCommandBuffer cmd, unsigned target)
{
   s->host->CmdBeginRendering(cmd, &(VkRenderingInfo) {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, {1280, 720}},
      .layerCount = 1,
      .colorAttachmentCount = 1,
      .pColorAttachments = &(VkRenderingAttachmentInfo) {
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = s->color[target].view,
         .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      },
      .pDepthAttachment = &(VkRenderingAttachmentInfo) {
         .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = s->depth.view,
         .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      },
   });
}

void
scene_default_state(struct scene *s, VkCommandBuffer cmd)
{
   struct nvk_host *vk = s->host;
   vk->CmdSetViewportWithCount(cmd, 1, &(VkViewport) {0, 720, 1280, -720, 0, 1});
   vk->CmdSetScissorWithCount(cmd, 1, &(VkRect2D) {{0, 0}, {1280, 720}});
   vk->CmdSetRasterizerDiscardEnable(cmd, VK_FALSE);
   vk->CmdSetPrimitiveTopology(cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   vk->CmdSetPrimitiveRestartEnable(cmd, VK_FALSE);
   vk->CmdSetCullMode(cmd, VK_CULL_MODE_BACK_BIT);
   vk->CmdSetFrontFace(cmd, VK_FRONT_FACE_CLOCKWISE);
   vk->CmdSetPolygonModeEXT(cmd, VK_POLYGON_MODE_FILL);
   vk->CmdSetDepthBiasEnable(cmd, VK_FALSE);
   vk->CmdSetDepthBias(cmd, 0, 0, 0);
   vk->CmdSetDepthClampEnableEXT(cmd, VK_FALSE);
   vk->CmdSetDepthClipEnableEXT(cmd, VK_TRUE);
   vk->CmdSetLineWidth(cmd, 1.0f);
   vk->CmdSetDepthTestEnable(cmd, VK_TRUE);
   vk->CmdSetDepthWriteEnable(cmd, VK_TRUE);
   vk->CmdSetDepthCompareOp(cmd, VK_COMPARE_OP_LESS_OR_EQUAL);
   vk->CmdSetDepthBoundsTestEnable(cmd, VK_FALSE);
   vk->CmdSetStencilTestEnable(cmd, VK_FALSE);
   vk->CmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP,
                       VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
   vk->CmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
   vk->CmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xff);
   vk->CmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
   vk->CmdSetBlendConstants(cmd, (const float[4]) {1, 1, 1, 1});
   vk->CmdSetRasterizationSamplesEXT(cmd, VK_SAMPLE_COUNT_1_BIT);
   vk->CmdSetSampleMaskEXT(cmd, VK_SAMPLE_COUNT_1_BIT, &(VkSampleMask) {~0u});
   vk->CmdSetAlphaToCoverageEnableEXT(cmd, VK_FALSE);
   vk->CmdSetAlphaToOneEnableEXT(cmd, VK_FALSE);
   vk->CmdSetLogicOpEnableEXT(cmd, VK_FALSE);
   vk->CmdSetLogicOpEXT(cmd, VK_LOGIC_OP_COPY);
   vk->CmdSetColorBlendEnableEXT(cmd, 0, 1, &(VkBool32) {VK_FALSE});
   vk->CmdSetColorBlendEquationEXT(cmd, 0, 1, &(VkColorBlendEquationEXT) {
      VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
      VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
   });
   vk->CmdSetColorWriteMaskEXT(cmd, 0, 1, &(VkColorComponentFlags) {0xf});
   vk->CmdSetTessellationDomainOriginEXT(cmd, VK_TESSELLATION_DOMAIN_ORIGIN_UPPER_LEFT);
   vk->CmdSetPatchControlPointsEXT(cmd, 3);
   vk->CmdSetProvokingVertexModeEXT(cmd, VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT);
   vk->CmdSetLineRasterizationModeEXT(cmd, VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT);
   vk->CmdSetLineStippleEnableEXT(cmd, VK_FALSE);
   vk->CmdSetConservativeRasterizationModeEXT(cmd, VK_CONSERVATIVE_RASTERIZATION_MODE_DISABLED_EXT);
   vk->CmdSetRasterizationStreamEXT(cmd, 0);
   vk->CmdSetSampleLocationsEnableEXT(cmd, VK_FALSE);
   vk->CmdSetVertexInputEXT(cmd, 1, &(VkVertexInputBindingDescription2EXT) {
      .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
      .binding = 0, .stride = 32, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1,
   }, 2, (const VkVertexInputAttributeDescription2EXT[]) {
      {
         .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
         .location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 0,
      }, {
         .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
         .location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 16,
      },
   });
}

static void
push_ubos(struct scene *s, VkCommandBuffer cmd)
{
   VkDescriptorBufferInfo infos[SCENE_UBOS];
   VkWriteDescriptorSet writes[SCENE_UBOS];
   for (unsigned b = 0; b < SCENE_UBOS; b++) {
      infos[b] = (VkDescriptorBufferInfo) {s->constants.handle, b * SCENE_STEP, SCENE_STEP};
      writes[b] = (VkWriteDescriptorSet) {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstBinding = b,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .pBufferInfo = &infos[b],
      };
   }
   s->host->CmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                    s->layouts[SCENE_UBO_PUSH].pipeline, 0, SCENE_UBOS, writes);
}

void
scene_bind(struct scene *s, VkCommandBuffer cmd, enum scene_ubo_mode mode)
{
   struct nvk_host *vk = s->host;
   struct scene_layout *layout = &s->layouts[mode];
   const VkShaderStageFlagBits stages[2] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   vk->CmdBindShadersEXT(cmd, 2, stages, layout->shaders[0]);
   const VkShaderStageFlagBits unused[3] = {
      VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
      VK_SHADER_STAGE_GEOMETRY_BIT,
   };
   const VkShaderEXT none[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
   vk->CmdBindShadersEXT(cmd, 3, unused, none);
   switch (mode) {
   case SCENE_UBO_SET:
      vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout->pipeline, 0, 1,
                                &s->ubo_sets[0], 0, NULL);
      break;
   case SCENE_UBO_DYNAMIC:
      vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout->pipeline, 0, 1,
                                &s->dynamic_set, SCENE_UBOS,
                                (const uint32_t[]) {0, SCENE_STEP, 2 * SCENE_STEP});
      break;
   case SCENE_UBO_PUSH:
      push_ubos(s, cmd);
      break;
   default: {
#ifdef NVK_TGD3D_BINDING_VERSION
      struct nvk_tgd3d_constant_buffer buffers[SCENE_UBOS];
      for (unsigned b = 0; b < SCENE_UBOS; b++)
         buffers[b] = (struct nvk_tgd3d_constant_buffer) {s->constants.address + b * SCENE_STEP, SCENE_STEP, b};
      vk->binding.set_constant_buffers(cmd, 0, SCENE_UBOS, buffers);
      uint32_t handles[SCENE_HANDLES];
      scene_handles(s, 0, handles);
      vk->binding.set_handles(cmd, 0, SCENE_HANDLES, handles);
#endif
      break;
   }
   }
   if (mode != SCENE_UBO_DIRECT) {
      vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout->pipeline, 1, 1,
                                &s->texture_sets[0], 0, NULL);
   }
   vk->CmdBindVertexBuffers2(cmd, 0, 1, &s->geometry.handle, &(VkDeviceSize) {0},
                             &(VkDeviceSize) {65536}, &(VkDeviceSize) {32});
   vk->CmdBindIndexBuffer2KHR(cmd, s->geometry.handle, 65536, 65536, VK_INDEX_TYPE_UINT16);
   vk->CmdPushConstants(cmd, layout->pipeline, VK_SHADER_STAGE_VERTEX_BIT, 0, 64,
                        (const float[16]) {1, 2, 3, 4});
}
