/*
 * Copyright © 2025 Collabora Ltd
 * SPDX-License-Identifier: MIT
 */

/*
 * This file contains a variety of mesa-internal extension structs and
 * enumerants.  These are not exposed to apps but are instead used for the
 * runtime components (including meta and WSI) to communicate additional
 * information to drivers beyond what is provided through the Vulkan spec
 * itself.  Care should be taken when adding anything here to avoid
 * conflicting with existing Vulkan enums if at all possible.
 */

#ifndef VK_INTERNAL_EXTS_H
#define VK_INTERNAL_EXTS_H

#include <vulkan/vulkan_core.h>

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VK_PRIMITIVE_TOPOLOGY_META_RECT_LIST_MESA (VkPrimitiveTopology)11
#define VK_IMAGE_VIEW_CREATE_DRIVER_INTERNAL_BIT_MESA \
   (VkImageViewCreateFlagBits)0x80000000

/* The structures shared with the Windows runtime side. Host builds of NVK and
 * tgd3d (NVK_WDDM_STREAM on the command line of both) need the declarations,
 * nothing implements them there. */
#if defined(_WIN32) || (defined(NVK_WDDM_STREAM) && NVK_WDDM_STREAM)
#define VK_WSI_WIN32_CONTRACTS 1
#else
#define VK_WSI_WIN32_CONTRACTS 0
#endif


/* This is always chained to VkImageCreateInfo when a wsi image is created.
 * It indicates that the image can be transitioned to/from
 * VK_IMAGE_LAYOUT_PRESENT_SRC_KHR.
 */
struct wsi_image_create_info {
    VkStructureType sType;
    const void *pNext;
    bool scanout;

    /* if true, the image is a blit source */
    bool blit_src;
#if VK_WSI_WIN32_CONTRACTS
    /* Explicit pitch of a runtime-owned linear scanout allocation. Zero
     * leaves ordinary Vulkan/WSI image layout selection unchanged. */
    uint32_t win32_row_pitch;
#endif
};

struct wsi_win32_memory;

struct wsi_memory_allocate_info {
    VkStructureType sType;
    const void *pNext;
    /**
     * If set, then the driver needs to do implicit synchronization on this BO.
     *
     * For DRM drivers, this flag will only get set before linux 6.0, at which
     * point DMA_BUF_IOCTL_IMPORT_SYNC_FILE was added.
     */
    bool implicit_sync;

    /**
     * If set, then the WSI will attach implicit synchronization's fences to
     * (and reference implicit sync fences from) the dma-buf for this memory, to
     * meet the requirement for implicit synchronization with the window system.
     * This does mean that the kernel BO must be able to participate in implicit
     * sync still when used as part of a non-explicit-synced submit (e.g. by a
     * GL driver in the X server).
     */
    bool dma_buf_sync_file;

#if VK_WSI_WIN32_CONTRACTS
    /* Optional runtime-owned WDDM memory, not a public external handle.
     * The importing driver retains this owner through its callbacks. */
    const struct wsi_win32_memory *win32_memory;
    bool *win32_imported;
    /* Read only for a v2 displayable owner. Written on successful import with
     * an allocation belonging to the ICD's submitting device. */
    uint32_t *win32_written_allocation;
    /* The processor reads every frame from this memory. It invalidates the
     * mapped range each time, so that the driver can choose memory which is
     * faster to read than what its memory types promise. */
    bool win32_cpu_reads;
#endif
};

/* To be chained into VkSurfaceCapabilities2KHR */
struct wsi_surface_supported_counters {
   VkStructureType sType;
   const void *pNext;

   VkSurfaceCounterFlagsEXT supported_surface_counters;

};

/* This is guaranteed to not collide with anything because it's in the
 * VK_KHR_swapchain namespace but not actually used by the extension.
 */
#define VK_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA \
   (VkStructureType)1000001002
