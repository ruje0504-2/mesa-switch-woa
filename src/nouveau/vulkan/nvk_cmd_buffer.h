/*
 * Copyright © 2022 Collabora Ltd. and Red Hat Inc.
 * SPDX-License-Identifier: MIT
 */
#ifndef NVK_CMD_BUFFER_H
#define NVK_CMD_BUFFER_H 1

#include "nvk_private.h"

#include "nv_push.h"
#include "nvk_cmd_pool.h"
#include "nvk_descriptor_set.h"
#include "nvk_descriptor_types.h"
#include "nvk_image.h"
#include "nvk_image_view.h"
#include "nvk_shader.h"

#include "util/compiler.h"
#include "util/u_dynarray.h"

#include "vk_command_buffer.h"
#include "clc597.h"

#include <stdio.h>

struct nvk_buffer;
struct nvk_cbuf;
struct nvk_cmd_mem;
struct nvk_cmd_buffer;
struct nvk_cmd_pool;
struct nvk_image_view;
struct nvk_push_descriptor_set;
struct nvk_shader;
struct vk_shader;

/** Root descriptor table.  This gets pushed to the GPU directly */
struct nvk_root_descriptor_table {
   union {
      struct {
         struct {
            uint32_t base_vertex;
            uint32_t base_instance;
         } vs;
         struct {
            uint32_t group_count[3];
         } mesh;
         uint32_t draw_index;
         uint32_t view_index;
         struct nak_sample_location sample_locations[NVK_MAX_SAMPLES];
         struct nak_sample_mask sample_masks[NVK_MAX_SAMPLES];
         uint32_t __padding;
      } draw;
      struct {
         uint32_t base_group[3];
         uint32_t group_count[3];
      } cs;
   };

   /* Descriptor set addresses */
   struct nvk_buffer_address sets[NVK_MAX_SETS];

   /* For each descriptor set, the index in dynamic_buffers where that set's
    * dynamic buffers start.
    */
   uint8_t set_dynamic_buffer_start[NVK_MAX_SETS];

   uint64_t printf_buffer_addr;

   uint64_t interlock_buffer_addr;

   /* Upper half of the D3D 16-sample pattern; keep the normal root ABI stable. */
   struct nak_sample_location tir_high_locations[8];
   /* Align the following arrays to 0x100 on pre-Pascal GPUs. */
   uint8_t __padding[0x90];

   /*
    * Arrays with dynamic (shader-provided) indices need to fit in a single
    * 256-byte bank for gpus with ROOT_TABLE. We place them here after the
    * padding so they're appropriately aligned.
    */

   /* Dynamic buffer bindings (swizzled form of nvk_buffer_descriptor) */
   uint32_t dynamic_buffers[4][NVK_MAX_DYNAMIC_BUFFERS];

   /* Client push constants */
   uint8_t push[NVK_MAX_PUSH_SIZE];
};

/* helper macro for computing root descriptor byte offsets */
#define nvk_root_descriptor_offset(member)\
   offsetof(struct nvk_root_descriptor_table, member)

/* Push constants should be aligned properly */
static_assert(nvk_root_descriptor_offset(push) % 8 == 0,
              "Push constants should be aligned properly");

#define nvk_hw_root_table_index(member)\
   (nvk_root_descriptor_offset(member) / NVK_HW_ROOT_TABLE_SIZE)
#define nvk_hw_root_table_offset(member)\
   (nvk_root_descriptor_offset(member) % NVK_HW_ROOT_TABLE_SIZE)

static inline bool nvk_use_hw_root_table(const struct nv_device_info *info,
                                         bool is_gfx)
{
   return is_gfx && nvk_cls_eng3d(info) >= TURING_A;
}

enum ENUM_PACKED nvk_descriptor_set_type {
   NVK_DESCRIPTOR_SET_TYPE_NONE,
   NVK_DESCRIPTOR_SET_TYPE_SET,
   NVK_DESCRIPTOR_SET_TYPE_PUSH,
   NVK_DESCRIPTOR_SET_TYPE_BUFFER,
};

struct nvk_descriptor_set_binding {
   enum nvk_descriptor_set_type type;

   /** Uniform buffer descriptors which the CPU has
    *
    * They are nvk_descriptor_set::dynamic_buffers of a set, or what has been
    * pushed.  Without either there are none.
    */
   uint16_t buffers_start;
   uint16_t buffer_count;
   const union nvk_buffer_descriptor *buffers;

   struct nvk_descriptor_set *set;
   struct nvk_push_descriptor_set *push;
};

