/* SPDX-License-Identifier: MIT
 *
 * Tells about the pipelines which the driver makes for itself: those which
 * copy, blit and resolve.  The common Vulkan code creates them through the
 * device's table of functions; the application's own calls don't come by there
 * because it has looked its functions up before.
 */
#ifndef NVK_WATCH_H
#define NVK_WATCH_H

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nvk_watch_pipeline {
   VkPipeline handle;
   VkPipelineLayout layout;
   VkPipelineBindPoint bind_point;
   VkShaderStageFlags stages;
   uint32_t bindings; /* a bit for each one of set 0 which they use */
   char name[160];    /* their names and a hash of what they do */
};

/* One device at a time.  created() may record into other command buffers. */
void nvk_watch_pipelines(VkDevice device, void (*created)(void *data, const struct nvk_watch_pipeline *pipeline),
                         void *data);
void nvk_unwatch_pipelines(VkDevice device);

#ifdef __cplusplus
}
#endif
#endif
