/* SPDX-License-Identifier: MIT
 *
 * Shared plumbing for host tests which load the real NVK driver on Linux.
 *
 * The driver is the production library, opened directly through its ICD entry
 * point; there is no Vulkan loader and no device.  LD_PRELOAD supplies either
 * the stock noop DRM shim (for timing) or libnvk_stream_shim.so (which also
 * exposes the submitted command streams).  See README.md in this directory.
 */
#ifndef NVK_HOST_H
#define NVK_HOST_H

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include "vulkan/util/vk_internal_exts.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define NVK_HOST_INSTANCE_FUNCS(X)                                            \
   X(DestroyInstance)                                                         \
   X(EnumeratePhysicalDevices)                                                \
   X(GetPhysicalDeviceProperties2)                                            \
   X(GetPhysicalDeviceFeatures2)                                              \
   X(GetPhysicalDeviceMemoryProperties)                                       \
   X(EnumerateDeviceExtensionProperties)                                      \
   X(CreateDevice)                                                            \
   X(GetDeviceProcAddr)

#define NVK_HOST_DEVICE_FUNCS(X)                                              \
   X(DestroyDevice)                                                           \
   X(GetDeviceQueue)                                                          \
   X(DeviceWaitIdle)                                                          \
   X(QueueSubmit2)                                                            \
   X(QueueWaitIdle)                                                           \
   X(CreateBuffer)                                                            \
   X(DestroyBuffer)                                                           \
   X(GetBufferMemoryRequirements)                                             \
   X(GetBufferDeviceAddress)                                                  \
   X(BindBufferMemory)                                                        \
   X(CreateImage)                                                             \
   X(DestroyImage)                                                            \
   X(GetImageMemoryRequirements)                                              \
   X(BindImageMemory)                                                         \
   X(CreateImageView)                                                         \
   X(DestroyImageView)                                                        \
   X(CreateSampler)                                                           \
   X(DestroySampler)                                                          \
   X(AllocateMemory)                                                          \
   X(FreeMemory)                                                              \
   X(MapMemory)                                                               \
   X(CreateDescriptorSetLayout)                                               \
   X(DestroyDescriptorSetLayout)                                              \
   X(CreatePipelineLayout)                                                    \
   X(DestroyPipelineLayout)                                                   \
   X(CreateDescriptorPool)                                                    \
   X(DestroyDescriptorPool)                                                   \
   X(ResetDescriptorPool)                                                     \
   X(AllocateDescriptorSets)                                                  \
   X(FreeDescriptorSets)                                                      \
   X(UpdateDescriptorSets)                                                    \
   X(CreateDescriptorUpdateTemplate)                                          \
   X(DestroyDescriptorUpdateTemplate)                                         \
   X(UpdateDescriptorSetWithTemplate)                                         \
   X(CreateShaderModule)                                                      \
   X(DestroyShaderModule)                                                     \
   X(CreateGraphicsPipelines)                                                 \
   X(CreateComputePipelines)                                                  \
   X(DestroyPipeline)                                                         \
   X(CreateShadersEXT)                                                        \
   X(DestroyShaderEXT)                                                        \
   X(CreateCommandPool)                                                       \
   X(DestroyCommandPool)                                                      \
   X(ResetCommandPool)                                                        \
   X(AllocateCommandBuffers)                                                  \
   X(FreeCommandBuffers)                                                      \
   X(BeginCommandBuffer)                                                      \
   X(EndCommandBuffer)                                                        \
   X(CreateSemaphore)                                                         \
   X(DestroySemaphore)                                                        \
   X(GetSemaphoreCounterValue)                                                \
   X(SignalSemaphore)                                                         \
   X(CreateFence)                                                             \
   X(DestroyFence)                                                            \
   X(GetFenceStatus)                                                          \
   X(ResetFences)                                                             \
   X(WaitForFences)                                                           \
   X(CreateQueryPool)                                                         \
   X(DestroyQueryPool)                                                        \
   X(GetQueryPoolResults)                                                     \
   X(CmdBeginRendering)                                                       \
   X(CmdEndRendering)                                                         \
   X(CmdPipelineBarrier2)                                                     \
   X(CmdBindPipeline)                                                         \
   X(CmdBindShadersEXT)                                                       \
   X(CmdBindDescriptorSets)                                                   \
   X(CmdPushDescriptorSetKHR)                                                 \
   X(CmdPushDescriptorSetWithTemplateKHR)                                     \
   X(CmdPushConstants)                                                        \
   X(CmdPushConstants2KHR)                                                    \
   X(CmdBindVertexBuffers)                                                    \
   X(CmdBindVertexBuffers2)                                                   \
   X(CmdBindIndexBuffer)                                                      \
   X(CmdBindIndexBuffer2KHR)                                                  \
   X(CmdSetVertexInputEXT)                                                    \
   X(CmdSetViewportWithCount)                                                 \
   X(CmdSetScissorWithCount)                                                  \
   X(CmdSetViewport)                                                          \
   X(CmdSetScissor)                                                           \
   X(CmdSetCullMode)                                                          \
   X(CmdSetFrontFace)                                                         \
   X(CmdSetPrimitiveTopology)                                                 \
   X(CmdSetPrimitiveRestartEnable)                                            \
   X(CmdSetRasterizerDiscardEnable)                                           \
   X(CmdSetDepthBiasEnable)                                                   \
   X(CmdSetDepthBias)                                                         \
   X(CmdSetDepthTestEnable)                                                   \
   X(CmdSetDepthWriteEnable)                                                  \
   X(CmdSetDepthCompareOp)                                                    \
   X(CmdSetDepthBoundsTestEnable)                                             \
   X(CmdSetDepthBounds)                                                       \
   X(CmdSetStencilTestEnable)                                                 \
   X(CmdSetStencilOp)                                                         \
   X(CmdSetStencilCompareMask)                                                \
   X(CmdSetStencilWriteMask)                                                  \
   X(CmdSetStencilReference)                                                  \
   X(CmdSetBlendConstants)                                                    \
   X(CmdSetLineWidth)                                                         \
   X(CmdSetPolygonModeEXT)                                                    \
   X(CmdSetRasterizationSamplesEXT)                                           \
   X(CmdSetSampleMaskEXT)                                                     \
   X(CmdSetAlphaToCoverageEnableEXT)                                          \
   X(CmdSetAlphaToOneEnableEXT)                                               \
   X(CmdSetLogicOpEnableEXT)                                                  \
   X(CmdSetLogicOpEXT)                                                        \
   X(CmdSetDepthClampEnableEXT)                                               \
   X(CmdSetDepthClipEnableEXT)                                                \
   X(CmdSetColorBlendEnableEXT)                                               \
   X(CmdSetColorBlendEquationEXT)                                             \
   X(CmdSetColorWriteMaskEXT)                                                 \
   X(CmdSetPatchControlPointsEXT)                                             \
   X(CmdSetTessellationDomainOriginEXT)                                       \
   X(CmdSetProvokingVertexModeEXT)                                            \
   X(CmdSetLineRasterizationModeEXT)                                          \
   X(CmdSetLineStippleEnableEXT)                                              \
   X(CmdSetLineStippleEXT)                                                    \
   X(CmdSetConservativeRasterizationModeEXT)                                  \
   X(CmdSetRasterizationStreamEXT)                                            \
   X(CmdSetSampleLocationsEnableEXT)                                          \
   X(CmdSetSampleLocationsEXT)                                                \
   X(CmdSetColorWriteEnableEXT)                                               \
   X(CmdSetDepthClipNegativeOneToOneEXT)                                      \
   X(CmdDraw)                                                                 \
   X(CmdDrawIndexed)                                                          \
   X(CmdDrawIndirect)                                                         \
   X(CmdDrawIndexedIndirect)                                                  \
   X(CmdDispatch)                                                             \
   X(CmdDispatchBase)                                                         \
   X(CmdDispatchIndirect)                                                     \
   X(CmdCopyBuffer)                                                           \
   X(CmdUpdateBuffer)                                                         \
   X(CmdFillBuffer)                                                           \
   X(CmdCopyBufferToImage)                                                    \
   X(CmdCopyImageToBuffer)                                                    \
   X(CmdCopyImage)                                                            \
   X(CmdBlitImage)                                                            \
   X(CmdResolveImage)                                                         \
   X(CmdClearColorImage)                                                      \
   X(CmdClearDepthStencilImage)                                               \
   X(CmdClearAttachments)                                                     \
   X(CmdExecuteCommands)                                                      \
   X(CmdBeginQuery)                                                           \
   X(CmdEndQuery)                                                             \
   X(CmdResetQueryPool)                                                       \
   X(CmdCopyQueryPoolResults)