/** What the next draw has to do about descriptors */
enum nvk_descriptor_flush {
   /** Some root table words below may be needed on the GPU */
   NVK_DESCRIPTOR_FLUSH_ROOT = BITFIELD_BIT(0),
   /** Slots in nvk_graphics_state::cbuf_groups may need other buffers */
   NVK_DESCRIPTOR_FLUSH_CBUFS = BITFIELD_BIT(1),
   /** Pushed descriptors in memory_sets have to be uploaded */
   NVK_DESCRIPTOR_FLUSH_PUSH_SETS = BITFIELD_BIT(2),
};

/** Root table words which describe descriptor sets and push constants
 *
 * The CPU copy in nvk_descriptor_state::root is always current.  Compute has
 * tables in upload memory and only asks what has changed, see
 * nvk_compute_root.  Graphics shares one table with the whole queue, updated
 * by inline methods between draws, so we only send words which are both stale
 * on the GPU and read by a bound shader:
 *
 *  - "known" means that this command buffer has set the word.  Before that
 *    the GPU holds whatever an earlier command buffer left behind.
 *  - "stale" means that the GPU copy of a known word may differ.
 */
struct nvk_root_tracking {
   uint64_t dynamic_known;
   uint64_t dynamic_stale;
   uint32_t sets_known;
   uint32_t sets_stale;
   uint16_t push_known;
   uint16_t push_stale;
   bool starts_known;
   bool starts_stale;
};

struct nvk_descriptor_state {
   /* No more than malloc() gives a command buffer: that is 8 bytes on 32-bit
    * Windows. Compilers use instructions there which fault if it is less than
    * what is said here. */
   alignas(8) char root[sizeof(struct nvk_root_descriptor_table)];
   /** Writes root table words immediately; NULL for compute.
    *
    * Used for state which is not covered by nvk_root_tracking.
    */
   void (*flush_root)(struct nvk_cmd_buffer *cmd,
                      struct nvk_descriptor_state *desc,
                      size_t offset, size_t size);

   struct nvk_descriptor_set_binding sets[NVK_MAX_SETS];
   uint32_t push_dirty;

   /** Mask of enum nvk_descriptor_flush */
   uint32_t flush;

   /** Sets which resolve to other buffers than for the last draw
    *
    * Together with NVK_DESCRIPTOR_FLUSH_CBUFS.  Compute doesn't care.
    */
   uint32_t sets_dirty;

   /** Dynamic buffers which have changed since the last draw
    *
    * With incompatible pipeline layouts, sets take the same places.  One which
    * is bound again after another may find that its buffers are there already,
    * and still resolves to other ones than for the last draw.
    */
   uint64_t dynamic_dirty;

   /** Root table words which are sent as soon as they are stale
    *
    * For graphics these are the ones which the shaders in cbuf_groups read,
    * see nvk_descriptor_state_check_flush() about others.  For compute it's
    * everything.
    */
   struct nvk_root_reads reads;

   /** Sets whose memory the shaders in cbuf_groups read, through the address
    * in the root table or as a cbuf
    *
    * Only for graphics, compute asks its shader.
    */
   uint32_t memory_sets;

   struct nvk_root_tracking tracking;
};

#define nvk_descriptor_state_get_root(desc, member, dst) do { \
   const struct nvk_root_descriptor_table *root = \
      (const struct nvk_root_descriptor_table *)(desc)->root; \
   *dst = root->member; \
} while (0)

#define nvk_descriptor_state_get_root_array(desc, member, \
                                            start, count, dst) do { \
   const struct nvk_root_descriptor_table *root = \
      (const struct nvk_root_descriptor_table *)(desc)->root; \
   unsigned _start = start; \
   unsigned _count = count; \
   assert(_start + _count <= ARRAY_SIZE(root->member)); \
   for (unsigned _index = 0; _index < _count; _index++) \
      (dst)[_index] = root->member[_index + _start]; \
} while (0)

#define nvk_descriptor_state_set_root(cmd, desc, member, src) do { \
   struct nvk_descriptor_state *_desc = (desc); \
   struct nvk_root_descriptor_table *root = \
      (struct nvk_root_descriptor_table *)_desc->root; \
   root->member = (src); \
   if (_desc->flush_root != NULL) { \
      size_t offset = (char *)&root->member - (char *)root; \
      _desc->flush_root((cmd), _desc, offset, sizeof(root->member)); \
   } \
} while (0)

#define nvk_descriptor_state_set_root_array(cmd, desc, member, \
                                            start, count, src) do { \
   struct nvk_descriptor_state *_desc = (desc); \
   struct nvk_root_descriptor_table *root = \
      (struct nvk_root_descriptor_table *)_desc->root; \
   unsigned _start = start; \
   unsigned _count = count; \
   assert(_start + _count <= ARRAY_SIZE(root->member)); \
   for (unsigned _index = 0; _index < _count; _index++) \
      root->member[_index + _start] = (src)[_index]; \
   if (_desc->flush_root != NULL) { \
      size_t offset = (char *)&root->member[_start] - (char *)root; \
      _desc->flush_root((cmd), _desc, offset, \
                        _count * sizeof(root->member[0])); \
   } \
} while (0)

