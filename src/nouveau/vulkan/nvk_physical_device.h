/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#ifndef NVK_PHYSICAL_DEVICE_H
#define NVK_PHYSICAL_DEVICE_H 1

#include "nvk_private.h"

#include "nvk_debug.h"
#include "nv_device_info.h"

#include "vk_physical_device.h"
#include "vk_sync.h"

#include "wsi_common.h"

#include <sys/types.h>

struct nak_compiler;
struct nvk_instance;
struct nvk_physical_device;
struct nvkmd_pdev;

struct nvk_queue_family {
   VkQueueFlags queue_flags;
   uint32_t queue_count;
   VkQueueGlobalPriority max_priority;
};

struct nvk_memory_heap {
   uint64_t size;
   uint64_t used;
   VkMemoryHeapFlags flags;
   uint64_t (*available)(struct nvk_physical_device *pdev);
};

struct nvk_physical_device {
   struct vk_physical_device vk;
   struct nv_device_info info;
   enum nvk_debug debug_flags;
   bool ssbo_align_4b;

   struct nvkmd_pdev *nvkmd;

   struct nak_compiler *nak;
   struct wsi_device wsi_device;

   uint8_t device_uuid[VK_UUID_SIZE];

   // TODO: add mapable VRAM heap if possible
   struct nvk_memory_heap mem_heaps[3];
   VkMemoryType mem_types[3];
   uint8_t mem_heap_count;
   uint8_t mem_type_count;

   struct nvk_queue_family queue_families[3];
   uint8_t queue_family_count;
};

/* The Windows driver only gets adapters with these classes.  With constants
 * the compiler can leave out checks and the code for other GPUs, which matters
 * for commands which are recorded thousands of times per frame.  See
 * nvk_create_physical_device_from_nvkmd() for the check.
 */
#if NVK_WDDM_STREAM
#define NVK_FIXED_CLS_ENG3D 0xB197 /* MAXWELL_B */
#define NVK_FIXED_CLS_COMPUTE 0xB1C0 /* MAXWELL_COMPUTE_B */
#endif

/** 3D class for code which records commands or writes descriptors
 *
 * MME builders take the class they are asked for.
 */
static inline uint16_t
nvk_cls_eng3d(const struct nv_device_info *info)
{
#ifdef NVK_FIXED_CLS_ENG3D
   assert(info->cls_eng3d == NVK_FIXED_CLS_ENG3D);
   return NVK_FIXED_CLS_ENG3D;
#else
   return info->cls_eng3d;
#endif
}

static inline uint16_t
nvk_cls_compute(const struct nv_device_info *info)
{
#ifdef NVK_FIXED_CLS_COMPUTE
   assert(info->cls_compute == NVK_FIXED_CLS_COMPUTE);
   return NVK_FIXED_CLS_COMPUTE;
#else
   return info->cls_compute;
#endif
}

static inline uint32_t
nvk_min_cbuf_alignment(const struct nv_device_info *info)
{
   return nvk_cls_eng3d(info) >= 0xC597 /* TURING_A */ ? 64 : 256;
}

VK_DEFINE_HANDLE_CASTS(nvk_physical_device,
   vk.base,
   VkPhysicalDevice,
   VK_OBJECT_TYPE_PHYSICAL_DEVICE)

static inline uint32_t
nvk_use_edb_buffer_views(const struct nvk_physical_device *pdev)
{
   return pdev->debug_flags & NVK_DEBUG_FORCE_EDB_BVIEW;
}

static inline const struct nvk_instance *
nvk_physical_device_instance(const struct nvk_physical_device *pdev)
{
   return (struct nvk_instance *)pdev->vk.instance;
}

#ifndef HAVE_SWITCH_PLATFORM
VkResult nvk_create_drm_physical_device(struct vk_instance *vk_instance,
                                        struct _drmDevice *drm_device,
                                        struct vk_physical_device **pdev_out);
#endif

struct nvkmd_pdev;
VkResult nvk_create_physical_device_from_nvkmd(struct nvk_instance *instance,
                                               struct nvkmd_pdev *nvkmd,
                                               struct vk_physical_device **pdev_out);

void nvk_physical_device_destroy(struct vk_physical_device *vk_device);

VkExtent2D nvk_max_shading_rate(const struct nvk_physical_device *pdev,
                                VkSampleCountFlagBits samples);

#if defined(VK_USE_PLATFORM_WAYLAND_KHR) || \
    defined(VK_USE_PLATFORM_XCB_KHR) || \
    defined(VK_USE_PLATFORM_XLIB_KHR) || \
    defined(VK_USE_PLATFORM_DISPLAY_KHR) || \
    defined(VK_USE_PLATFORM_WIN32_KHR) || \
    defined(VK_USE_PLATFORM_VI_NN)
#define NVK_USE_WSI_PLATFORM
#endif

#endif