struct nvk_host {
   void *library;
   PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
   PFN_vkCreateInstance CreateInstance;
#define X(name) PFN_vk##name name;
   NVK_HOST_INSTANCE_FUNCS(X)
   NVK_HOST_DEVICE_FUNCS(X)
#undef X

   VkInstance instance;
   VkPhysicalDevice physical;
   VkDevice device;
   VkQueue queue;
   uint32_t host_type; /* host-visible, coherent */
   uint32_t image_type;
   VkPhysicalDeviceProperties properties;
   const char *extensions[32]; /* which devices are created with */
   uint32_t extension_count;
   bool has_format_modifiers; /* VK_EXT_image_drm_format_modifier */
   const VkAllocationCallbacks *allocator; /* of the next device, or NULL */

#ifdef NVK_TGD3D_BINDING_VERSION
   /* owner is NULL if the driver did not accept the query */
   struct nvk_tgd3d_binding_api binding;
#endif
};

#define NVK_HOST_CHECK(expr)                                                  \
   do {                                                                       \
      if (!(expr)) {                                                          \
         fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr);           \
         abort();                                                             \
      }                                                                       \
   } while (0)
#define NVK_HOST_VK(expr) NVK_HOST_CHECK((expr) == VK_SUCCESS)

/* pNext is chained to VkDeviceCreateInfo and may be NULL. */
void nvk_host_open(struct nvk_host *host, const char *library, const void *pNext);
void nvk_host_close(struct nvk_host *host);
/* The parts of these, for tests in which a device cannot be created or gets
 * lost. There is one device at a time. */