static inline const struct nvk_root_descriptor_table *
nvk_descriptor_state_root(const struct nvk_descriptor_state *desc)
{
   return (const struct nvk_root_descriptor_table *)desc->root;
}

static inline void
nvk_descriptor_state_set_addr(struct nvk_descriptor_state *desc, uint32_t s,
                              struct nvk_buffer_address addr)
{
   struct nvk_root_descriptor_table *root =
      (struct nvk_root_descriptor_table *)desc->root;
   const uint32_t bit = BITFIELD_BIT(s);

   if ((desc->tracking.sets_known & bit) &&
       root->sets[s].base_addr == addr.base_addr &&
       root->sets[s].size == addr.size)
      return;

   root->sets[s] = addr;
   desc->tracking.sets_known |= bit;
   desc->tracking.sets_stale |= bit;
   if (desc->reads.sets & bit)
      desc->flush |= NVK_DESCRIPTOR_FLUSH_ROOT;
}

void nvk_descriptor_state_set_dynamic_starts(struct nvk_descriptor_state *desc,
                                             const uint8_t starts[NVK_MAX_SETS]);

void nvk_descriptor_state_set_push(struct nvk_descriptor_state *desc,
                                   uint32_t offset, uint32_t size,
                                   const void *data);

struct nvk_attachment {
   struct nvk_image_view *iview;
   struct nvk_image_view *resolve_iview;

   VkRenderingAttachmentFlagBitsKHR flags;
   VkFormat vk_format;
   VkResolveModeFlagBits resolve_mode;

   /* Needed to track the value of storeOp in case we need to copy images for
    * the DRM_FORMAT_MOD_LINEAR case */
   VkAttachmentStoreOp store_op;
};

/** The render pass we're in.  All zero outside of one. */
struct nvk_rendering_state {
   VkRenderingFlagBits flags;

   VkRect2D area;
   uint32_t layer_count;
   uint32_t view_mask;
   uint32_t samples;

   /* True if all the conditions are met to allow rendering to linear */
   bool linear;
   bool zcull_enabled;
   uint8_t tir_samples;

   /* Something has to be resolved in the end */
   bool has_resolve;

   /* Color attachments which are linear images but rendered to as tiled ones */
   uint8_t tiled_shadows;

   struct nvk_attachment depth_att;
   struct nvk_attachment stencil_att;
   struct nvk_attachment fsr_att;

   /* All zero from color_att_count on */
   uint32_t color_att_count;
   struct nvk_attachment color_att[NVK_MAX_RTS];
};

/** What dynamic state depends on besides itself */
struct nvk_pass_traits {
   uint8_t color_att_count;
   bool has_depth;
   bool has_float_depth;
   bool has_stencil;
};

/** Render pass state which this command buffer has put into hardware
 *
 * Render passes often go on with the targets of the one before because all
 * that happened in between was a copy or a barrier.  All zero stands for not
 * knowing anything.
 */
struct nvk_pass_shadow {
   /* What dynamic state which isn't dirty was last emitted for */
   bool traits_known;
   struct nvk_pass_traits traits;

   bool view_mask_known;
   bool area_known;
   bool sample_layout_known;
   bool zcull_off;
   uint32_t view_mask;
   VkRect2D area;

   enum nil_sample_layout sample_layout;

   /* Slots which have the target in color[], and slots without any.  The
    * latter have a number of layers, too.
    */
   uint8_t color_on;
   uint8_t color_off;
   uint32_t color_off_layers;
   struct nvk_render_target color[NVK_MAX_RTS];

   bool zeta_on;
   bool zeta_off;
   struct nvk_render_target zeta;
};

/** Shaders which this command buffer has put into hardware
 *
 * By hardware shader type.  All zero stands for not knowing anything, and
 * nothing else in here is valid for a type without a setup_id.
 */
struct nvk_shader_shadow {
   /* Types which are known to be disabled.  They may keep their program. */
   uint8_t disabled;
   uint8_t num_gprs[6];
   uint32_t programs[6];
   uint64_t setup_ids[6];

   /* What the last stage before rasterization has set up */
   uint64_t vtgm_setup_id;
};

struct nvk_graphics_state {
   struct nvk_rendering_state render;
   struct nvk_descriptor_state descriptors;

   VkShaderStageFlags shaders_dirty;
   VkShaderStageFlags shaders_bound; /* Those of shaders[] which aren't NULL */
   struct nvk_shader *shaders[MESA_SHADER_MESH + 1];
   struct nvk_shader_shadow hw_shaders;

