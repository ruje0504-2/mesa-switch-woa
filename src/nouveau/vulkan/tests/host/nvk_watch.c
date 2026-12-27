/* SPDX-License-Identifier: MIT */
#include "nvk_watch.h"
#include "nvk_host.h"

#include "nir.h"
#include "nir_serialize.h"
#include "util/blob.h"
#include "util/hash_table.h"
#include "vk_device.h"
#include "vk_nir.h"
#include "vk_util.h"

#include <stdio.h>
#include <string.h>

static struct {
   void (*created)(void *data, const struct nvk_watch_pipeline *pipeline);
   void *data;
   PFN_vkCreateComputePipelines compute;
   PFN_vkCreateGraphicsPipelines graphics;
} watch;

static uint32_t
binding_bit(uint32_t binding)
{
   /* Do not silently alias a binding that the capture mask cannot represent. */
   NVK_HOST_CHECK(binding < 32);
   return 1u << binding;
}

static uint32_t
bindings_of(const nir_shader *nir)
{
   uint32_t used = 0;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_deref) {
               nir_deref_instr *deref = nir_instr_as_deref(instr);
               if (deref->deref_type == nir_deref_type_var && !nir_def_is_unused(&deref->def) &&
                   nir_deref_mode_is_one_of(deref, nir_var_uniform | nir_var_image))
                  used |= binding_bit(deref->var->data.binding);
            } else if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
               if (intrin->intrinsic == nir_intrinsic_vulkan_resource_index)
                  used |= binding_bit(nir_intrinsic_binding(intrin));
            }
         }
      }
   }
   return used;
}

/* The driver may free the shaders when it has created the pipeline. */
static void
describe(struct nvk_watch_pipeline *pipeline, uint32_t count, const VkPipelineShaderStageCreateInfo *stages)
{
   size_t length = 0;
   for (uint32_t i = 0; i < count; i++) {
      pipeline->stages |= stages[i].stage;
      const VkPipelineShaderStageNirCreateInfoMESA *info =
         vk_find_struct_const(stages[i].pNext, PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA);
      if (!info)
         continue;
      pipeline->bindings |= bindings_of(info->nir);
      if (length >= sizeof(pipeline->name))
         continue;
      struct blob blob;
      blob_init(&blob);
      nir_serialize(&blob, info->nir, true);
      length += snprintf(pipeline->name + length, sizeof(pipeline->name) - length, "%s%s %08x", length ? ", " : "",
                         info->nir->info.name, _mesa_hash_data(blob.data, blob.size));
      blob_finish(&blob);
   }
}

static VKAPI_ATTR VkResult VKAPI_CALL
create_compute(VkDevice device, VkPipelineCache cache, uint32_t count, const VkComputePipelineCreateInfo *infos,
               const VkAllocationCallbacks *allocator, VkPipeline *pipelines)
{
   for (uint32_t i = 0; i < count; i++) {
      VkComputePipelineCreateInfo info = infos[i];
      info.flags |= VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
      struct nvk_watch_pipeline pipeline = {.layout = info.layout, .bind_point = VK_PIPELINE_BIND_POINT_COMPUTE};
      describe(&pipeline, 1, &info.stage);
      const VkResult result = watch.compute(device, cache, 1, &info, allocator, &pipelines[i]);
      if (result != VK_SUCCESS)
         return result;
      pipeline.handle = pipelines[i];
      watch.created(watch.data, &pipeline);
   }
   return VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL
create_graphics(VkDevice device, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo *infos,
                const VkAllocationCallbacks *allocator, VkPipeline *pipelines)
{
   for (uint32_t i = 0; i < count; i++) {
      VkGraphicsPipelineCreateInfo info = infos[i];
      info.flags |= VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
      struct nvk_watch_pipeline pipeline = {.layout = info.layout, .bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS};
      describe(&pipeline, info.stageCount, info.pStages);
      const VkResult result = watch.graphics(device, cache, 1, &info, allocator, &pipelines[i]);
      if (result != VK_SUCCESS)
         return result;
      pipeline.handle = pipelines[i];
      watch.created(watch.data, &pipeline);
   }
   return VK_SUCCESS;
}

void
nvk_watch_pipelines(VkDevice handle, void (*created)(void *data, const struct nvk_watch_pipeline *pipeline),
                    void *data)
{
   VK_FROM_HANDLE(vk_device, device, handle);
   NVK_HOST_CHECK(!watch.created);
   watch.created = created;
   watch.data = data;
   watch.compute = device->dispatch_table.CreateComputePipelines;
   watch.graphics = device->dispatch_table.CreateGraphicsPipelines;
   device->dispatch_table.CreateComputePipelines = create_compute;
   device->dispatch_table.CreateGraphicsPipelines = create_graphics;
}

void
nvk_unwatch_pipelines(VkDevice handle)
{
   VK_FROM_HANDLE(vk_device, device, handle);
   device->dispatch_table.CreateComputePipelines = watch.compute;
   device->dispatch_table.CreateGraphicsPipelines = watch.graphics;
   memset(&watch, 0, sizeof(watch));
}
