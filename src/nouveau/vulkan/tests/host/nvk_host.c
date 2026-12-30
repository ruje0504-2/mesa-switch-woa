/* SPDX-License-Identifier: MIT */
#include "nvk_host.h"

#ifdef _WIN32
#include <windows.h>
#undef CreateSemaphore
#else
#include <dlfcn.h>
#endif
#include <string.h>

#ifdef _WIN32
static void *
open_library(const char *name)
{
   HMODULE library = LoadLibraryA(name);
   if (!library)
      fprintf(stderr, "%s: error %lu\n", name, GetLastError());
   return library;
}

static void *
library_symbol(void *library, const char *name)
{
   return (void *)GetProcAddress(library, name);
}

static void
close_library(void *library)
{
   FreeLibrary(library);
}
#else
static void *
open_library(const char *name)
{
   void *library = dlopen(name, RTLD_NOW | RTLD_LOCAL);
   if (!library)
      fprintf(stderr, "%s\n", dlerror());
   return library;
}

static void *
library_symbol(void *library, const char *name)
{
   return dlsym(library, name);
}

static void
close_library(void *library)
{
   dlclose(library);
}
#endif

static bool
has_extension(const VkExtensionProperties *props, uint32_t count, const char *name)
{
   for (uint32_t i = 0; i < count; i++) {
      if (!strcmp(props[i].extensionName, name))
         return true;
   }
   return false;
}

void
nvk_host_open_instance(struct nvk_host *host, const char *library)
{
   void *handle = open_library(library);
   if (!handle)
      abort();
   PFN_vkGetInstanceProcAddr driver =
      (PFN_vkGetInstanceProcAddr)library_symbol(handle, "vk_icdGetInstanceProcAddr");
   NVK_HOST_CHECK(driver);
   nvk_host_init_instance(host, driver, 0, NULL);
   host->library = handle;
}

bool nvk_host_as_application;

void
nvk_host_init_instance(struct nvk_host *host, PFN_vkGetInstanceProcAddr driver,
                       uint32_t extension_count, const char *const *extensions)
{
   memset(host, 0, sizeof(*host));
   host->GetInstanceProcAddr = driver;
   host->CreateInstance =
      (PFN_vkCreateInstance)host->GetInstanceProcAddr(NULL, "vkCreateInstance");
   NVK_HOST_CHECK(host->CreateInstance);

   /* Identify as tgd3d, which is what unlocks its private interfaces */
   const struct nvk_embedded_instance_info embedded = {
      .sType = VK_STRUCTURE_TYPE_NVK_EMBEDDED_INSTANCE_INFO_MESA,
      .allow_experimental_device = true,
   };
   const VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pEngineName = "tgd3d",
      .apiVersion = VK_API_VERSION_1_3,
   };
   NVK_HOST_VK(host->CreateInstance(&(VkInstanceCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pNext = nvk_host_as_application ? NULL : &embedded,
      .pApplicationInfo = &app,
      .enabledExtensionCount = extension_count,
      .ppEnabledExtensionNames = extensions,
   }, NULL, &host->instance));