   /* Groups with a shader */
   uint8_t cbuf_groups_used;

   /** Hardware constant buffer slots of a shader stage
    *
    * Slots which are dirty or depend on nvk_descriptor_state::sets_dirty are
    * resolved again for the next draw.  They are only emitted if they no
    * longer match what this command buffer last bound there.
    */
   struct nvk_cbuf_group {
      const struct nvk_shader *shader;
      uint32_t dirty; /* Together with NVK_DESCRIPTOR_FLUSH_CBUFS */
      struct {
         uint64_t addr;
         uint64_t size_tag; /* Size plus one, 0 if we don't know */
      } bound[16];
   } cbuf_groups[5];

   /** Vertex fetch state which this command buffer has put into hardware
    *
    * Applications describe all of it every time while little changes from one
    * vertex layout or buffer to the next.  Only entries with their known bit
    * set are valid.
    */
   struct nvk_vertex_fetch {
      uint32_t attributes_known;
      /* Known attributes which don't have the value for unused ones */
      uint32_t attributes_active;
      uint32_t bindings_known;
      uint32_t buffers_known;
      bool enables_known;
      bool ib_known;

      uint32_t enables;
      uint32_t instanced;
      uint32_t ib_type;
      VkDeviceAddressRangeKHR ib;
      uint32_t attributes[MESA_VK_MAX_VERTEX_ATTRIBUTES];
      uint32_t divisors[MESA_VK_MAX_VERTEX_BINDINGS];
      uint16_t strides[MESA_VK_MAX_VERTEX_BINDINGS];
      VkDeviceAddressRangeKHR buffers[MESA_VK_MAX_VERTEX_BINDINGS];
   } vertex_fetch;

   struct nvk_pass_shadow pass;

   /** Dynamic states which have been emitted since the last internal operation
    * began, for nvk_meta_end_gfx()
    */
   uint64_t emitted_states;

   /* Used for meta save/restore */
   VkDeviceAddressRangeKHR vb0;

   /* Needed by vk_command_buffer::dynamic_graphics_state */
   struct vk_vertex_input_state _dynamic_vi;
   struct vk_sample_locations_state _dynamic_sl;
};

/** Upload memory with the root table of the latest dispatch
 *
 * All dispatches of a command buffer may run at the same time, and more than
 * once, so nothing in a root table may change after one of them has been told
 * to use it.  Later ones share it as long as they need the same values, and
 * may still add what no earlier one reads.
 */
struct nvk_compute_root {
   uint64_t addr; /* 0 before the first one */
   struct nvk_root_descriptor_table *map;
   /** What it contains */
   struct nvk_root_reads written;
   /** What of it is still the same as in nvk_descriptor_state::root */
   struct nvk_root_reads current;
};

struct nvk_compute_state {
   struct nvk_descriptor_state descriptors;
   struct nvk_shader *shader;
   bool active_compute_invocations_query;

   struct nvk_compute_root root;

   /** Memory for a group count nobody reads, or 0.  Indirect dispatches always
    * write it.
    */
   uint64_t group_count_sink_addr;
};

struct nvk_cmd_push {
   /* NULL for what an indirect command reads */
   void *map;
   uint64_t addr;
   uint32_t range;
   bool incomplete;
   bool no_prefetch;
   /* See nvkmd_ctx_exec::has_header */
   bool has_header;
};

/** Remembers what a barrier needs for its stages and accesses
 *
 * The runtime goes through all stages and accesses there are to tell which
 * of them belong together, but applications only use a few combinations.
 * All zero is a valid entry: no stages and no accesses need nothing.
 */
struct nvk_barrier_memo {
   VkPipelineStageFlags2 stages;
   VkAccessFlags2 access;
   uint32_t barriers; /* enum nvk_barrier */
};

#define NVK_BARRIER_MEMOS_LOG2 3

struct nvk_cmd_buffer {
   struct vk_command_buffer vk;

   struct nvk_cmd_state {
      uint64_t descriptor_buffers[NVK_MAX_SETS];
      struct nvk_graphics_state gfx;
      struct nvk_compute_state cs;
      VkQueryPipelineStatisticFlags inherited_pipeline_statistics;
#if NVK_WDDM_STREAM
      /* The 3D engine has the state of the tgd3d frontend, of which we know
       * nothing, see struct nvk_tgd3d_native_api.
       */
      bool tgd3d_graphics;
#endif
   } state;

   /** List of nvk_cmd_mem
    *
    * This list exists entirely for ownership tracking.  Everything in here
    * must also be in pushes or bo_refs if it is to be referenced by this
    * command buffer.
    */
   struct list_head owned_mem;
   struct list_head owned_gart_mem;
   struct list_head owned_qmd;

   struct nvk_cmd_mem *upload_mem;
   uint32_t upload_offset;