#define VK_STRUCTURE_TYPE_WSI_MEMORY_ALLOCATE_INFO_MESA \
   (VkStructureType)1000001003
#define VK_STRUCTURE_TYPE_WSI_SURFACE_SUPPORTED_COUNTERS_MESA \
   (VkStructureType)1000001005

#define VK_STRUCTURE_TYPE_WSI_IMAGE_CREATE_INFO_MESA_cast \
   struct wsi_image_create_info
#define VK_STRUCTURE_TYPE_WSI_MEMORY_ALLOCATE_INFO_MESA_cast \
   struct wsi_memory_allocate_info
#define VK_STRUCTURE_TYPE_WSI_SURFACE_SUPPORTED_COUNTERS_MESA_cast \
   struct wsi_surface_supported_counters

#if VK_WSI_WIN32_CONTRACTS
/* Private tgd3d/NVK contract. Handles belong to NVK's submitting device and
 * their VkDeviceMemory owners outlive actual GPU completion. The runtime
 * copies the inline array; it never retains the caller's stack pointer. */
#define WSI_WIN32_MAX_WRITTEN_PRIMARIES 16u
struct wsi_win32_written_primaries {
   VkStructureType sType;
   const void *pNext;
   uint32_t version;
   uint32_t count;
   uint32_t allocations[WSI_WIN32_MAX_WRITTEN_PRIMARIES];
};
#define VK_STRUCTURE_TYPE_WSI_WIN32_WRITTEN_PRIMARIES_MESA (VkStructureType)1000001007
#define VK_STRUCTURE_TYPE_WSI_WIN32_WRITTEN_PRIMARIES_MESA_cast struct wsi_win32_written_primaries

struct wsi_win32_runtime;
struct wsi_win32_runtime_device_info {
   VkStructureType sType;
   const void *pNext;
   const struct wsi_win32_runtime *runtime;
   bool *accepted;
};
#define VK_STRUCTURE_TYPE_WSI_WIN32_RUNTIME_DEVICE_INFO_MESA (VkStructureType)1000001008
#define VK_STRUCTURE_TYPE_WSI_WIN32_RUNTIME_DEVICE_INFO_MESA_cast struct wsi_win32_runtime_device_info

struct wsi_win32_runtime_fence_import {
   VkStructureType sType;
   const void *pNext;
   uint32_t version;
   void *device_cookie;
   void *fence_token;
};
#define VK_STRUCTURE_TYPE_WSI_WIN32_RUNTIME_FENCE_IMPORT_MESA (VkStructureType)1000001009
#define VK_STRUCTURE_TYPE_WSI_WIN32_RUNTIME_FENCE_IMPORT_MESA_cast struct wsi_win32_runtime_fence_import
#endif

/* In-tree GM20B pixel-frequency rasterization with UAVs only. The public
 * Vulkan pipeline stays single-sampled and no attachments can be bound. A paired frontend first queries the
 * available raster sample counts on its selected physical device. */
struct nvk_tir_properties {
   VkStructureType sType;
   void *pNext;
   VkSampleCountFlags rasterSamples;
};
#define VK_STRUCTURE_TYPE_NVK_TIR_PROPERTIES_MESA (VkStructureType)1000001010
#define VK_STRUCTURE_TYPE_NVK_TIR_PROPERTIES_MESA_cast struct nvk_tir_properties

struct nvk_tir_rendering_info {
   VkStructureType sType;
   const void *pNext;
   VkSampleCountFlagBits rasterSamples;
};
#define VK_STRUCTURE_TYPE_NVK_TIR_RENDERING_INFO_MESA (VkStructureType)1000001011
#define VK_STRUCTURE_TYPE_NVK_TIR_RENDERING_INFO_MESA_cast struct nvk_tir_rendering_info

/* Separate query: do not extend the size of the published UAV-only query.
 * A nonzero mask additionally permits nvk_tir_rendering_info with one or
 * more single-sample color views, no depth/stencil, and no resolve. The
 * frontend supplies pixel-frequency shaders and an output-sample mask. */