#define X(name) \
   host->name = (PFN_vk##name)host->GetInstanceProcAddr(host->instance, "vk" #name); \
   NVK_HOST_CHECK(host->name);
   NVK_HOST_INSTANCE_FUNCS(X)
#undef X

   uint32_t count = 1;
   VkResult result = host->EnumeratePhysicalDevices(host->instance, &count, &host->physical);
   NVK_HOST_CHECK((result == VK_SUCCESS || result == VK_INCOMPLETE) && count == 1);

   VkPhysicalDeviceProperties2 props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
   };
   host->GetPhysicalDeviceProperties2(host->physical, &props);
   host->properties = props.properties;

   uint32_t ext_count = 0;
   NVK_HOST_VK(host->EnumerateDeviceExtensionProperties(host->physical, NULL, &ext_count, NULL));
   VkExtensionProperties *exts = calloc(ext_count, sizeof(*exts));
   NVK_HOST_CHECK(exts);
   NVK_HOST_VK(host->EnumerateDeviceExtensionProperties(host->physical, NULL, &ext_count, exts));

   static const char *const wanted[] = {
      VK_EXT_SHADER_OBJECT_EXTENSION_NAME,
      VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
      VK_KHR_MAINTENANCE_5_EXTENSION_NAME,
      VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
      VK_EXT_ROBUSTNESS_2_EXTENSION_NAME,
      VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME,
      VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
      VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME,
      VK_EXT_CONSERVATIVE_RASTERIZATION_EXTENSION_NAME,
      VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME,
      VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME,
      VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME,
      VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME,
      VK_EXT_COLOR_WRITE_ENABLE_EXTENSION_NAME,
      VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME,
      VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
      VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME,
      VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME,
      VK_EXT_POST_DEPTH_COVERAGE_EXTENSION_NAME,
      VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
      VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
      VK_EXT_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_EXTENSION_NAME,
      VK_KHR_INDEX_TYPE_UINT8_EXTENSION_NAME,
      VK_KHR_MAINTENANCE_6_EXTENSION_NAME,
   };
   NVK_HOST_CHECK(sizeof(wanted) <= sizeof(host->extensions));
   for (uint32_t i = 0; i < sizeof(wanted) / sizeof(wanted[0]); i++) {
      if (has_extension(exts, ext_count, wanted[i]))
         host->extensions[host->extension_count++] = wanted[i];
      else
         fprintf(stderr, "nvk_host: %s is not exposed\n", wanted[i]);
   }
   host->has_format_modifiers =
      has_extension(exts, ext_count, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
   free(exts);

   VkPhysicalDeviceMemoryProperties memory;
   host->GetPhysicalDeviceMemoryProperties(host->physical, &memory);
   const VkMemoryPropertyFlags visible =
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   host->host_type = UINT32_MAX;
   for (uint32_t i = 0; i < memory.memoryTypeCount; i++) {
      if ((memory.memoryTypes[i].propertyFlags & visible) == visible) {
         host->host_type = i;
         break;
      }
   }
   NVK_HOST_CHECK(host->host_type != UINT32_MAX);
}

VkResult
nvk_host_create_device(struct nvk_host *host, const void *pNext)
{
   /* Enable everything the driver reports for the structures below, exactly
    * as tgd3d does through its own query. */
   VkPhysicalDeviceTransformFeedbackFeaturesEXT stream_out = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT,
      .pNext = (void *)pNext,
   };
   VkPhysicalDeviceProvokingVertexFeaturesEXT provoking_vertex = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT,
      .pNext = &stream_out,
   };
   VkPhysicalDeviceLineRasterizationFeaturesEXT lines = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT,
      .pNext = &provoking_vertex,
   };
   VkPhysicalDeviceDepthClipEnableFeaturesEXT depth_clip = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT,
      .pNext = &lines,
   };
   VkPhysicalDeviceDepthClipControlFeaturesEXT depth_clip_control = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT,
      .pNext = &depth_clip,
   };
   VkPhysicalDeviceColorWriteEnableFeaturesEXT color_write = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COLOR_WRITE_ENABLE_FEATURES_EXT,
      .pNext = &depth_clip_control,
   };
   VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT divisor = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
      .pNext = &color_write,
   };
   VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT pipeline_library = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT,
      .pNext = &divisor,
   };
   VkPhysicalDeviceDynamicRenderingUnusedAttachmentsFeaturesEXT unused_attachments = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_UNUSED_ATTACHMENTS_FEATURES_EXT,
      .pNext = &pipeline_library,
   };
   VkPhysicalDeviceIndexTypeUint8FeaturesKHR index_bytes = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INDEX_TYPE_UINT8_FEATURES_KHR,
      .pNext = &unused_attachments,
   };
   VkPhysicalDeviceMaintenance6FeaturesKHR maintenance6 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_6_FEATURES_KHR,
      .pNext = &index_bytes,
   };
   VkPhysicalDeviceShaderObjectFeaturesEXT shader_object = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_FEATURES_EXT,
      .pNext = &maintenance6,
   };
   VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR,
      .pNext = &shader_object,
   };
   VkPhysicalDeviceRobustness2FeaturesEXT robustness = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT,
      .pNext = &maintenance5,
   };
   VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vertex_input = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT,
      .pNext = &robustness,
   };
   VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT,
      .pNext = &vertex_input,
   };
   VkPhysicalDeviceVulkan13Features features13 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
      .pNext = &eds3,
   };
   VkPhysicalDeviceVulkan12Features features12 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
      .pNext = &features13,
   };
   VkPhysicalDeviceVulkan11Features features11 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
      .pNext = &features12,
   };
   VkPhysicalDeviceFeatures2 features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = &features11,
   };
   host->GetPhysicalDeviceFeatures2(host->physical, &features);

   const void *device_next = &features;