   struct nvk_cmd_mem *cond_render_mem;
   /** Array of struct nvk_cmd_mem* */
   struct util_dynarray copy_memory_indirect_temps;

   struct nvk_cmd_mem *push_mem;
   uint32_t *push_mem_limit;
   struct nv_push push;
#if NVK_HOST_PUSH
   /* Commands which start here have room for a header in front of them */
   uint32_t *push_header_end;
#endif

   /** Array of struct nvk_cmd_push
    *
    * This acts both as a BO reference as well as provides a range in the
    * buffer to use as a pushbuf.
    */
   struct util_dynarray pushes;

   uint8_t prev_subc;
#if NVK_HOST_PUSH
   bool simultaneous_use;
#endif

   /* Meta operations push descriptors into this set instead of the one which
    * the application may have at the same place.  Kept for the next one.
    */
   struct nvk_push_descriptor_set *meta_push;

   /* These don't depend on anything, so they outlive a reset. */
   struct nvk_barrier_memo flush_memos[1 << NVK_BARRIER_MEMOS_LOG2];
   struct nvk_barrier_memo invalidate_memos[1 << NVK_BARRIER_MEMOS_LOG2];

#ifdef HAVE_SWITCH_PLATFORM
   bool switch_mme_sync_pending;
#endif
};

VK_DEFINE_HANDLE_CASTS(nvk_cmd_buffer, vk.base, VkCommandBuffer,
                       VK_OBJECT_TYPE_COMMAND_BUFFER)

extern const struct vk_command_buffer_ops nvk_cmd_buffer_ops;

void
nvk_descriptor_state_fini(struct nvk_cmd_buffer *cmd,
                          struct nvk_descriptor_state *desc);

static inline struct nvk_device *
nvk_cmd_buffer_device(struct nvk_cmd_buffer *cmd)
{
   return (struct nvk_device *)cmd->vk.base.device;
}

static inline struct nvk_cmd_pool *
nvk_cmd_buffer_pool(struct nvk_cmd_buffer *cmd)
{
   return (struct nvk_cmd_pool *)cmd->vk.pool;
}

void nvk_cmd_buffer_new_push(struct nvk_cmd_buffer *cmd);

#if NVK_WDDM_STREAM
/** Continues with whole packets of the 3D engine from somewhere else
 *
 * They stay where they are if that is possible.  has_header is that of
 * struct nvk_cmd_push.
 */
void nvk_cmd_buffer_push_words(struct nvk_cmd_buffer *cmd, uint32_t *words,
                               uint32_t dw_count, bool has_header);

/** Forgets every command so far, but not the state */
void nvk_cmd_buffer_drop_pushes(struct nvk_cmd_buffer *cmd);
#endif

/** Ends an indirect call which was made with nvk_cmd_buffer_push_indirect()
 *
 * On Windows the arguments of the call end a submission and only an indirect
 * dispatch may add its own continuation, which is what has been pushed since
 * then.  Whatever comes next has to be a push of its own.
 */
void nvk_cmd_buffer_end_indirect(struct nvk_cmd_buffer *cmd);

void nvk_push_legacy_host_wfi(struct nv_push *p, uint32_t subchannel);

#define NVK_CMD_BUFFER_MAX_PUSH 512

static inline struct nv_push *
nvk_cmd_buffer_push(struct nvk_cmd_buffer *cmd, uint32_t dw_count)
{
   assert(dw_count <= NVK_CMD_BUFFER_MAX_PUSH);

   /* Compare to the actual limit on our push bo */
   if (unlikely(cmd->push.end + dw_count > cmd->push_mem_limit))
      nvk_cmd_buffer_new_push(cmd);

   cmd->push.limit = cmd->push.end + dw_count;
   
   return &cmd->push;
}

/** Starts a run of methods which is built through a local nv_push
 *
 * The words we write may alias cmd->push as far as the compiler can tell, so
 * emitting through nvk_cmd_buffer_push() reloads and stores the writer state
 * and rewrites the method header for every dword.  A local copy lives in
 * registers and all of that folds into plain stores.  Nothing else may touch
 * cmd->push until nvk_cmd_buffer_push_commit().
 */
static inline struct nv_push
nvk_cmd_buffer_push_begin(struct nvk_cmd_buffer *cmd, uint32_t dw_count)
{
   return *nvk_cmd_buffer_push(cmd, dw_count);
}

static inline void
nvk_cmd_buffer_push_commit(struct nvk_cmd_buffer *cmd,
                           const struct nv_push *p)
{
   assert(p->start == cmd->push.start && p->limit == cmd->push.limit);
   assert(p->end >= cmd->push.end && p->end <= p->limit);
   cmd->push.end = p->end;

   /* Nobody adds to the last method from here on.  This way it need not be
    * kept track of at all.
    */
   cmd->push.last_hdr = NULL;
}