struct nvk_tir_color_properties {
   VkStructureType sType;
   void *pNext;
   VkSampleCountFlags rasterSamples;
};
#define VK_STRUCTURE_TYPE_NVK_TIR_COLOR_PROPERTIES_MESA (VkStructureType)1000001015
#define VK_STRUCTURE_TYPE_NVK_TIR_COLOR_PROPERTIES_MESA_cast struct nvk_tir_color_properties

/* Forced raster1 with multisampled storage is a separate contract. Adding
 * bit1 to rasterSamples above would change the meaning for older frontends,
 * which did not distinguish ForcedSampleCount0 from1. */
struct nvk_tir_msrt_properties {
   VkStructureType sType;
   void *pNext;
   VkSampleCountFlags storageSamples;
   VkBool32 typedResolve;
};
#define VK_STRUCTURE_TYPE_NVK_TIR_MSRT_PROPERTIES_MESA (VkStructureType)1000001016
#define VK_STRUCTURE_TYPE_NVK_TIR_MSRT_PROPERTIES_MESA_cast struct nvk_tir_msrt_properties

/* D3D resolves a typeless allocation using the specified typed format.
 * Keep the normal meta resolve ownership and state restoration; only its
 * view interpretation differs from VkImage::format. */
struct nvk_resolve_format_info {
   VkStructureType sType;
   const void *pNext;
   VkFormat format;
};
#define VK_STRUCTURE_TYPE_NVK_RESOLVE_FORMAT_INFO_MESA (VkStructureType)1000001017
#define VK_STRUCTURE_TYPE_NVK_RESOLVE_FORMAT_INFO_MESA_cast struct nvk_resolve_format_info

/* Device-scoped, synchronous updates for the in-tree tgd3d frontend.
 * The receiver consumes the complete packet before returning. */
#define NVK_TGD3D_STATE_VERSION 1u
#define NVK_TGD3D_STATE_RASTER_BIT 1u
struct nvk_tgd3d_raster_state {
   uint32_t version, size, groups;
   uint32_t cull_mode, front_face, polygon_mode;
   uint32_t depth_bias_enable, depth_clamp_enable, depth_clip_enable;
   float depth_bias, depth_bias_clamp, slope_bias;
};
typedef VkBool32 (VKAPI_PTR *PFN_nvk_tgd3d_set_raster_state)(
   VkDevice owner, VkCommandBuffer command, uint32_t size, const void *packet);
struct nvk_tgd3d_state_api {
   uint32_t version, size, groups;
   VkDevice owner;
   PFN_nvk_tgd3d_set_raster_state set_raster;
};
struct nvk_tgd3d_state_query {
   VkStructureType sType;
   const void *pNext;
   struct nvk_tgd3d_state_api *api;
};
#define VK_STRUCTURE_TYPE_NVK_TGD3D_STATE_QUERY_MESA (VkStructureType)1000001013
#define VK_STRUCTURE_TYPE_NVK_TGD3D_STATE_QUERY_MESA_cast struct nvk_tgd3d_state_query

/* A separate query preserves the published raster v1 contract. */
#define NVK_TGD3D_STATE_DEPTH_STENCIL_BIT 2u
#define NVK_TGD3D_STATE_SINGLE_BLEND_BIT 4u
struct nvk_tgd3d_depth_stencil_state {
   uint32_t version, size, groups;
   uint32_t depth_test, depth_write, depth_compare, stencil_test;
   uint32_t front[4], back[4]; /* fail, pass, depth fail, compare */
   uint32_t read_mask, write_mask, reference;
};
struct nvk_tgd3d_single_blend_state {
   uint32_t version, size, groups;
   uint32_t logic_enable, logic_op, coverage_enable;
   float constants[4];
   uint32_t blend_enable;
   uint32_t equation[6]; /* source/destination/color op, source/destination/alpha op */
   uint32_t write_mask;
};
typedef VkBool32 (VKAPI_PTR *PFN_nvk_tgd3d_set_state)(
   VkDevice owner, VkCommandBuffer command, uint32_t size, const void *packet);