void nvk_host_open_instance(struct nvk_host *host, const char *library);
/* The same for a driver which is part of the program */
void nvk_host_init_instance(struct nvk_host *host, PFN_vkGetInstanceProcAddr driver,
                            uint32_t extension_count, const char *const *extensions);
/* Whether the next instance is one of an application, and not one like tgd3d's,
 * which the driver knows by a mark */
extern bool nvk_host_as_application;
VkResult nvk_host_create_device(struct nvk_host *host, const void *pNext);
void nvk_host_destroy_device(struct nvk_host *host);
void nvk_host_close_instance(struct nvk_host *host);

/* To be used as nvk_host::allocator.  New memory is not zero, nothing useful
 * stays in what has been freed, and somebody counts the blocks. */
extern const VkAllocationCallbacks nvk_host_counting_allocator;
int64_t nvk_host_allocations(void);

struct nvk_host_buffer {
   VkBuffer handle;
   VkDeviceMemory memory;
   VkDeviceSize size;
   VkDeviceAddress address;
   void *map;
};
struct nvk_host_image {
   VkImage handle;
   VkDeviceMemory memory;
   VkImageView view;
   VkFormat format;
   uint32_t width, height;
};

struct nvk_host_buffer nvk_host_buffer_create(struct nvk_host *host, VkDeviceSize size);
void nvk_host_buffer_finish(struct nvk_host *host, struct nvk_host_buffer *buffer);
struct nvk_host_image nvk_host_image_create(struct nvk_host *host, VkFormat format,
                                            uint32_t width, uint32_t height,
                                            VkSampleCountFlagBits samples,
                                            VkImageUsageFlags usage);
void nvk_host_image_finish(struct nvk_host *host, struct nvk_host_image *image);

VkCommandPool nvk_host_command_pool(struct nvk_host *host);
VkCommandBuffer nvk_host_command_buffer(struct nvk_host *host, VkCommandPool pool);
void nvk_host_begin(struct nvk_host *host, VkCommandBuffer cmd);
void nvk_host_submit(struct nvk_host *host, VkCommandBuffer cmd);

#endif