void
nvk_cmd_buffer_push_indirect(struct nvk_cmd_buffer *cmd,
                             uint64_t addr, uint32_t dw_count);

#ifdef HAVE_SWITCH_PLATFORM
void
nvk_cmd_buffer_switch_sync_host(struct nvk_cmd_buffer *cmd);

void
nvk_cmd_buffer_switch_mme_consumer(struct nvk_cmd_buffer *cmd);
#endif

void nvk_cmd_buffer_begin_graphics(struct nvk_cmd_buffer *cmd,
                                   const VkCommandBufferBeginInfo *pBeginInfo);
void nvk_cmd_buffer_begin_compute(struct nvk_cmd_buffer *cmd,
                                  const VkCommandBufferBeginInfo *pBeginInfo);

void nvk_cmd_invalidate_graphics_state(struct nvk_cmd_buffer *cmd);
void nvk_cmd_invalidate_compute_state(struct nvk_cmd_buffer *cmd);

/** Has to come before anything else that begins a render pass */
static inline void
nvk_cmd_take_graphics(struct nvk_cmd_buffer *cmd)
{
#if NVK_WDDM_STREAM
   if (unlikely(cmd->state.tgd3d_graphics)) {
      cmd->state.tgd3d_graphics = false;
      nvk_cmd_invalidate_graphics_state(cmd);
   }
#endif
}

void nvk_cmd_bind_shaders(struct vk_command_buffer *vk_cmd,
                          uint32_t stage_count,
                          const mesa_shader_stage *stages,
                          struct vk_shader ** const shaders);

void nvk_cmd_bind_graphics_shader(struct nvk_cmd_buffer *cmd,
                                  const mesa_shader_stage stage,
                                  struct nvk_shader *shader);

void nvk_cmd_bind_compute_shader(struct nvk_cmd_buffer *cmd,
                                 struct nvk_shader *shader);

void nvk_cmd_dirty_cbufs_for_descriptors(struct nvk_cmd_buffer *cmd,
                                         VkShaderStageFlags stages,
                                         uint32_t sets_start, uint32_t sets_end);
void nvk_cmd_bind_vertex_buffer(struct nvk_cmd_buffer *cmd, uint32_t vb_idx,
                                VkDeviceAddressRangeKHR addr_range);

static inline struct nvk_descriptor_state *
nvk_get_descriptors_state(struct nvk_cmd_buffer *cmd,
                          VkPipelineBindPoint bind_point)
{
   switch (bind_point) {
   case VK_PIPELINE_BIND_POINT_GRAPHICS:
      return &cmd->state.gfx.descriptors;
   case VK_PIPELINE_BIND_POINT_COMPUTE:
      return &cmd->state.cs.descriptors;
   default:
      UNREACHABLE("Unhandled bind point");
   }
}

static inline struct nvk_descriptor_state *
nvk_get_descriptor_state_for_stages(struct nvk_cmd_buffer *cmd,
                                    VkShaderStageFlags stages)
{
   if (stages & VK_SHADER_STAGE_COMPUTE_BIT) {
      assert(stages == VK_SHADER_STAGE_COMPUTE_BIT);
      return &cmd->state.cs.descriptors;
   } else if (stages & NVK_SHADER_STAGE_GRAPHICS_BITS) {
      assert(!(stages & ~NVK_SHADER_STAGE_GRAPHICS_BITS));
      return &cmd->state.gfx.descriptors;
   } else {
      UNREACHABLE("Unknown shader stage");
   }
}

/**
 * Gets the most recently used subchannel in the nvk_cmd_buffer, or a valid
 * default subchannel if none has been used.
 *
 * Note that this isn't guaranteed to be the subchannel that the hardware is
 * actually using (eg. at the beginning of the command buffer or after an
 * indirect) so callers cannot rely on this value for correctness.
 */
static inline uint8_t
nvk_cmd_buffer_last_subchannel(const struct nvk_cmd_buffer *cmd)
{
   if (cmd->push.last_hdr_dw) {
      return NVC0_FIFO_SUBC_FROM_PKHDR(cmd->push.last_hdr_dw);
   } else {
      return cmd->prev_subc;
   }
}

VkQueueFlags nvk_cmd_buffer_queue_flags(struct nvk_cmd_buffer *cmd);

VkResult nvk_cmd_buffer_alloc_mem(struct nvk_cmd_buffer *cmd,
                                  bool force_gart,
                                  struct nvk_cmd_mem **mem_out);

VkResult nvk_cmd_buffer_upload_alloc(struct nvk_cmd_buffer *cmd,
                                     uint32_t size, uint32_t alignment,
                                     uint64_t *addr, void **ptr);

