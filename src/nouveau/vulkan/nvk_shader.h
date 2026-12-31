/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#ifndef NVK_SHADER_H
#define NVK_SHADER_H 1

#include "nvk_private.h"
#include "nvk_device_memory.h"

#include "vk_pipeline_cache.h"

#include "nak.h"
#include "nir_defines.h"

#include "vk_internal_exts.h"
#include "vk_shader.h"

struct nak_shader_bin;
struct nvk_device;
struct nvk_physical_device;
struct nvk_pipeline_compilation_ctx;
struct vk_descriptor_set_layout;
struct vk_graphics_pipeline_state;
struct vk_pipeline_cache;
struct vk_pipeline_layout;
struct vk_pipeline_robustness_state;
struct vk_shader_module;

#define GF100_SHADER_HEADER_SIZE (20 * 4)
#define TU102_SHADER_HEADER_SIZE (32 * 4)
#define NVC0_MAX_SHADER_HEADER_SIZE TU102_SHADER_HEADER_SIZE

#define NVK_SHADER_STAGE_VTGM_BITS \
   (VK_SHADER_STAGE_VERTEX_BIT | \
    VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | \
    VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT | \
    VK_SHADER_STAGE_GEOMETRY_BIT | \
    VK_SHADER_STAGE_TASK_BIT_EXT | \
    VK_SHADER_STAGE_MESH_BIT_EXT)

#define NVK_SHADER_STAGE_GRAPHICS_BITS \
   (NVK_SHADER_STAGE_VTGM_BITS | VK_SHADER_STAGE_FRAGMENT_BIT)

static inline mesa_shader_stage
nvk_last_vtgm_shader_stage(VkShaderStageFlags stages)
{
   /* The stages have the order of their bits */
   STATIC_ASSERT(VK_SHADER_STAGE_VERTEX_BIT == 1 << MESA_SHADER_VERTEX);
   STATIC_ASSERT(VK_SHADER_STAGE_GEOMETRY_BIT == 1 << MESA_SHADER_GEOMETRY);
   STATIC_ASSERT(VK_SHADER_STAGE_MESH_BIT_EXT == 1 << MESA_SHADER_MESH);
   return (mesa_shader_stage)
      (util_last_bit(stages & NVK_SHADER_STAGE_VTGM_BITS) - 1);
}

static inline uint32_t
nvk_cbuf_binding_for_stage(mesa_shader_stage stage, bool has_task_shader)
{
   if (stage == MESA_SHADER_MESH && !has_task_shader)
      return MESA_SHADER_VERTEX;
   else if (stage == MESA_SHADER_MESH)
      return MESA_SHADER_TESS_EVAL;
   else if (stage == MESA_SHADER_TASK)
      return MESA_SHADER_VERTEX;

   return stage;
}

enum ENUM_PACKED nvk_cbuf_type {
   NVK_CBUF_TYPE_INVALID = 0,
   NVK_CBUF_TYPE_ROOT_DESC,
   NVK_CBUF_TYPE_SHADER_DATA,
   NVK_CBUF_TYPE_DESC_SET,
   NVK_CBUF_TYPE_DYNAMIC_UBO,
   NVK_CBUF_TYPE_UBO_DESC,
};

PRAGMA_DIAGNOSTIC_PUSH
PRAGMA_DIAGNOSTIC_ERROR(-Wpadded)
struct nvk_cbuf {
   enum nvk_cbuf_type type;
   uint8_t desc_set;
   /* NVK_CBUF_TYPE_DYNAMIC_UBO: Index among the set's dynamic buffers
    * NVK_CBUF_TYPE_UBO_DESC: Index in nvk_descriptor_set_binding::buffers
    * plus nvk_descriptor_set_binding::buffers_start for the kind of set which
    * the layout belongs to, 0 if the CPU doesn't have the descriptor
    */
   uint16_t dynamic_idx;
   uint32_t desc_offset;
};
PRAGMA_DIAGNOSTIC_POP
static_assert(sizeof(struct nvk_cbuf) == 8, "This struct has no holes");

static inline bool
nvk_cbufs_match(const struct nvk_cbuf *a, const struct nvk_cbuf *b)
{
   return memcmp(a, b, sizeof(*a)) == 0;
}

/** Slots before hold the root table and the constant data of the shader */
#define NVK_FIRST_STABLE_CBUF_SLOT 2

/** Granularity at which push constants are tracked and uploaded */
#define NVK_ROOT_PUSH_BLOCK_SIZE 16

/** Parts of the root table in cbuf 0, for instance those a shader reads
 *
 * Whatever a graphics shader reads but is not listed here is sent by whoever
 * changes it: other words written by macros.
 */
struct nvk_root_reads {
   union {
      struct {
         /** nvk_root_descriptor_table::sets, one bit per set */
         uint32_t sets;
         /** nvk_root_descriptor_table::push, one bit per
          * NVK_ROOT_PUSH_BLOCK_SIZE
          */
         uint16_t push;
         /** nvk_root_descriptor_table::set_dynamic_buffer_start */
         uint16_t dynamic_starts : 1;
         /** nvk_root_descriptor_table::dynamic_buffers */
         uint16_t dynamic_buffers : 1;
         /** nvk_root_descriptor_table::cs, only for compute shaders */
         uint16_t base_group : 1;
         uint16_t group_count : 1;
         /** Everything else, only for compute shaders */
         uint16_t other : 1;
         /** nvk_root_descriptor_table::draw.vs, only for graphics shaders.
          * The macros for draws always send both.
          */
         uint16_t base_vertex : 1;
         uint16_t base_instance : 1;
         uint16_t _pad : 9;
      };
      uint64_t bits;
   };
};
static_assert(sizeof(struct nvk_root_reads) == 8, "This struct has no holes");