struct nvk_tgd3d_additional_state_api {
   uint32_t version, size, groups;
   VkDevice owner;
   PFN_nvk_tgd3d_set_state set_depth_stencil, set_single_blend;
};
struct nvk_tgd3d_additional_state_query {
   VkStructureType sType;
   const void *pNext;
   struct nvk_tgd3d_additional_state_api *api;
};
#define VK_STRUCTURE_TYPE_NVK_TGD3D_ADDITIONAL_STATE_QUERY_MESA (VkStructureType)1000001014
#define VK_STRUCTURE_TYPE_NVK_TGD3D_ADDITIONAL_STATE_QUERY_MESA_cast struct nvk_tgd3d_additional_state_query

/* Matched in-tree D3D frontend only. The callback copies a freshly compiled
 * program synchronously and returns an ordinary device-owned shader object.
 * No shader object or address is transferable across devices. */
struct tgd3d_gm20b_program;
#define NVK_TGD3D_GM20B_SHADER_VERSION 2u
typedef VkResult (VKAPI_PTR *PFN_nvk_tgd3d_gm20b_shader)(
   VkDevice device, const struct tgd3d_gm20b_program *program, VkShaderEXT *out);
struct nvk_tgd3d_gm20b_shader_api {
   uint32_t version, size, program_size;
   VkDevice owner;
   PFN_nvk_tgd3d_gm20b_shader upload;
};
struct nvk_tgd3d_gm20b_shader_query {
   VkStructureType sType;
   const void *pNext;
   struct nvk_tgd3d_gm20b_shader_api *api;
};
#define VK_STRUCTURE_TYPE_NVK_TGD3D_GM20B_SHADER_QUERY_MESA (VkStructureType)1000001021
#define VK_STRUCTURE_TYPE_NVK_TGD3D_GM20B_SHADER_QUERY_MESA_cast struct nvk_tgd3d_gm20b_shader_query

/* Resource bindings of the in-tree tgd3d frontend.
 *
 * Direct3D changes a few buffers and views between draws.  Vulkan describes
 * that with a new descriptor set: allocate it, write everything the shaders
 * use whether it changed or not, bind it.  These entry points take just the
 * words which changed.  Like the queries above, this one is separate so that
 * the published contracts stay as they are; an implementation leaves the
 * structure untouched if it does not support it, and the frontend then uses
 * descriptor sets.
 *
 * All entry points are externally synchronized like the Vulkan commands they
 * replace, do not fail and do not validate their arguments.  Objects must
 * outlive the command buffer as if they were used through a descriptor set.
 *
 * Constant buffers: the pipeline layout has a push descriptor set layout at
 * index "set" which only holds uniform buffers with one descriptor each, so
 * that binding n is slot n.  It may hold NVK_TGD3D_MAX_CONSTANT_BUFFERS, more
 * than maxPushDescriptors.  Setting a slot has the semantics of pushing its
 * descriptor.  As soon as any slot was set in a command buffer, those which
 * never were read as zero.
 *
 * Handles: a set layout created with nvk_tgd3d_handle_set_info describes up
 * to NVK_TGD3D_MAX_HANDLES samplers and sampled images or uniform texel
 * buffers (both use VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE), one descriptor each,
 * without gaps in the binding numbers.  There are no descriptor sets with
 * such a layout.  Instead, handle n of the command buffer is binding n of
 * whatever such layout a graphics shader was created with.  Handles are
 * undefined at the start of a command buffer and are not affected by binding
 * pipeline layouts.  A handle identifies its object until that is destroyed;
 * zero is the null descriptor.
 */