VkResult nvk_cmd_buffer_upload_data(struct nvk_cmd_buffer *cmd,
                                    const void *data, uint32_t size,
                                    uint32_t alignment, uint64_t *addr);

VkResult nvk_cmd_buffer_alloc_qmd(struct nvk_cmd_buffer *cmd,
                                  uint32_t size, uint32_t alignment,
                                  uint64_t *addr, void **ptr);

void nvk_cmd_flush_wait_dep(struct nvk_cmd_buffer *cmd,
                            const VkDependencyInfo *dep,
                            bool wait);

void nvk_cmd_invalidate_deps(struct nvk_cmd_buffer *cmd,
                             uint32_t dep_count,
                             const VkDependencyInfo *deps);

void nvk_cmd_image_layout_transition(struct nvk_cmd_buffer *cmd,
                                      const VkDependencyInfo *dep);

/* Replaces whatever a set has bound by pushed descriptors. */
bool
nvk_cmd_begin_push_descriptors(struct nvk_cmd_buffer *cmd,
                               struct nvk_descriptor_state *desc,
                               uint32_t set);

/** Makes a set a push descriptor set which is about to be written
 *
 * Returns NULL and records the error if there is no memory.  The caller marks
 * the cbufs which depend on it dirty.
 */
static inline struct nvk_push_descriptor_set *
nvk_cmd_push_descriptors(struct nvk_cmd_buffer *cmd,
                         struct nvk_descriptor_state *desc,
                         uint32_t set)
{
   assert(set < NVK_MAX_SETS);
   const struct nvk_descriptor_set_binding *binding = &desc->sets[set];

   if (unlikely(binding->type != NVK_DESCRIPTOR_SET_TYPE_PUSH) &&
       unlikely(!nvk_cmd_begin_push_descriptors(cmd, desc, set)))
      return NULL;

   desc->push_dirty |= BITFIELD_BIT(set);

   /* In most cases, all that shaders want from there are uniform buffers in
    * cbuf slots.
    */
   if (desc->memory_sets & BITFIELD_BIT(set))
      desc->flush |= NVK_DESCRIPTOR_FLUSH_PUSH_SETS;

   return binding->push;
}

void
nvk_cmd_buffer_flush_push_descriptors(struct nvk_cmd_buffer *cmd,
                                      struct nvk_descriptor_state *desc,
                                      uint32_t memory_sets);

void
nvk_cmd_buffer_flush_printf_buffer(struct nvk_cmd_buffer *cmd,
                                   struct nvk_descriptor_state *desc);

uint64_t
nvk_cmd_buffer_get_cbuf_descriptor_addr(struct nvk_cmd_buffer *cmd,
                                        const struct nvk_descriptor_state *desc,
                                        const struct nvk_cbuf *cbuf);

/** Fills in a QMD, qmd_size_B says how large those of this device are
 *
 * The shader finds its root table at root.  Without descriptors it may only
 * have that and constant data as constant buffers.
 */
void nvk_fill_qmd(const struct nvk_physical_device *pdev,
                  const struct nvk_shader *shader,
                  const struct nvk_descriptor_state *desc,
                  const struct nvk_buffer_address *root,
                  const uint32_t global_size[3],
                  uint32_t *qmd, uint32_t qmd_size_B);

VkResult nvk_cmd_flush_cs_qmd(struct nvk_cmd_buffer *cmd,
                              const struct nvk_cmd_state *state,
                              const uint32_t global_size[3],
                              uint64_t *qmd_addr_out,
                              uint64_t *root_desc_addr_out);

void nvk_cmd_flush_gfx_dynamic_state(struct nvk_cmd_buffer *cmd);
void nvk_cmd_flush_gfx_shaders(struct nvk_cmd_buffer *cmd);
void nvk_cmd_flush_gfx_cbufs(struct nvk_cmd_buffer *cmd);

/** Sends stale root table words to the GPU
 *
 * If reads is non-NULL, only those which match it.
 */
void nvk_cmd_flush_gfx_root(struct nvk_cmd_buffer *cmd,
                            const struct nvk_root_reads *reads);

/** Forgets what we know about bindings after commands we did not record
 *
 * Generated commands write push constants and vertex, index and constant
 * buffer bindings without going through nvk_cmd_state.
 */
void nvk_cmd_graphics_state_clobbered(struct nvk_cmd_buffer *cmd,
                                      bool shaders);

void nvk_cmd_dispatch_shader(struct nvk_cmd_buffer *cmd,
                             struct nvk_shader *shader,
                             const void *push_data, size_t push_size,
                             uint32_t groupCountX,
                             uint32_t groupCountY,
                             uint32_t groupCountZ);