struct nvk_cbuf_map {
   uint32_t cbuf_count;
   struct nvk_cbuf cbufs[16];
   struct nvk_root_reads root_reads;
};

uint16_t
nvk_max_shader_push_dw(const struct nvk_physical_device *pdev,
                       mesa_shader_stage stage, bool last_vtgm);

struct nvk_shader {
   struct vk_shader vk;

   struct nak_shader_info info;
   struct nvk_cbuf_map cbuf_map;

   /* Derived from cbuf_map, see nvk_shader_init_cbuf_slots() */
   uint16_t cbuf_slots;                    /* everything but the root table */
   uint16_t set_cbuf_slots[NVK_MAX_SETS];  /* slots which depend on a set */
   uint32_t cbuf_memory_sets;              /* sets bound as a cbuf themselves */

   /* Graphics shaders with the same id have the same descriptors in all slots
    * from NVK_FIRST_STABLE_CBUF_SLOT on.
    */
   uint64_t cbufs_id;

   /* Slot for each uniform buffer of set 0 which is found through its
    * descriptor, 0 if there is none.  For nvk_tgd3d_set_constant_buffers().
    */
   uint8_t ubo_cbuf_slot[NVK_TGD3D_MAX_CONSTANT_BUFFERS];

   /* Only relevant for fragment shaders */
   bool sample_shading_enable;
   float min_sample_shading;

   struct nak_shader_bin *nak;
   const char *asm_str;
   const char *nir_str;
   const void *code_ptr;
   uint32_t code_size;

   const void *data_ptr;
   uint32_t data_size;

   uint32_t upload_size;
   uint64_t upload_addr;

   /* Address of the shader header (or start of the shader code) for compute
    * shaders.
    *
    * Prior to Volta, this is relative to the start of the shader heap. On
    * Volta and later, it's an absolute address.
    */
   uint64_t hdr_addr;

   /* Address of the GS shader header (or 0 if not present) for mesh
    * shaders.
    */
   uint64_t gs_hdr_addr;

   /* Address of the start of the shader data section */
   uint64_t data_addr;

   uint16_t push_dw_count;
   uint16_t vtgm_push_dw_count;
   uint32_t *push_dw;

   /* Compute shaders before Pascal: what each of their QMDs contains.  Only the
    * size of the dispatch and constant buffers other than the shader's own
    * are missing, see nvk_fill_qmd().
    */
   uint32_t *qmd;

   /* Nearly all shaders of a stage need the same setup and only differ in
    * their program and its number of registers.  setup_id identifies what
    * else push_dw contains, and vtgm_setup_id what follows after
    * push_dw_count for the last stage before rasterization.  They are never
    * zero, unless push_dw always has to be emitted as a whole.
    */
   uint64_t setup_id;
   uint64_t vtgm_setup_id;

#if NVK_WDDM_STREAM
   /* What the tgd3d frontend needs to bind it, without `words` if it cannot */
   struct nvk_tgd3d_native_shader tgd3d_native;
#endif
};

VK_DEFINE_NONDISP_HANDLE_CASTS(nvk_shader, vk.base, VkShaderEXT,
                               VK_OBJECT_TYPE_SHADER_EXT);

extern const struct vk_device_shader_ops nvk_device_shader_ops;

uint64_t
nvk_physical_device_compiler_flags(const struct nvk_physical_device *pdev);

nir_address_format
nvk_ubo_addr_format(const struct nvk_physical_device *pdev,
                    const struct vk_pipeline_robustness_state *rs);
nir_address_format
nvk_ssbo_addr_format(const struct nvk_physical_device *pdev,
                     const struct vk_pipeline_robustness_state *rs);

bool
nvk_nir_lower_descriptors(nir_shader *nir,
                          const struct nvk_physical_device *pdev,
                          VkShaderCreateFlagsEXT shader_flags,
                          const struct vk_pipeline_robustness_state *rs,
                          uint32_t set_layout_count,
                          struct vk_descriptor_set_layout * const *set_layouts,
                          struct nvk_cbuf_map *cbuf_map_out);

void
nvk_nir_gather_root_reads(nir_shader *nir,
                          const struct nvk_physical_device *pdev,
                          struct nvk_root_reads *reads);

/** Fills nvk_shader::qmd once the shader has its place in memory */
VkResult
nvk_shader_init_qmd(struct nvk_device *dev, struct nvk_shader *shader,
                    const VkAllocationCallbacks *pAllocator);

bool nvk_nir_lower_mesh_shader(nir_shader *nir, VkShaderCreateFlagsEXT shader_flags);
bool nvk_nir_lower_task_shader(nir_shader *nir);

VkResult
nvk_compile_nir_shader(struct nvk_device *dev, nir_shader *nir,
                       const VkAllocationCallbacks *alloc,
                       struct nvk_shader **shader_out);

uint32_t mesa_to_nv9097_shader_type(mesa_shader_stage stage, bool has_task_shader);
uint32_t nvk_pipeline_bind_group(mesa_shader_stage stage, bool has_task_shader);

#endif
