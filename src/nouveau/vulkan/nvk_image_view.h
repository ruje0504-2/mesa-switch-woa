/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#ifndef NVK_IMAGE_VIEW_H
#define NVK_IMAGE_VIEW_H 1

#include "nvk_private.h"

#include "vk_image.h"

#include "nil.h"

struct nvk_device;
struct nvk_image;
struct nvk_image_plane;
struct nvk_physical_device;

/** The words which point the hardware at a color or depth/stencil target
 *
 * They only depend on the image view, except for the number of layers, which
 * is up to the render pass.
 */
struct nvk_render_target {
   uint32_t dw[10];
};

/* Color: SET_COLOR_TARGET_A to SET_COLOR_TARGET_LAYER, SET_COLOR_COMPRESSION */
#define NVK_COLOR_TARGET_LAYERS_DW     6
#define NVK_COLOR_TARGET_COMPRESS_DW   9

/* Depth/stencil: SET_ZT_A to SET_ZT_ARRAY_PITCH, SET_ZT_SIZE_A to
 * SET_ZT_SIZE_C, SET_ZT_LAYER, SET_Z_COMPRESSION.  The size counts layers
 * from the first one of the image.
 */
#define NVK_ZETA_TARGET_SIZE_DW        5
#define NVK_ZETA_TARGET_LAYERS_DW      7
#define NVK_ZETA_TARGET_LAYER_DW       8
#define NVK_ZETA_TARGET_COMPRESS_DW    9

struct nvk_image_view {
   struct vk_image_view vk;

   /** Whether target is valid
    *
    * This takes the usage as an attachment and a tiled image.  How linear
    * images are rendered to depends on the other attachments.
    */
   bool has_target;

   bool separate_zs;

   uint8_t plane_count;
   struct {
      uint8_t image_plane;

      enum nil_sample_layout sample_layout;

      /** Index in the image descriptor table for the sampled image descriptor */
      uint32_t sampled_desc_index;

      /** Index in the image descriptor table for the storage image descriptor */
      uint32_t storage_desc_index;
   } planes[NVK_MAX_IMAGE_PLANES];

   struct nvk_render_target target;

   /* Surface info for Kepler storage images */
   struct nil_su_info su_info;
};

VK_DEFINE_NONDISP_HANDLE_CASTS(nvk_image_view, vk.base, VkImageView,
                               VK_OBJECT_TYPE_IMAGE_VIEW)

struct nvk_image_view_capture {
   union {
      struct {
         uint32_t sampled_desc_index;
         uint32_t storage_desc_index;
      } single_plane;

      struct {
         struct {
            uint32_t desc_index;
         } planes[NVK_MAX_IMAGE_PLANES];
      } ycbcr;
   };
};

VkResult nvk_image_view_init(struct nvk_device *dev,
                             struct nvk_image_view *view,
                             const VkImageViewCreateInfo *pCreateInfo);

void nvk_image_view_finish(struct nvk_device *dev,
                           struct nvk_image_view *view);

/** A plane as a target with zero layers, from this layer on */
void nvk_image_get_color_target(const struct nvk_image *image,
                                const struct nvk_image_plane *plane,
                                VkFormat format, uint32_t mip_level,
                                uint32_t base_array_layer,
                                struct nvk_render_target *target);
/** What a view makes of its image in the same way */
void nvk_image_view_get_zeta_target(const struct nvk_physical_device *pdev,
                                    const struct nvk_image_view *view,
                                    struct nvk_render_target *target);

#endif
