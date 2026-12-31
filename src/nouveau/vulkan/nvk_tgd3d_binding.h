/* SPDX-License-Identifier: MIT */
#ifndef NVK_TGD3D_BINDING_H
#define NVK_TGD3D_BINDING_H

#include "vk_internal_exts.h"

struct nvk_device;

void nvk_tgd3d_negotiate_gm20b_shader(struct nvk_device *dev,
                                      const struct nvk_tgd3d_gm20b_shader_query *query);

void nvk_tgd3d_negotiate_binding(struct nvk_device *dev,
                                 const struct nvk_tgd3d_binding_query *query);

void nvk_tgd3d_negotiate_gm20b_draw(struct nvk_device *dev,
                                    const struct nvk_tgd3d_gm20b_draw_query *query);

#endif