#ifdef NVK_TGD3D_BINDING_VERSION
   host->binding = (struct nvk_tgd3d_binding_api) {
      .version = NVK_TGD3D_BINDING_VERSION,
      .size = sizeof(host->binding),
   };
   const struct nvk_tgd3d_binding_query binding = {
      .sType = VK_STRUCTURE_TYPE_NVK_TGD3D_BINDING_QUERY_MESA,
      .pNext = device_next,
      .api = &host->binding,
   };
   device_next = &binding;
#endif

   const float priority = 1.0f;
   const VkDeviceQueueCreateInfo queue = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueCount = 1,
      .pQueuePriorities = &priority,
   };
   const VkResult result = host->CreateDevice(host->physical, &(VkDeviceCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = device_next,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue,
      .enabledExtensionCount = host->extension_count,
      .ppEnabledExtensionNames = host->extensions,
   }, host->allocator, &host->device);
   if (result != VK_SUCCESS) {
      host->device = VK_NULL_HANDLE;
      return result;
   }

#define X(name) \
   host->name = (PFN_vk##name)host->GetDeviceProcAddr(host->device, "vk" #name); \
   if (!host->name) { fprintf(stderr, "nvk_host: no vk" #name "\n"); abort(); }
   NVK_HOST_DEVICE_FUNCS(X)
#undef X
   host->GetDeviceQueue(host->device, 0, 0, &host->queue);
   return VK_SUCCESS;
}

void
nvk_host_destroy_device(struct nvk_host *host)
{
   host->DestroyDevice(host->device, host->allocator);
   host->device = VK_NULL_HANDLE;
}

void
nvk_host_close_instance(struct nvk_host *host)
{
   host->DestroyInstance(host->instance, NULL);
   if (host->library)
      close_library(host->library);
}

/* The driver and its threads allocate. */
static int64_t allocations;

struct block {
   void *start;
   size_t size;
};

static void *VKAPI_PTR
counting_allocate(void *user, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   (void)user, (void)scope;
   if (alignment < sizeof(struct block))
      alignment = sizeof(struct block);
   if (alignment > SIZE_MAX - sizeof(struct block) ||
       size > SIZE_MAX - sizeof(struct block) - alignment)
      return NULL;
   uint8_t *start = malloc(size + sizeof(struct block) + alignment);
   if (!start)
      return NULL;
   const uintptr_t first = (uintptr_t)start + sizeof(struct block);
   uint8_t *data = start + sizeof(struct block) + (-first & (alignment - 1));
   ((struct block *)data)[-1] = (struct block) {start, size};
   memset(data, 0xa5, size);
   __atomic_add_fetch(&allocations, 1, __ATOMIC_RELAXED);
   return data;
}

static void VKAPI_PTR
counting_free(void *user, void *data)
{
   (void)user;
   if (!data)
      return;
   const struct block block = ((struct block *)data)[-1];
   memset(data, 0x5a, block.size);
   free(block.start);
   __atomic_sub_fetch(&allocations, 1, __ATOMIC_RELAXED);
}

static void *VKAPI_PTR
counting_reallocate(void *user, void *old, size_t size, size_t alignment, VkSystemAllocationScope scope)
{
   void *data = size ? counting_allocate(user, size, alignment, scope) : NULL;
   if (size && !data)
      return NULL;
   if (data && old) {
      const size_t before = ((struct block *)old)[-1].size;
      memcpy(data, old, size < before ? size : before);
   }
   counting_free(user, old);
   return data;
}

const VkAllocationCallbacks nvk_host_counting_allocator = {
   .pfnAllocation = counting_allocate,
   .pfnReallocation = counting_reallocate,
   .pfnFree = counting_free,
};

int64_t
nvk_host_allocations(void)
{
   return __atomic_load_n(&allocations, __ATOMIC_RELAXED);
}

void
nvk_host_open(struct nvk_host *host, const char *library, const void *pNext)
{
   nvk_host_open_instance(host, library);
   NVK_HOST_VK(nvk_host_create_device(host, pNext));
}

void
nvk_host_close(struct nvk_host *host)
{
   NVK_HOST_VK(host->DeviceWaitIdle(host->device));
   nvk_host_destroy_device(host);
   nvk_host_close_instance(host);
}

static VkDeviceMemory
allocate(struct nvk_host *host, const VkMemoryRequirements *req, bool mappable,
         const void *pNext)
{
   uint32_t type = host->host_type;
   if (!(req->memoryTypeBits & (1u << type))) {
      NVK_HOST_CHECK(!mappable);
      type = __builtin_ctz(req->memoryTypeBits);
   }
   VkDeviceMemory memory;
   NVK_HOST_VK(host->AllocateMemory(host->device, &(VkMemoryAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = pNext,
      .allocationSize = req->size,
      .memoryTypeIndex = type,
   }, NULL, &memory));
   return memory;
}

struct nvk_host_buffer
nvk_host_buffer_create(struct nvk_host *host, VkDeviceSize size)
{
   struct nvk_host_buffer buffer = {.size = size};
   NVK_HOST_VK(host->CreateBuffer(host->device, &(VkBufferCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = size,
      .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
               VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
               VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
   }, NULL, &buffer.handle));
   VkMemoryRequirements req;
   host->GetBufferMemoryRequirements(host->device, buffer.handle, &req);
   const VkMemoryAllocateFlagsInfo flags = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
      .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
   };
   buffer.memory = allocate(host, &req, true, &flags);
   NVK_HOST_VK(host->BindBufferMemory(host->device, buffer.handle, buffer.memory, 0));
   NVK_HOST_VK(host->MapMemory(host->device, buffer.memory, 0, VK_WHOLE_SIZE, 0, &buffer.map));
   buffer.address = host->GetBufferDeviceAddress(host->device, &(VkBufferDeviceAddressInfo) {
      .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
      .buffer = buffer.handle,
   });
   return buffer;
}

void
nvk_host_buffer_finish(struct nvk_host *host, struct nvk_host_buffer *buffer)
{
   host->DestroyBuffer(host->device, buffer->handle, NULL);
   host->FreeMemory(host->device, buffer->memory, NULL);
   memset(buffer, 0, sizeof(*buffer));
}

struct nvk_host_image
nvk_host_image_create(struct nvk_host *host, VkFormat format, uint32_t width, uint32_t height,
                      VkSampleCountFlagBits samples, VkImageUsageFlags usage)
{
   struct nvk_host_image image = {.format = format, .width = width, .height = height};
   NVK_HOST_VK(host->CreateImage(host->device, &(VkImageCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = format,
      .extent = {width, height, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = samples,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = usage,
   }, NULL, &image.handle));
   VkMemoryRequirements req;
   host->GetImageMemoryRequirements(host->device, image.handle, &req);
   image.memory = allocate(host, &req, false, NULL);
   NVK_HOST_VK(host->BindImageMemory(host->device, image.handle, image.memory, 0));
   const bool depth = usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   NVK_HOST_VK(host->CreateImageView(host->device, &(VkImageViewCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = image.handle,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = format,
      .subresourceRange = {
         .aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
         .levelCount = 1, .layerCount = 1,
      },
   }, NULL, &image.view));
   return image;
}

void
nvk_host_image_finish(struct nvk_host *host, struct nvk_host_image *image)
{
   host->DestroyImageView(host->device, image->view, NULL);
   host->DestroyImage(host->device, image->handle, NULL);
   host->FreeMemory(host->device, image->memory, NULL);
   memset(image, 0, sizeof(*image));
}

VkCommandPool
nvk_host_command_pool(struct nvk_host *host)
{
   VkCommandPool pool;
   NVK_HOST_VK(host->CreateCommandPool(host->device, &(VkCommandPoolCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
   }, NULL, &pool));
   return pool;
}

VkCommandBuffer
nvk_host_command_buffer(struct nvk_host *host, VkCommandPool pool)
{
   VkCommandBuffer cmd;
   NVK_HOST_VK(host->AllocateCommandBuffers(host->device, &(VkCommandBufferAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = 1,
   }, &cmd));
   return cmd;
}

void
nvk_host_begin(struct nvk_host *host, VkCommandBuffer cmd)
{
   NVK_HOST_VK(host->BeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo) {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   }));
}

void
nvk_host_submit(struct nvk_host *host, VkCommandBuffer cmd)
{
   NVK_HOST_VK(host->QueueSubmit2(host->queue, 1, &(VkSubmitInfo2) {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
      .commandBufferInfoCount = 1,
      .pCommandBufferInfos = &(VkCommandBufferSubmitInfo) {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
         .commandBuffer = cmd,
      },
   }, VK_NULL_HANDLE));
}