#define NVK_TGD3D_BINDING_VERSION 1u
#define NVK_TGD3D_MAX_CONSTANT_BUFFERS 80u
#define NVK_TGD3D_MAX_HANDLES 256u
struct nvk_tgd3d_handle_set_info {
   VkStructureType sType;
   const void *pNext;
};
#define VK_STRUCTURE_TYPE_NVK_TGD3D_HANDLE_SET_INFO_MESA (VkStructureType)1000001018
#define VK_STRUCTURE_TYPE_NVK_TGD3D_HANDLE_SET_INFO_MESA_cast struct nvk_tgd3d_handle_set_info

struct nvk_tgd3d_constant_buffer {
   uint64_t address; /* aligned to minUniformBufferOffsetAlignment */
   uint32_t size;    /* zero if nothing is bound */
   uint32_t slot;
};
typedef void (VKAPI_PTR *PFN_nvk_tgd3d_set_constant_buffers)(
   VkCommandBuffer command, uint32_t set, uint32_t count,
   const struct nvk_tgd3d_constant_buffer *buffers);
typedef void (VKAPI_PTR *PFN_nvk_tgd3d_set_handles)(
   VkCommandBuffer command, uint32_t first, uint32_t count,
   const uint32_t *handles);
struct nvk_tgd3d_binding_api {
   uint32_t version, size;
   VkDevice owner;
   PFN_nvk_tgd3d_set_constant_buffers set_constant_buffers;
   PFN_nvk_tgd3d_set_handles set_handles;
   uint64_t (VKAPI_PTR *get_buffer_address)(VkBuffer buffer);
   uint32_t (VKAPI_PTR *get_image_handle)(VkImageView view);
   uint32_t (VKAPI_PTR *get_texel_buffer_handle)(VkBufferView view);
   uint32_t (VKAPI_PTR *get_sampler_handle)(VkSampler sampler);
};
struct nvk_tgd3d_binding_query {
   VkStructureType sType;
   const void *pNext;
   struct nvk_tgd3d_binding_api *api;
};
#define VK_STRUCTURE_TYPE_NVK_TGD3D_BINDING_QUERY_MESA (VkStructureType)1000001019
#define VK_STRUCTURE_TYPE_NVK_TGD3D_BINDING_QUERY_MESA_cast struct nvk_tgd3d_binding_query

/* Borrow live recorder fields only between Begin and End. The frontend
 * never holds a pointer to a packet over an intervening call. The writer
 * and limit fields themselves stay in the command object across splits.
 * One DDI lock protects both the state changes and command emission. */
#define NVK_TGD3D_GM20B_DRAW_VERSION 3u
#define NVK_TGD3D_GM20B_DYNAMIC_WORDS 3u
struct nvk_tgd3d_gm20b_writer {
   uint32_t **cursor;
   uint32_t *const *bound;
   const uint32_t *dynamic;
   const VkShaderStageFlags *shaders;
   const uint32_t *descriptors;
   const VkResult *result;
   uint32_t **limit;
   uint32_t **last;
};
typedef void (VKAPI_PTR *PFN_nvk_tgd3d_gm20b_bind_writer)(
   VkDevice owner, VkCommandBuffer command, struct nvk_tgd3d_gm20b_writer *writer);
/* Flush pending graphics state without emitting or reserving a draw.
 * All push memory positions must be reloaded after this call. */
typedef void (VKAPI_PTR *PFN_nvk_tgd3d_gm20b_prepare)(VkCommandBuffer command);
struct nvk_tgd3d_gm20b_draw_api {
   uint32_t version, size;
   VkDevice owner;
   uint32_t draw, draw_indexed;
   PFN_nvk_tgd3d_gm20b_bind_writer bind;
   PFN_nvk_tgd3d_gm20b_prepare prepare;
};
struct nvk_tgd3d_gm20b_draw_query {
   VkStructureType sType;
   const void *pNext;
   struct nvk_tgd3d_gm20b_draw_api *api;
};
#define VK_STRUCTURE_TYPE_NVK_TGD3D_GM20B_DRAW_QUERY_MESA (VkStructureType)1000001020
#define VK_STRUCTURE_TYPE_NVK_TGD3D_GM20B_DRAW_QUERY_MESA_cast struct nvk_tgd3d_gm20b_draw_query

