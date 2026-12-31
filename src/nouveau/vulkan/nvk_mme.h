/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#ifndef NVK_MME_H
#define NVK_MME_H 1

#include "mme_builder.h"
#include "nvk_mme_slots.h"
#include "nvk_private.h"

#include "nak.h"

struct nv_device_info;
struct nv_push;

static_assert(NVK_MME_VIEWPORTS == NVK_MAX_VIEWPORTS,
              "There are scratch registers for each viewport");

#define NVK_SET_MME_SCRATCH(S) (0x3400 + (NVK_MME_SCRATCH_##S) * 4)

static inline void
_nvk_mme_load_scratch_to(struct mme_builder *b, struct mme_value val,
                         enum nvk_mme_scratch scratch)
{
   mme_state_to(b, val, 0x3400 + scratch * 4);
}
#define nvk_mme_load_scratch_to(b, v, S) \
   _nvk_mme_load_scratch_to(b, v, NVK_MME_SCRATCH_##S)

static inline struct mme_value
_nvk_mme_load_scratch(struct mme_builder *b, enum nvk_mme_scratch scratch)
{
   struct mme_value val = mme_alloc_reg(b);
   _nvk_mme_load_scratch_to(b, val, scratch);
   return val;
}
#define nvk_mme_load_scratch(b, S) \
   _nvk_mme_load_scratch(b, NVK_MME_SCRATCH_##S)

#define nvk_mme_load_scratch_arr(b, S, i) \
   _nvk_mme_load_scratch(b, NVK_MME_SCRATCH_##S + i)

static inline void
_nvk_mme_store_scratch(struct mme_builder *b, enum nvk_mme_scratch scratch,
                       struct mme_value data)
{
   mme_mthd(b, 0x3400 + scratch * 4);
   mme_emit(b, data);
}
#define nvk_mme_store_scratch(b, S, v) \
   _nvk_mme_store_scratch(b, NVK_MME_SCRATCH_##S, v)

static inline void
_nvk_mme_load_to_scratch(struct mme_builder *b, enum nvk_mme_scratch scratch)
{
   struct mme_value val = mme_load(b);
   _nvk_mme_store_scratch(b, scratch, val);
   mme_free_reg(b, val);
}
#define nvk_mme_load_to_scratch(b, S) \
   _nvk_mme_load_to_scratch(b, NVK_MME_SCRATCH_##S)

#define NVK_MME_VAL_MASK(val, mask) ((uint32_t)val) | (((uint32_t)mask) << 16)

static inline uint32_t
nvk_mme_val_mask(uint16_t val, uint16_t mask)
{
   /* If there are bits in val which aren't in mask, it's probably a
    * programming error on the CPU side.  nvk_mme_set_masked() will still
    * work in this case but it's worth an assert.
    */
   assert(!(val & ~mask));

   return ((uint32_t)val) | (((uint32_t)mask) << 16);
}

/* This is a common pattern in NVK.  The input val_mask is a value plus a mask
 * where the top 16 bits are mask and the bottom 16 bits are data.  src is
 * copied and the bits in the mask are replaced by the corresponding value
 * bits in val_mask.
 */
static inline struct mme_value
nvk_mme_set_masked(struct mme_builder *b, struct mme_value src,
                   struct mme_value val_mask)
{
   struct mme_value mask = mme_merge(b, mme_zero(), val_mask, 0, 16, 16);
   struct mme_value val = mme_and_not(b, src, mask);

   /* Re-use the mask reg for val_mask & mask */
   mme_and_to(b, mask, val_mask, mask);
   mme_or_to(b, val, val, mask);
   mme_free_reg(b, mask);

   return val;
}

static void
_nvk_mme_spill(struct mme_builder *b, enum nvk_mme_scratch scratch,
               struct mme_value val)
{
   if (val.type == MME_VALUE_TYPE_REG) {
      _nvk_mme_store_scratch(b, scratch, val);
      mme_free_reg(b, val);
   }
}
#define nvk_mme_spill(b, S, v) \
   _nvk_mme_spill(b, NVK_MME_SCRATCH_##S, v)

static void
_nvk_mme_unspill(struct mme_builder *b, enum nvk_mme_scratch scratch,
                 struct mme_value val)
{
   if (val.type == MME_VALUE_TYPE_REG) {
      mme_realloc_reg(b, val);
      _nvk_mme_load_scratch_to(b, val, scratch);
   }
}
#define nvk_mme_unspill(b, S, v) \
   _nvk_mme_unspill(b, NVK_MME_SCRATCH_##S, v)

typedef void (*nvk_mme_builder_func)(struct mme_builder *b);

uint32_t *nvk_build_mme(const struct nv_device_info *devinfo,
                        enum nvk_mme mme, size_t *size_out);
bool nvk_push_mme_programs(struct nv_push *push,
                           const struct nv_device_info *devinfo,
                           bool allow_privileged);

void nvk_mme_select_cb0(struct mme_builder *b);
void nvk_mme_bind_cbuf_desc(struct mme_builder *b);
void nvk_mme_clear(struct mme_builder *b);
void nvk_mme_update_window_clip(struct mme_builder *b);
void nvk_mme_bind_ib(struct mme_builder *b);
void nvk_mme_bind_vb(struct mme_builder *b);
void nvk_mme_set_vb_enables(struct mme_builder *b);
void nvk_mme_set_vb_stride(struct mme_builder *b);
void nvk_mme_set_tess_params(struct mme_builder *b);
void nvk_mme_set_shading_rate_control(struct mme_builder *b);
void nvk_mme_set_anti_alias(struct mme_builder *b);
void nvk_mme_draw(struct mme_builder *b);
void nvk_mme_draw_indexed(struct mme_builder *b);
void nvk_mme_draw_indirect(struct mme_builder *b);
void nvk_mme_draw_indexed_indirect(struct mme_builder *b);
void nvk_mme_draw_indirect_count(struct mme_builder *b);
void nvk_mme_draw_indexed_indirect_count(struct mme_builder *b);
void nvk_mme_begin_cond_render(struct mme_builder *b);
void nvk_mme_add_cs_invocations(struct mme_builder *b);
void nvk_mme_dispatch_indirect(struct mme_builder *b);
void nvk_mme_write_cs_invocations(struct mme_builder *b);
void nvk_mme_xfb_counter_load(struct mme_builder *b);
void nvk_mme_xfb_draw_indirect(struct mme_builder *b);
void nvk_mme_set_priv_reg(struct mme_builder *b);
void nvk_mme_set_write_mask(struct mme_builder *b);
void nvk_mme_set_conservative_raster_state(struct mme_builder *b);
void nvk_mme_set_viewport_min_max_z(struct mme_builder *b);
void nvk_mme_set_z_clamp(struct mme_builder *b);
void nvk_mme_set_statistics_counters(struct mme_builder *b);
void nvk_mme_draw_mesh(struct mme_builder *b);
void nvk_mme_draw_mesh_indirect(struct mme_builder *b);
void nvk_mme_draw_mesh_indirect_count(struct mme_builder *b);

uint32_t nvk_mme_tess_params(mesa_shader_stage stage,
                             enum nak_ts_domain domain,
                             enum nak_ts_spacing spacing,
                             bool ccw, bool point_mode);
uint32_t nvk_mme_anti_alias_min_sample_shading(float mss);
uint32_t nvk_mme_shading_rate_control_sample_shading(bool sample_shading);

struct nvk_mme_mthd_data {
   uint16_t mthd;
   uint32_t data;
};

#define NVK_MME_MTHD_DATA_END ((struct nvk_mme_mthd_data) { 0, 0 })

struct nvk_mme_test_case {
   const struct nvk_mme_mthd_data *init;
   const uint32_t *params;
   const struct nvk_mme_mthd_data *expected;
   void (*check)(const struct nv_device_info *devinfo,
                 const struct nvk_mme_test_case *test,
                 const struct nvk_mme_mthd_data *results);
};

extern const struct nvk_mme_test_case nvk_mme_clear_tests[];
extern const struct nvk_mme_test_case nvk_mme_bind_vb_tests[];
extern const struct nvk_mme_test_case nvk_mme_set_tess_params_tests[];
extern const struct nvk_mme_test_case nvk_mme_set_shading_rate_control_tests[];
extern const struct nvk_mme_test_case nvk_mme_set_anti_alias_tests[];
extern const struct nvk_mme_test_case nvk_mme_set_statistics_counters_tests[];

void nvk_test_all_mmes(const struct nv_device_info *devinfo);

#endif /* NVK_MME_H */