void nvk_cmd_dispatch_with_root(struct nvk_cmd_buffer *cmd,
                                struct nvk_shader *shader,
                                const void *root,
                                size_t root_size,
                                uint32_t groupCountX,
                                uint32_t groupCountY,
                                uint32_t groupCountZ);

void nvk_cmd_fill_memory_ce(struct nvk_cmd_buffer *cmd,
                            uint64_t dst_addr, uint64_t size,
                            uint32_t data);

void nvk_cmd_copy_buffer_ce(struct nvk_cmd_buffer *cmd,
                            const VkCopyBufferInfo2 *pCopyBufferInfo);
void nvk_cmd_copy_buffer_to_image_ce(struct nvk_cmd_buffer *cmd,
                                     const VkCopyBufferToImageInfo2 *pCopyBufferToImageInfo);
void nvk_cmd_copy_image_to_buffer_ce(struct nvk_cmd_buffer *cmd,
                                     const VkCopyImageToBufferInfo2 *pCopyImageToBufferInfo);
void nvk_cmd_copy_image_ce(struct nvk_cmd_buffer *cmd,
                           const VkCopyImageInfo2 *pCopyImageInfo);

void nvk_meta_resolve_rendering(struct nvk_cmd_buffer *cmd,
                                const VkRenderingInfo *pRenderingInfo);

void nvk_linear_render_copy(struct nvk_cmd_buffer *cmd,
                            const struct nvk_image_view *iview,
                            VkRect2D copy_rect,
                            bool copy_to_tiled_shadow);

/** Whether only the GPU can read the descriptor behind a cbuf slot.
 *
 * Horizon uses indirect loads for some GM20B fragment helpers, see
 * fragment_cbufs in build_cbuf_map(). WDDM cannot submit that packet.
 */
static inline bool
nvk_cmd_buffer_cbuf_is_gpu_only(const struct nvk_physical_device *pdev,
                                const struct nvk_descriptor_state *desc,
                                const struct nvk_cbuf *cbuf)
{
#if !defined(HAVE_SWITCH_PLATFORM) || NVK_WDDM_STREAM
   if (nvk_cls_eng3d(&pdev->info) < TURING_A)
      return false;
#endif
   if (cbuf->type != NVK_CBUF_TYPE_UBO_DESC)
      return false;

   const enum nvk_descriptor_set_type type = desc->sets[cbuf->desc_set].type;
   return type == NVK_DESCRIPTOR_SET_TYPE_BUFFER ||
          (type == NVK_DESCRIPTOR_SET_TYPE_SET && cbuf->dynamic_idx == 0);
}

struct nvk_buffer_address
nvk_cmd_buffer_get_other_cbuf_addr(const struct nvk_physical_device *pdev,
                                   const struct nvk_descriptor_state *desc,
                                   const struct nvk_shader *shader,
                                   const struct nvk_cbuf *cbuf);

/** Finds the buffer behind a cbuf slot which is not the root table
 *
 * Not for nvk_cmd_buffer_cbuf_is_gpu_only() ones.
 */
static ALWAYS_INLINE struct nvk_buffer_address
nvk_cmd_buffer_get_cbuf_addr(const struct nvk_physical_device *pdev,
                             const struct nvk_descriptor_state *desc,
                             const struct nvk_shader *shader,
                             const struct nvk_cbuf *cbuf)
{
   const struct nvk_root_descriptor_table *root =
      nvk_descriptor_state_root(desc);

   /* These are what changes between draws. */
   if (likely(cbuf->type == NVK_CBUF_TYPE_UBO_DESC)) {
      const struct nvk_descriptor_set_binding *binding =
         &desc->sets[cbuf->desc_set];
      const uint32_t index =
         (uint32_t)cbuf->dynamic_idx - binding->buffers_start;
      if (likely(index < binding->buffer_count))
         return nvk_ubo_descriptor_addr(pdev, binding->buffers[index]);
   } else if (cbuf->type == NVK_CBUF_TYPE_DYNAMIC_UBO) {
      const uint8_t dyn_idx =
         root->set_dynamic_buffer_start[cbuf->desc_set] + cbuf->dynamic_idx;
      assert(dyn_idx < NVK_MAX_DYNAMIC_BUFFERS);
      union nvk_buffer_descriptor ubo_desc;
      for (int i = 0; i < 4; i++)
         ubo_desc.values[i] = root->dynamic_buffers[i][dyn_idx];
      return nvk_ubo_descriptor_addr(pdev, ubo_desc);
   } else if (cbuf->type == NVK_CBUF_TYPE_DESC_SET) {
      struct nvk_buffer_address addr = root->sets[cbuf->desc_set];
      addr.size = align(addr.size, nvk_min_cbuf_alignment(&pdev->info));
      return addr;
   }

   return nvk_cmd_buffer_get_other_cbuf_addr(pdev, desc, shader, cbuf);
}

#endif