/* Render passes which the frontend records itself, state and all, in the words
 * of GM20B.  They go right into NVK's command buffer, by way of the writer
 * above, or into memory of the frontend which the command buffer takes over
 * later.  NVK also tells what it knows about its own objects.
 *
 * The state of the 3D engine belongs to whoever has used it last.  take() makes
 * it the frontend's, and says whether it was already.  If not, nothing is known
 * about any register.  NVK takes it back by itself where a render pass begins,
 * also one of its own for a copy, and then starts from nothing as well: what
 * was bound for draws before is gone, as after vkCmdExecuteCommands().  Copies
 * and fills in compute shaders or by the copy engine, dispatches, barriers and
 * queries do not touch what the frontend has set.
 *
 * The frontend can give memory of its own to images and buffers, too.  It gets
 * that from the kernel by itself, and maps it into the address space which both
 * of them share.
 *
 * And it can submit words to the queue without a command buffer: on a context
 * of the runtime's, which the frontend itself has created for the queue, see
 * struct wsi_win32_runtime.
 *
 * What the pointers below lead to lives as long as the object asked about.
 */
#define NVK_TGD3D_NATIVE_VERSION 7u
/* A view as a render target: the words of SET_COLOR_TARGET_A to _LAYER and
 * SET_COLOR_COMPRESSION, or those of SET_ZT_A to _LAYER and SET_Z_COMPRESSION.
 * The number of layers is missing in both. */
#define NVK_TGD3D_NATIVE_TARGET_WORDS 10u
/* The constant buffers of a stage of the hardware: the root table, the data of
 * the shader, and from the third one on what is bound to descriptor set 0.
 * Binding n of that has the same place in all shaders which read it. */
#define NVK_TGD3D_NATIVE_FIRST_BINDING 2u
#define NVK_TGD3D_NATIVE_BINDINGS 14u
static inline uint32_t
nvk_tgd3d_native_buffer(uint32_t binding)
{
   return NVK_TGD3D_NATIVE_FIRST_BINDING + binding % NVK_TGD3D_NATIVE_BINDINGS;
}
struct nvk_tgd3d_native_shader {
   /* Methods.  Those from `count` to `last_count` are for the last stage before
    * the rasterizer.  Shaders with the same `setup` have all but the program
    * and the number of registers in common in the first part, and those with the
    * same `last_setup` the second one.  Zero is always different. */
   const uint32_t *words;
   uint64_t setup, last_setup;
   uint64_t data_address;    /* for constant buffer 1, unless the size is 0 */
   uint32_t data_size, program;
   uint16_t count, last_count;
   uint8_t registers;
   /* What a vertex shader asks about a draw.  Of these only NVK's macros for
    * draws take care: the number of a vertex or the first one, and the first
    * instance.  The hardware by itself fetches the right vertices. */
#define NVK_TGD3D_NATIVE_READS_VERTEX 1u
#define NVK_TGD3D_NATIVE_READS_INSTANCE 2u
   uint8_t draw_parameters;
};
/* A level of an image as the copy engine takes it.  That counts in elements,
 * which are compressed blocks, or samples, or else the texels themselves. */
struct nvk_tgd3d_native_level {
   uint64_t address;                    /* of the first layer */
   uint64_t layer_stride;               /* in bytes, from one layer to the next */
   uint32_t row_stride, row_elements;   /* from one row to the next, in bytes and in elements */
   uint32_t width, height, depth;
   uint32_t linear;                     /* there are only rows, and no blocks of GOBs */
   uint8_t block_height, block_depth;   /* log2 of the GOBs */
   uint8_t element_bytes;
   uint8_t samples_x, samples_y;        /* so many elements are a texel, or */
   uint8_t texels_x, texels_y;          /* so many texels an element */
};
/* What an image takes: one mapping of so many bytes. */
struct nvk_tgd3d_native_memory {
   uint64_t size, alignment;
   uint32_t kind;                       /* of its page table entries */
};
/* What a submission to a queue takes which NVK has no part in. */
struct nvk_tgd3d_native_queue {
   void *context;                       /* from create_context(), null if it is not the runtime's */
   uint64_t address;                    /* what such a submission names as its commands */
   /* This has another value than before the last call of prepare() if there is
    * something for NVK to do first.  Any thread can change it at any time, but
    * before anybody can use the object which is the reason. */
   const uint64_t *work;
};
struct nvk_tgd3d_native_api {
   uint32_t version, size;
   VkDevice owner;
   uint32_t macros, scratches;          /* NVK_MME_COUNT, NVK_MME_NUM_SCRATCH of the frontend */
   uint32_t handles, sample_locations;  /* offsets in constant buffer 0 */
   uint64_t zero_page;
   uint64_t first_address, end_address; /* the GPU can use what is in between */
   /* Null if only NVK can bind this shader or draw into this view. */
   const struct nvk_tgd3d_native_shader *(VKAPI_PTR *get_shader)(VkShaderEXT shader);
   const uint32_t *(VKAPI_PTR *get_target)(VkImageView view);
   /* The same words for the layers of a level from this one on, without a view,
    * also for what only is a destination of transfers. False if it has none. */
   VkBool32 (VKAPI_PTR *get_image_target)(VkImage image, VkFormat format, uint32_t level, uint32_t layer,
                                          uint32_t *words);
   /* The parts of SET_VERTEX_ATTRIBUTE_A which depend on the format, or 0. */
   uint32_t (VKAPI_PTR *get_vertex_format)(VkDevice device, VkFormat format);
   /* False if only NVK can copy from and to this image. */
   VkBool32 (VKAPI_PTR *get_level)(VkImage image, uint32_t level, struct nvk_tgd3d_native_level *info);
   /* False if only vkAllocateMemory() has the right memory for this image. */
   VkBool32 (VKAPI_PTR *get_memory)(VkImage image, struct nvk_tgd3d_native_memory *info);
   /* Instead of vkBindImageMemory() and vkBindBufferMemory(): they begin at
    * this address, and there is memory for all of them until they are gone. */
   void (VKAPI_PTR *place_image)(VkImage image, uint64_t address);
   VkResult (VKAPI_PTR *place_buffer)(VkBuffer buffer, uint64_t address);
   VkBool32 (VKAPI_PTR *take)(VkCommandBuffer command);
   /* Room for up to 512 words of the 3D engine at the writer's cursor.  There
    * always is some, even if the command buffer has run out of memory. */
   void (VKAPI_PTR *reserve)(VkCommandBuffer command, uint32_t words);
   /* Continues with up to NVK_TGD3D_NATIVE_PIECE words which are somewhere else.
    * They are whole packets, and if there are any of the copy engine it has
    * finished its work with the last one.  Nobody may change them before the
    * command buffer has been submitted, once. */
   void (VKAPI_PTR *append)(VkCommandBuffer command, uint32_t *words, uint32_t count, uint32_t flags);
#define NVK_TGD3D_NATIVE_PIECE 16384u
   /* The submission may write into the 32 bytes in front of the words. */
#define NVK_TGD3D_NATIVE_HEADER 1u
   /* They are a beginning of their own.  The command buffer drops everything it
    * has so far, and gets nothing from NVK after this either. */
#define NVK_TGD3D_NATIVE_ALONE 2u
   /* False if only vkQueueSubmit2() can submit to this queue. */
   VkBool32 (VKAPI_PTR *get_queue)(VkQueue queue, struct nvk_tgd3d_native_queue *info);
   /* What vkQueueSubmit2() does before it submits a command buffer: larger
    * tables of descriptors, other memory for the local variables of shaders,
    * and waiting for uploads. */
   VkResult (VKAPI_PTR *prepare)(VkQueue queue);
};
struct nvk_tgd3d_native_query {
   VkStructureType sType;
   const void *pNext;
   struct nvk_tgd3d_native_api *api;
};
#define VK_STRUCTURE_TYPE_NVK_TGD3D_NATIVE_QUERY_MESA (VkStructureType)1000001022
#define VK_STRUCTURE_TYPE_NVK_TGD3D_NATIVE_QUERY_MESA_cast struct nvk_tgd3d_native_query

/* The Windows tgd3d frontend supplies this marker when it creates its
 * embedded NVK instance. NVK uses it to attribute device telemetry.
 */
struct nvk_embedded_instance_info {
    VkStructureType sType;
    const void *pNext;
    bool allow_experimental_device;
};

#define VK_STRUCTURE_TYPE_NVK_EMBEDDED_INSTANCE_INFO_MESA \
   (VkStructureType)1000001006
#define VK_STRUCTURE_TYPE_NVK_EMBEDDED_INSTANCE_INFO_MESA_cast \
   struct nvk_embedded_instance_info

/**
 * Pseudo-extension struct that may be chained into VkRenderingAttachmentInfo
 * to indicate an initial layout for the attachment.  This is only allowed if
 * all of the following conditions are met:
 *
 *    1. VkRenderingAttachmentInfo::loadOp == LOAD_OP_CLEAR
 *
 *    2. VkRenderingInfo::renderArea is the entire image view LOD
 *
 *    3. For 3D image attachments, VkRenderingInfo::viewMask == 0 AND
 *       VkRenderingInfo::layerCount references the entire bound image view
 *       OR VkRenderingInfo::viewMask is dense (no holes) and references the
 *       entire bound image view.  (2D and 2D array images have no such
 *       requirement.)
 *
 * If this struct is included in the pNext chain of a
 * VkRenderingAttachmentInfo, the driver is responsible for transitioning the
 * bound region of the image from
 * VkRenderingAttachmentInitialLayoutInfoMESA::initialLayout to
 * VkRenderingAttachmentInfo::imageLayout prior to rendering.
 */
typedef struct VkRenderingAttachmentInitialLayoutInfoMESA {
    VkStructureType    sType;
    const void*        pNext;

    /** Initial layout of the attachment */
    VkImageLayout      initialLayout;
} VkRenderingAttachmentInitialLayoutInfoMESA;

#define VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INITIAL_LAYOUT_INFO_MESA \
   (VkStructureType)1000044901
#define VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INITIAL_LAYOUT_INFO_MESA_cast \
   VkRenderingAttachmentInitialLayoutInfoMESA


struct nir_shader;

typedef struct VkPipelineShaderStageNirCreateInfoMESA {
   VkStructureType sType;
   const void *pNext;
   struct nir_shader *nir;
} VkPipelineShaderStageNirCreateInfoMESA;

#define VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA \
   (VkStructureType)1000290001

#define VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_NIR_CREATE_INFO_MESA_cast \
   VkPipelineShaderStageNirCreateInfoMESA


static const VkPipelineCreateFlagBits2
   VK_PIPELINE_CREATE_2_UNALIGNED_DISPATCH_BIT_MESA = 0x20000000000ull;


#define VK_SHADER_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_MESA 0x00080000
#define VK_SHADER_CREATE_UNALIGNED_DISPATCH_BIT_MESA               0x00100000

#ifdef __cplusplus
}
#endif

#endif /* VK_INTERNAL_EXTS_H */
