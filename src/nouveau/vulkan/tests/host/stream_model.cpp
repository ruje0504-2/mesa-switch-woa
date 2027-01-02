/* SPDX-License-Identifier: MIT */
#include "stream_model.h"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define _Static_assert static_assert
extern "C" {
#include "nvk_probe.h"
#include "drf.h"
#include "clb06f.h"
#include "clb197.h"
#include "clb1c0.h"
#include "clb1c0qmd.h"
#include "clb0b5.h"
#include "mme_sim.h"
#include "command_stream.h"
#include "submission.h"
#include "nouveau/vulkan/nvkmd/windows/exec_transport.h"

const char *P_PARSE_NVB197_MTHD(uint16_t idx);
}

enum { METHODS = 0x1000, MME_RAM = 0x1000, MME_SLOTS = 0x80 };

struct StreamModel::Mme {
   uint32_t ram[MME_RAM] = {};
   uint32_t start[MME_SLOTS] = {};
   uint32_t ram_pointer = 0, start_pointer = 0;
};

struct StreamModel::Validator {
   tg_gpu_program_state programs = {};
   std::vector<uint32_t> snapshot;
};

const char *
stream_method_name(uint32_t method)
{
   return P_PARSE_NVB197_MTHD(method);
}

/* Draws of one word. Nobody uses the ones for further instances. */
static bool
is_packed_draw(uint32_t m, bool *indexed, uint32_t *index_size)
{
   *indexed = m != NVB197_DRAW_VERTEX_ARRAY_BEGIN_END_INSTANCE_FIRST;
   switch (m) {
   case NVB197_DRAW_VERTEX_ARRAY_BEGIN_END_INSTANCE_FIRST:
      return true;
   case NVB197_DRAW_INDEX_BUFFER16_BEGIN_END_INSTANCE_FIRST:
      *index_size = NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_TWO_BYTES;
      return true;
   case NVB197_DRAW_INDEX_BUFFER32_BEGIN_END_INSTANCE_FIRST:
      *index_size = NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_FOUR_BYTES;
      return true;
   default:
      return false;
   }
}

/* What the methods which begin a draw call the topology in the register. Nobody
 * uses those which are missing here. */
static uint32_t
begin_op(uint32_t topology)
{
   switch (topology) {
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_POINTLIST: return NVB197_BEGIN_OP_POINTS;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_LINELIST: return NVB197_BEGIN_OP_LINES;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_LINESTRIP: return NVB197_BEGIN_OP_LINE_STRIP;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_TRIANGLELIST: return NVB197_BEGIN_OP_TRIANGLES;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_TRIANGLESTRIP: return NVB197_BEGIN_OP_TRIANGLE_STRIP;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_LEGACY_TRIANGLEFAN: return NVB197_BEGIN_OP_TRIANGLE_FAN;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_LINELIST_ADJCY: return NVB197_BEGIN_OP_LINELIST_ADJCY;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_LINESTRIP_ADJCY: return NVB197_BEGIN_OP_LINESTRIP_ADJCY;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_TRIANGLELIST_ADJCY: return NVB197_BEGIN_OP_TRIANGLELIST_ADJCY;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_TRIANGLESTRIP_ADJCY: return NVB197_BEGIN_OP_TRIANGLESTRIP_ADJCY;
   case NVB197_SET_PRIMITIVE_TOPOLOGY_V_PATCHLIST: return NVB197_BEGIN_OP_PATCH;
   default: return UINT32_MAX;
   }
}

bool
stream_is_state(uint32_t m)
{
   if (m < 0x100 || m >= NVB197_SET_MME_SHADOW_SCRATCH(0))
      return false;
   for (unsigned g = 0; g < 5; g++) {
      if (m >= NVB197_BIND_GROUP_RESERVED_A(g) && m <= NVB197_BIND_GROUP_CONSTANT_BUFFER(g))
         return false;
   }
   if (m >= NVB197_SET_CONSTANT_BUFFER_SELECTOR_A && m <= NVB197_LOAD_CONSTANT_BUFFER(15))
      return false;
   if (m >= NVB197_SET_REPORT_SEMAPHORE_A && m <= NVB197_SET_REPORT_SEMAPHORE_D)
      return false;
   if (m >= NVB197_LINE_LENGTH_IN && m <= NVB197_LOAD_INLINE_DATA)
      return false;
   bool indexed;
   uint32_t index_size;
   if (is_packed_draw(m, &indexed, &index_size))
      return false;
   switch (m) {
   case NVB197_WAIT_FOR_IDLE:
   case NVB197_LOAD_MME_INSTRUCTION_RAM_POINTER:
   case NVB197_LOAD_MME_INSTRUCTION_RAM:
   case NVB197_LOAD_MME_START_ADDRESS_RAM_POINTER:
   case NVB197_LOAD_MME_START_ADDRESS_RAM:
   case NVB197_INVALIDATE_SHADER_CACHES:
   case NVB197_INVALIDATE_SHADER_CACHES_NO_WFI:
   case NVB197_INVALIDATE_SAMPLER_CACHE_NO_WFI:
   case NVB197_INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI:
   case NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI:
   case NVB197_BEGIN: case NVB197_END:
   case NVB197_SET_VERTEX_ARRAY_START: case NVB197_DRAW_VERTEX_ARRAY:
   case NVB197_SET_INDEX_BUFFER_F: case NVB197_DRAW_INDEX_BUFFER:
   case NVB197_CLEAR_SURFACE: case NVB197_CLEAR_REPORT_VALUE: case NVB197_PIPE_NOP:
      return false;
   default:
      return true;
   }
}

bool
stream_is_address(uint32_t m)
{
   if (m >= NVB197_SET_COLOR_TARGET_A(0) && m < NVB197_SET_COLOR_TARGET_A(8))
      return (m - NVB197_SET_COLOR_TARGET_A(0)) % 64 == 0;
   if (m >= NVB197_SET_VERTEX_STREAM_A_FORMAT(0) && m < NVB197_SET_VERTEX_STREAM_A_FORMAT(32))
      return (m - NVB197_SET_VERTEX_STREAM_A_FORMAT(0)) % 16 == 4;
   if (m >= NVB197_SET_VERTEX_STREAM_LIMIT_A_A(0) && m < NVB197_SET_VERTEX_STREAM_LIMIT_A_A(32))
      return (m - NVB197_SET_VERTEX_STREAM_LIMIT_A_A(0)) % 8 == 0;
   switch (m) {
   case NVB197_SET_ZT_A: case NVB197_SET_INDEX_BUFFER_A: case NVB197_SET_INDEX_BUFFER_C:
   case NVB197_SET_PROGRAM_REGION_A: case NVB197_SET_TEX_HEADER_POOL_A:
   case NVB197_SET_TEX_SAMPLER_POOL_A: case NVB197_SET_SHADER_LOCAL_MEMORY_A:
   case NVB197_SET_VERTEX_STREAM_SUBSTITUTE_A: case NVB197_SET_RENDER_ENABLE_A:
   case NVB197_SET_ZCULL_STORAGE_A: case NVB197_SET_ZCULL_STORAGE_C:
      return true;
   default:
      return false;
   }
}

StreamModel::StreamModel()
   : mme_(new Mme), validator_(new Validator)
{
   for (auto &s : state_)
      s.assign(METHODS, 0);
   owner_.assign(METHODS, QUEUE);
   shadow_.assign(METHODS, 0);
   shadow_owner_.assign(METHODS, QUEUE);
}

StreamModel::~StreamModel() = default;

void
StreamModel::fail(const std::string &message)
{
   if (error.empty())
      error = message;
}

namespace {
struct MacroRun {
   const uint32_t *params;
   uint32_t count, next;
   bool starved;
   std::function<void(uint32_t, uint32_t)> method;
   std::function<uint32_t(uint32_t)> state;
};
}

void
StreamModel::call_macro(uint32_t slot, const uint32_t *params, uint32_t count)
{
   if (slot >= MME_SLOTS) {
      fail("macro slot out of range");
      return;
   }
   counters.macros++;
   MacroRun run{params, count, 0, false,
                [this](uint32_t addr, uint32_t value) { method3d(addr, value); },
                [this](uint32_t addr) { return state_[0][addr / 4]; }};
   static const mme_sim_state_ops ops = {
      /* load */ [](void *data) -> uint32_t {
         auto *r = static_cast<MacroRun *>(data);
         if (r->next == r->count) {
            r->starved = true;
            return 0;
         }
         return r->params[r->next++];
      },
      /* state */ [](void *data, uint16_t addr) -> uint32_t {
         return static_cast<MacroRun *>(data)->state(addr);
      },
      /* mthd */ [](void *data, uint16_t addr, uint32_t value) {
         static_cast<MacroRun *>(data)->method(addr, value);
      },
      /* barrier */ [](void *) {},
      /* map_dram */ [](void *, uint32_t) -> uint32_t * { return nullptr; },
   };
   nv_device_info info = {};
   info.cls_eng3d = MAXWELL_B;
   const uint32_t start = mme_->start[slot];
   const Owner writer = writer_;
   if (nvk_probe_macro_keeps_state(slot))
      writer_ = KEEPING_MACRO;
   expanding_ = true;
   mme_sim_core(&info, (MME_RAM - start) * 4, &mme_->ram[start], &ops, &run);
   expanding_ = false;
   writer_ = writer;
   if (run.starved)
      fail("macro " + std::to_string(slot) + " read past its parameters");
}

void
StreamModel::finish_draw()
{
   if (!in_draw_)
      return;
   in_draw_ = false;
   if (!pending_.count)
      return;
   counters.draws++;
   if (on_draw)
      on_draw(pending_);
   events.clear();
}

bool
StreamModel::matters(uint32_t m, bool indexed) const
{
   const auto within = [m](uint32_t first, uint32_t last) { return m >= first && m <= last; };
   const auto on = [this](uint32_t method) { return (reg3d(method) & 1) != 0; };

   /* One stage of the pipeline */
   for (unsigned j = 0; j < 6; j++) {
      if (m == NVB197_SET_PIPELINE_PROGRAM(j) || m == NVB197_SET_PIPELINE_BINDING(j) ||
          m == NVB197_SET_PIPELINE_REGISTER_COUNT(j))
         return on(NVB197_SET_PIPELINE_SHADER(j));
   }

   /* What only acts on primitives which get rasterized. Vulkan ignores the
    * state of a pipeline for these if it discards them all. */
   if (!on(NVB197_SET_RASTER_ENABLE)) {
      static const char *const later[] = {
         "SET_VIEWPORT_", "SET_SCISSOR_", "SET_DEPTH_", "SET_STENCIL_", "SET_BACK_STENCIL_", "SET_TWO_SIDED_STENCIL_",
         "SET_BLEND_", "SET_LOGIC_OP", "SET_SAMPLE_MASK_", "SET_ANTI_ALIAS_",
      };
      const char *name = strstr(stream_method_name(m), "SET_");
      for (const char *prefix : later) {
         if (name && !strncmp(name, prefix, strlen(prefix)))
            return false;
      }
   }

   /* One color target or viewport. A viewport comes with a scissor. */
   for (unsigned j = 0; j < 8; j++) {
      const bool equation = within(NVB197_SET_BLEND_PER_TARGET_SEPARATE_FOR_ALPHA(j), NVB197_SET_BLEND_PER_TARGET_ALPHA_DEST_COEFF(j));
      if (m == NVB197_SET_CT_WRITE(j) || m == NVB197_SET_BLEND(j) || equation)
         return reg3d(NVB197_SET_COLOR_TARGET_FORMAT(j)) != NVB197_SET_COLOR_TARGET_FORMAT_V_DISABLED &&
                (!equation || on(NVB197_SET_BLEND(j)));
      if (within(NVB197_SET_WINDOW_CLIP_HORIZONTAL(j), NVB197_SET_WINDOW_CLIP_VERTICAL(j)))
         return on(NVB197_SET_WINDOW_CLIP_ENABLE);
   }
   /* With what a test compares, and what comes of it */
   if (m == NVB197_SET_DEPTH_FUNC)
      return on(NVB197_SET_DEPTH_TEST);
   if (within(NVB197_SET_STENCIL_OP_FAIL, NVB197_SET_STENCIL_MASK))
      return on(NVB197_SET_STENCIL_TEST);
   if (within(NVB197_SET_BACK_STENCIL_FUNC_REF, NVB197_SET_BACK_STENCIL_FUNC_MASK) ||
       within(NVB197_SET_BACK_STENCIL_OP_FAIL, NVB197_SET_BACK_STENCIL_FUNC))
      return on(NVB197_SET_STENCIL_TEST) && on(NVB197_SET_TWO_SIDED_STENCIL_TEST);
   if (m == NVB197_SET_DEPTH_BIAS || m == NVB197_SET_SLOPE_SCALE_DEPTH_BIAS || m == NVB197_SET_DEPTH_BIAS_CLAMP)
      return on(NVB197_SET_POLY_OFFSET_POINT) || on(NVB197_SET_POLY_OFFSET_LINE) || on(NVB197_SET_POLY_OFFSET_FILL);
   const bool constant = within(NVB197_SET_BLEND_CONST_RED, NVB197_SET_BLEND_CONST_ALPHA);
   if (m == NVB197_SET_LOGIC_OP_FUNC && !on(NVB197_SET_LOGIC_OP))
      return false;
   if (constant || m == NVB197_SET_LOGIC_OP || m == NVB197_SET_LOGIC_OP_FUNC) {
      for (unsigned j = 0; j < 8; j++) {
         if (reg3d(NVB197_SET_COLOR_TARGET_FORMAT(j)) != NVB197_SET_COLOR_TARGET_FORMAT_V_DISABLED &&
             (!constant || on(NVB197_SET_BLEND(j))))
            return true;
      }
      return false;
   }
   for (unsigned j = 0; j < 32; j++) {
      if (within(NVB197_SET_VERTEX_STREAM_A_FORMAT(j), NVB197_SET_VERTEX_STREAM_A_FREQUENCY(j)) ||
          within(NVB197_SET_VERTEX_STREAM_LIMIT_A_A(j), NVB197_SET_VERTEX_STREAM_LIMIT_A_A(j) + 4) ||
          m == NVB197_SET_VERTEX_STREAM_INSTANCE_A(j))
         return NVVAL_GET(reg3d(NVB197_SET_VERTEX_STREAM_A_FORMAT(j)), NVB197, SET_VERTEX_STREAM_A_FORMAT, ENABLE);
   }
   for (unsigned j = 1; j < 16; j++) {
      if (within(NVB197_SET_SCISSOR_HORIZONTAL(j), NVB197_SET_SCISSOR_VERTICAL(j)) ||
          within(NVB197_SET_VIEWPORT_SCALE_X(j), NVB197_SET_VIEWPORT_COORDINATE_SWIZZLE(j)) ||
          within(NVB197_SET_VIEWPORT_CLIP_HORIZONTAL(j), NVB197_SET_VIEWPORT_CLIP_MAX_Z(j)))
         return on(NVB197_SET_SCISSOR_ENABLE(j));
   }

   for (unsigned j = 0; j < 4; j++) {
      const uint32_t first = NVB197_SET_STREAM_OUT_LAYOUT_SELECT(j, 0);
      if (within(first, first + 31 * 4)) /* four components each */
         return reg3d(NVB197_SET_STREAM_OUT_CONTROL_COMPONENT_COUNT(j)) > m - first;
   }

   switch (m) {
   /* Things to do rather than state */
   case NVB197_CLEAR_REPORT_VALUE:
   case NVB197_CLEAR_ZCULL_REGION: case NVB197_LOAD_ZCULL: case NVB197_STORE_ZCULL:
   case NVB197_FLUSH_PENDING_WRITES:
   /* Clears */
   case NVB197_SET_COLOR_CLEAR_VALUE(0): case NVB197_SET_COLOR_CLEAR_VALUE(1):
   case NVB197_SET_COLOR_CLEAR_VALUE(2): case NVB197_SET_COLOR_CLEAR_VALUE(3):
   case NVB197_SET_Z_CLEAR_VALUE: case NVB197_SET_STENCIL_CLEAR_VALUE:
   case NVB197_SET_CLEAR_RECT_HORIZONTAL: case NVB197_SET_CLEAR_RECT_VERTICAL:
   case NVB197_SET_CLEAR_SURFACE_CONTROL:
      return false;

   case NVB197_SET_PATCH:
      return on(NVB197_SET_PIPELINE_SHADER(3));

   case NVB197_SET_API_MANDATED_EARLY_Z:
   case NVB197_SET_PIXEL_SHADER_INTERLOCK_CONTROL:
   case NVB197_SET_POST_Z_PS_IMASK:
   case NVB197_SET_SUBTILING_PERF_KNOB_A: case NVB197_SET_SUBTILING_PERF_KNOB_B:
   case NVB197_SET_ZCULL_BOUNDS:
      return on(NVB197_SET_PIPELINE_SHADER(5));

   case NVB197_SET_ZT_A: case NVB197_SET_ZT_B:
   case NVB197_SET_ZT_FORMAT: case NVB197_SET_ZT_BLOCK_SIZE: case NVB197_SET_ZT_ARRAY_PITCH:
   case NVB197_SET_ZT_SIZE_A: case NVB197_SET_ZT_SIZE_B: case NVB197_SET_ZT_SIZE_C:
   case NVB197_SET_ZT_LAYER: case NVB197_SET_ZT_SPARSE: case NVB197_SET_Z_COMPRESSION:
      return on(NVB197_SET_ZT_SELECT);

   case NVB197_SET_ZCULL_STORAGE_A: case NVB197_SET_ZCULL_STORAGE_B:
   case NVB197_SET_ZCULL_STORAGE_C: case NVB197_SET_ZCULL_STORAGE_D:
   case NVB197_SET_ZCULL_REGION_LOCATION: case NVB197_SET_ZCULL_REGION_ALIQUOTS:
   case NVB197_SET_ZCULL_REGION_FORMAT:
   case NVB197_SET_ZCULL_REGION_SIZE_A: case NVB197_SET_ZCULL_REGION_SIZE_B: case NVB197_SET_ZCULL_REGION_SIZE_C:
   case NVB197_SET_ZCULL_REGION_PIXEL_OFFSET_A: case NVB197_SET_ZCULL_REGION_PIXEL_OFFSET_B:
   case NVB197_SET_ZCULL_REGION_PIXEL_OFFSET_C:
   case NVB197_SET_ZCULL_CRITERION: case NVB197_SET_ZCULL_DIR_FORMAT:
   case NVB197_SET_ZCULL_SUBREGION: case NVB197_SET_ZCULL_SUBREGION_ALLOCATION:
   case NVB197_ASSIGN_ZCULL_SUBREGIONS: case NVB197_SET_ZCULL_SUBREGION_REPORT_TYPE:
      return reg3d(NVB197_SET_ACTIVE_ZCULL_REGION) != 0x3f;

   case NVB197_SET_INDEX_BUFFER_A: case NVB197_SET_INDEX_BUFFER_B:
   case NVB197_SET_INDEX_BUFFER_C: case NVB197_SET_INDEX_BUFFER_D:
   case NVB197_SET_INDEX_BUFFER_E:
      return indexed;
   case NVB197_SET_DA_PRIMITIVE_RESTART_INDEX: return indexed && on(NVB197_SET_DA_PRIMITIVE_RESTART);
   /* The hardware only adds this to the number which it shows to shaders, not
    * to the one it fetches a vertex by. The header of a program tells whether
    * that asks for the number, which is the attribute 0x2fc. */
   case NVB197_SET_VERTEX_ID_BASE: {
      const uint64_t program = address3d(NVB197_SET_PROGRAM_REGION_A) + reg3d(NVB197_SET_PIPELINE_PROGRAM(1));
      const auto *header = static_cast<const uint32_t *>(nvk_stream_map(program, 80));
      return !header || header[10] >> 31;
   }
   case NVB197_OGL_SET_CULL_FACE: return on(NVB197_OGL_SET_CULL);
   case NVB197_SET_LINE_STIPPLE_PARAMETERS: return on(NVB197_SET_LINE_STIPPLE);
   case NVB197_SET_DEPTH_BOUNDS_MIN: case NVB197_SET_DEPTH_BOUNDS_MAX: return on(NVB197_SET_DEPTH_BOUNDS_TEST);
   case NVB197_SET_WINDOW_CLIP_TYPE: return on(NVB197_SET_WINDOW_CLIP_ENABLE);
   default: return true;
   }
}

bool
StreamModel::matters_to_clear(uint32_t m, uint32_t surfaces) const
{
   const auto within = [m](uint32_t first, uint32_t last) { return m >= first && m <= last; };
   const uint32_t control = reg3d(NVB197_SET_CLEAR_SURFACE_CONTROL);
   const bool depth = NVVAL_GET(surfaces, NVB197, CLEAR_SURFACE, Z_ENABLE);
   const bool stencil = NVVAL_GET(surfaces, NVB197, CLEAR_SURFACE, STENCIL_ENABLE);
   const uint32_t color = NVDEF(NVB197, CLEAR_SURFACE, R_ENABLE, TRUE) | NVDEF(NVB197, CLEAR_SURFACE, G_ENABLE, TRUE) |
                          NVDEF(NVB197, CLEAR_SURFACE, B_ENABLE, TRUE) | NVDEF(NVB197, CLEAR_SURFACE, A_ENABLE, TRUE);

   if (surfaces & color) {
      const unsigned j = NVVAL_GET(surfaces, NVB197, CLEAR_SURFACE, MRT_SELECT);
      if (within(NVB197_SET_COLOR_TARGET_A(j), NVB197_SET_COLOR_TARGET_LAYER(j)) ||
          within(NVB197_SET_COLOR_CLEAR_VALUE(0), NVB197_SET_COLOR_CLEAR_VALUE(3)) ||
          m == NVB197_SET_COLOR_COMPRESSION(j))
         return true;
   }
   const char *name = strstr(stream_method_name(m), "SET_");
   if (m == NVB197_SET_ZT_SELECT || m == NVB197_SET_Z_COMPRESSION ||
       (name && (!strncmp(name, "SET_ZT_", 7) || strstr(name, "ZCULL"))))
      return (depth || stencil) && matters(m, false);

   switch (m) {
   case NVB197_SET_Z_CLEAR_VALUE: return depth;
   case NVB197_SET_STENCIL_CLEAR_VALUE: return stencil;
   case NVB197_SET_CLEAR_RECT_HORIZONTAL: case NVB197_SET_CLEAR_RECT_VERTICAL:
      return NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_CLEAR_RECT);
   case NVB197_SET_SCISSOR_ENABLE(0): case NVB197_SET_SCISSOR_HORIZONTAL(0): case NVB197_SET_SCISSOR_VERTICAL(0):
      return NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_SCISSOR0);
   case NVB197_SET_VIEWPORT_CLIP_HORIZONTAL(0): case NVB197_SET_VIEWPORT_CLIP_VERTICAL(0):
      return NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_VIEWPORT_CLIP0);
   case NVB197_SET_STENCIL_MASK: case NVB197_SET_BACK_STENCIL_MASK:
      return stencil && NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, RESPECT_STENCIL_MASK);
   case NVB197_SET_CLEAR_SURFACE_CONTROL:
   case NVB197_SET_SURFACE_CLIP_HORIZONTAL: case NVB197_SET_SURFACE_CLIP_VERTICAL:
   case NVB197_SET_ANTI_ALIAS: case NVB197_SET_ANTI_ALIAS_ENABLE:
   case NVB197_SET_RENDER_ENABLE_A: case NVB197_SET_RENDER_ENABLE_B: case NVB197_SET_RENDER_ENABLE_C:
   case NVB197_SET_RENDER_ENABLE_OVERRIDE: case NVB197_SET_ZPASS_PIXEL_COUNT:
      return true;
   default:
      return name && !strncmp(name, "SET_WINDOW_CLIP_", 16) && matters(m, false);
   }
}

/* A primary command buffer starts: what others left behind means nothing. */
void
StreamModel::begin_commands()
{
   counters.command_buffers++;
   writer_ = COMMANDS;
   const auto forget = [](uint32_t m, Owner &owner, uint32_t &v) {
      if (owner != COMMANDS)
         return;
      owner = LEFTOVER;
      /* A macro reads the format of a stream back and changes only its part;
       * the enable bit belongs to the one which keeps it in a scratch. */
      if (m >= NVB197_SET_VERTEX_STREAM_A_FORMAT(0) && m < NVB197_SET_VERTEX_STREAM_A_FORMAT(32) &&
          (m - NVB197_SET_VERTEX_STREAM_A_FORMAT(0)) % 16 == 0)
         v = (v & ~0xfffu) | 0xbad;
      else
         v = leftover_value(m);
   };
   for (uint32_t m = 0x100; m < NVB197_SET_MME_SHADOW_SCRATCH(0); m += 4) {
      const uint32_t v = reg3d(m);
      switch (m) {
      /* Whoever switches these on has to switch them off again. */
      case NVB197_SET_RENDER_ENABLE_OVERRIDE:
      case NVB197_SET_ZPASS_PIXEL_COUNT:
         if (v || shadow_[m / 4])
            fail(std::string("the command buffer before left ") + stream_method_name(m) + " on");
         break;
      /* A filter for redundant writes makes no difference. */
      case NVB197_SET_MME_SHADOW_RAM_CONTROL:
         if (v != NVB197_SET_MME_SHADOW_RAM_CONTROL_MODE_METHOD_TRACK &&
             v != NVB197_SET_MME_SHADOW_RAM_CONTROL_MODE_METHOD_TRACK_WITH_FILTER)
            fail("the command buffer before left the shadow RAM without tracking");
         break;
      default:
         forget(m, owner_[m / 4], state_[0][m / 4]);
         forget(m, shadow_owner_[m / 4], shadow_[m / 4]);
         break;
      }
   }
   for (unsigned g = 0; g < 5; g++) {
      for (unsigned s = 0; s < 18; s++) {
         if (cbuf_owned_[g][s])
            cbufs_[g][s] = {.valid = true, .leftover = true, .address = 0xbad0000000, .size = 65536};
         cbuf_owned_[g][s] = false;
      }
   }
   for (uint64_t address : constants_) {
      auto *cpu = static_cast<uint32_t *>(nvk_stream_map(address, 4));
      if (cpu)
         *cpu = 0xbadc0000 | (address & 0xfff);
   }
   constants_.clear();
}

bool
StreamFault::parse(const char *text)
{
   static const char *const names[KINDS] = {nullptr, "bind:", "constant:", "state:"};
   for (int k = BIND; k < KINDS; k++) {
      const size_t length = strlen(names[k]);
      if (!strncmp(text, names[k], length)) {
         const char *number = text + length;
         char *end;
         errno = 0;
         const auto value = strtoull(number, &end, 10);
         if (*number < '0' || *number > '9' || *end || errno == ERANGE)
            return false;
         kind = Kind(k);
         index = value;
         return true;
      }
   }
   return false;
}

bool
StreamModel::lost(StreamFault::Kind kind, uint64_t where, uint64_t old_value, uint64_t value)
{
   const uint64_t n = fault_points[kind]++;
   if (fault.kind != kind || fault.index != n)
      return false;
   char text[200];
   if (kind == StreamFault::BIND)
      snprintf(text, sizeof(text), "binding of slot %u of group %u, %" PRIx64 " to %" PRIx64, unsigned(where & 0xff),
               unsigned(where >> 8), old_value, value);
   else if (kind == StreamFault::CONSTANT)
      snprintf(text, sizeof(text), "constant at 0x%x, %" PRIx64 " to %" PRIx64, unsigned(where), old_value, value);
   else
      snprintf(text, sizeof(text), "%s, %" PRIx64 " to %" PRIx64, stream_method_name(where), old_value, value);
   fault_text = text;
   return true;
}

/* The hardware takes a draw of one word apart by itself. */
bool
StreamModel::packed_draw(uint32_t m, uint32_t v)
{
   bool indexed;
   uint32_t index_size = 0;
   if (!is_packed_draw(m, &indexed, &index_size))
      return false;
   if (indexed && index_size != reg3d(NVB197_SET_INDEX_BUFFER_E))
      fail("a packed draw has indices of another size than the buffer");
   check_topology(v >> 28);
   counters.packed_draws++;
   expanding_ = true;
   method3d(NVB197_BEGIN, NVDEF(NVB197, BEGIN, INSTANCE_ID, FIRST));
   method3d(indexed ? NVB197_SET_INDEX_BUFFER_F : NVB197_SET_VERTEX_ARRAY_START, v & 0xffff);
   method3d(indexed ? NVB197_DRAW_INDEX_BUFFER : NVB197_DRAW_VERTEX_ARRAY, v >> 16 & 0xfff);
   method3d(NVB197_END, 0);
   expanding_ = false;
   return true;
}

/* NVK's macros leave the topology to its register. Whoever says it once more
 * has to say the same, so that it does not matter what the hardware goes by. */
void
StreamModel::check_topology(uint32_t op)
{
   if (op != begin_op(reg3d(NVB197_SET_PRIMITIVE_TOPOLOGY)))
      fail("a draw begins with another topology than the one in the register");
}

void
StreamModel::method3d(uint32_t m, uint32_t v)
{
   if (packed_draw(m, v))
      return;

   /* The instances of a draw follow each other with nothing in between, but
    * a macro can go on with the next view. */
   if (in_draw_) {
      switch (m) {
      case NVB197_BEGIN:
         if (NVVAL_GET(v, NVB197, BEGIN, INSTANCE_ID) == NVB197_BEGIN_INSTANCE_ID_FIRST)
            finish_draw();
         break;
      case NVB197_END: case NVB197_PIPE_NOP:
      case NVB197_SET_VERTEX_ARRAY_START: case NVB197_DRAW_VERTEX_ARRAY:
      case NVB197_SET_INDEX_BUFFER_F: case NVB197_DRAW_INDEX_BUFFER:
         break;
      default:
         finish_draw();
         break;
      }
   }

   const bool state = m >= 0x100 && m < NVB197_SET_MME_SHADOW_SCRATCH(0) &&
                      !(m >= NVB197_LOAD_CONSTANT_BUFFER_OFFSET && m <= NVB197_LOAD_CONSTANT_BUFFER(15)) &&
                      !(m >= NVB197_BIND_GROUP_CONSTANT_BUFFER(0) && m <= NVB197_BIND_GROUP_CONSTANT_BUFFER(4));
   /* The shadow RAM knows what a method held before the driver switched to
    * passthrough, and puts that back in place of the value of a replay. */
   const bool shadowed = state && m != NVB197_SET_MME_SHADOW_RAM_CONTROL;
   const uint32_t mode = NVVAL_GET(reg3d(NVB197_SET_MME_SHADOW_RAM_CONTROL), NVB197, SET_MME_SHADOW_RAM_CONTROL, MODE);
   Owner writer = writer_;
   if (shadowed && mode == NVB197_SET_MME_SHADOW_RAM_CONTROL_MODE_METHOD_REPLAY) {
      v = shadow_[m / 4];
      writer = shadow_owner_[m / 4];
   }
   if (state && state_[0][m / 4] != v && lost(StreamFault::STATE, m, state_[0][m / 4], v))
      return;
   /* As long as command buffers only repeat what the queue has set up, others
    * can rely on it. */
   if (writer != COMMANDS || owner_[m / 4] != QUEUE || state_[0][m / 4] != v)
      owner_[m / 4] = writer;
   state_[0][m / 4] = v;
   if (shadowed && mode != NVB197_SET_MME_SHADOW_RAM_CONTROL_MODE_METHOD_PASSTHROUGH) {
      shadow_[m / 4] = v;
      shadow_owner_[m / 4] = owner_[m / 4];
   }

   const auto event = [&](const char *what) {
      char text[96];
      snprintf(text, sizeof(text), "%s %x", what, v);
      events.emplace_back(text);
      if (on_barrier)
         on_barrier(m, v);
   };

   if (m == NVB197_LAUNCH_DMA || m == NVB197_LOAD_INLINE_DATA) {
      inline_data(0, m, v);
      return;
   }
   if (m >= NVB197_LOAD_CONSTANT_BUFFER(0) && m <= NVB197_LOAD_CONSTANT_BUFFER(15)) {
      uint32_t *cpu = static_cast<uint32_t *>(
         selector_.address && load_offset_ + 4 <= selector_.size ?
            nvk_stream_map(selector_.address + load_offset_, 4) : nullptr);
      if (!cpu)
         fail("inline constant outside the selected buffer");
      else if (*cpu != v && !lost(StreamFault::CONSTANT, load_offset_, *cpu, v))
         *cpu = v;
      if (writer_ == COMMANDS)
         constants_.insert(selector_.address + load_offset_);
      else
         constants_.erase(selector_.address + load_offset_);
      load_offset_ += 4;
      counters.inline_constant_words++;
      return;
   }
   for (unsigned g = 0; g < 5; g++) {
      if (m == NVB197_BIND_GROUP_CONSTANT_BUFFER(g)) {
         const uint32_t slot = NVVAL_GET(v, NVB197, BIND_GROUP_CONSTANT_BUFFER, SHADER_SLOT);
         const bool valid = NVVAL_GET(v, NVB197, BIND_GROUP_CONSTANT_BUFFER, VALID);
         if (slot >= 18) {
            fail("constant-buffer slot out of range");
            return;
         }
         StreamCbuf next = valid ? selector_ : StreamCbuf{};
         next.valid = valid;
         StreamCbuf &now = cbufs_[g][slot];
         counters.cbuf_binds++;
         const bool changed = now.valid != next.valid || now.address != next.address || now.size != next.size;
         cbuf_owned_[g][slot] = writer_ != QUEUE;
         if (changed && lost(StreamFault::BIND, g << 8 | slot, now.address, next.address))
            return;
         now = next;
         return;
      }
   }

   switch (m) {
   case NVB197_LOAD_MME_INSTRUCTION_RAM_POINTER: mme_->ram_pointer = v; break;
   case NVB197_LOAD_MME_INSTRUCTION_RAM:
      if (mme_->ram_pointer < MME_RAM)
         mme_->ram[mme_->ram_pointer++] = v;
      else
         fail("macro RAM overflow");
      break;
   case NVB197_LOAD_MME_START_ADDRESS_RAM_POINTER: mme_->start_pointer = v; break;
   case NVB197_LOAD_MME_START_ADDRESS_RAM:
      if (mme_->start_pointer < MME_SLOTS)
         mme_->start[mme_->start_pointer++] = v;
      else
         fail("macro start RAM overflow");
      break;
   case NVB197_SET_CONSTANT_BUFFER_SELECTOR_A:
   case NVB197_SET_CONSTANT_BUFFER_SELECTOR_B:
   case NVB197_SET_CONSTANT_BUFFER_SELECTOR_C:
      selector_.size = NVVAL_GET(reg3d(NVB197_SET_CONSTANT_BUFFER_SELECTOR_A), NVB197,
                                 SET_CONSTANT_BUFFER_SELECTOR_A, SIZE);
      selector_.address = address3d(NVB197_SET_CONSTANT_BUFFER_SELECTOR_B);
      break;
   case NVB197_LOAD_CONSTANT_BUFFER_OFFSET: load_offset_ = v; break;
   case NVB197_BEGIN:
      if (!expanding_) {
         check_topology(NVVAL_GET(v, NVB197, BEGIN, OP));
         counters.plain_draws += !in_draw_;
      }
      if (!in_draw_ && NVVAL_GET(v, NVB197, BEGIN, INSTANCE_ID) != NVB197_BEGIN_INSTANCE_ID_FIRST)
         fail("a draw begins with an instance which is not the first");
      if (!in_draw_)
         pending_ = StreamDraw{};
      pending_.instances++;
      pending_.topology = reg3d(NVB197_SET_PRIMITIVE_TOPOLOGY);
      in_draw_ = true;
      break;
   case NVB197_DRAW_INDEX_BUFFER:
   case NVB197_DRAW_VERTEX_ARRAY: {
      const bool indexed = m == NVB197_DRAW_INDEX_BUFFER;
      const uint32_t first = reg3d(indexed ? NVB197_SET_INDEX_BUFFER_F : NVB197_SET_VERTEX_ARRAY_START);
      if (pending_.instances > 1 && (pending_.indexed != indexed || pending_.first != first || pending_.count != v))
         fail("instances of one draw differ");
      pending_.indexed = indexed;
      pending_.first = first;
      pending_.count = v;
      if (reg3d(NVB197_SET_ZPASS_PIXEL_COUNT))
         samples_ += v;
      if (NVVAL_GET(reg3d(NVB197_SET_STATISTICS_COUNTER), NVB197, SET_STATISTICS_COUNTER, DA_VERTICES_GENERATED_ENABLE))
         vertices_ += v;
      break;
   }
   case NVB197_SET_ZCULL_SUBREGION_ALLOCATION:
      zcull_subregions[NVVAL_GET(v, NVB197, SET_ZCULL_SUBREGION_ALLOCATION, SUBREGION_ID)] = v;
      break;
   case NVB197_CLEAR_REPORT_VALUE:
      if (v == NVB197_CLEAR_REPORT_VALUE_TYPE_ZPASS_PIXEL_CNT)
         samples_ = 0;
      if (v == NVB197_CLEAR_REPORT_VALUE_TYPE_DA_VERTICES_GENERATED)
         vertices_ = 0;
      break;
   case NVB197_CLEAR_SURFACE:
      counters.clears++;
      if (on_clear)
         on_clear(v);
      break;
   case NVB197_WAIT_FOR_IDLE: event("WAIT_FOR_IDLE"); break;
   case NVB197_INVALIDATE_SHADER_CACHES: event("INVALIDATE_SHADER_CACHES"); break;
   case NVB197_INVALIDATE_SHADER_CACHES_NO_WFI: event("INVALIDATE_SHADER_CACHES_NO_WFI"); break;
   case NVB197_INVALIDATE_SAMPLER_CACHE_NO_WFI: event("INVALIDATE_SAMPLER_CACHE_NO_WFI"); break;
   case NVB197_INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI: event("INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI"); break;
   case NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI: event("INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI"); break;
   case NVB197_INVALIDATE_SAMPLER_CACHE: event("INVALIDATE_SAMPLER_CACHE"); break;
   case NVB197_INVALIDATE_TEXTURE_HEADER_CACHE: event("INVALIDATE_TEXTURE_HEADER_CACHE"); break;
   case NVB197_INVALIDATE_TEXTURE_DATA_CACHE: event("INVALIDATE_TEXTURE_DATA_CACHE"); break;
   case NVB197_SET_REPORT_SEMAPHORE_D:
      event("REPORT_SEMAPHORE");
      report(v);
      break;
   default:
      break;
   }
}

std::string
StreamModel::zcull_changes()
{
   std::string text;
   for (size_t i = 0; i < zcull_subregions.size(); i++) {
      if (zcull_shown_[i] == zcull_subregions[i])
         continue;
      char value[24];
      snprintf(value, sizeof(value), "%s%x", text.empty() ? "" : " ", zcull_subregions[i]);
      text += value;
   }
   zcull_shown_ = zcull_subregions;
   return text;
}

/* Writes a semaphore or a counter, and the time, which goes on by one with
 * each. Nothing is rasterized here: samples are counted as one for each
 * vertex, vertices are counted as such, and all other counters stay zero. */
void
StreamModel::report(uint32_t operation)
{
   const bool release = NVVAL_GET(operation, NVB197, SET_REPORT_SEMAPHORE_D, OPERATION) ==
                        NVB197_SET_REPORT_SEMAPHORE_D_OPERATION_RELEASE;
   if (!release && NVVAL_GET(operation, NVB197, SET_REPORT_SEMAPHORE_D, OPERATION) !=
                   NVB197_SET_REPORT_SEMAPHORE_D_OPERATION_REPORT_ONLY)
      return;
   const uint32_t counter = NVVAL_GET(operation, NVB197, SET_REPORT_SEMAPHORE_D, REPORT);
   const bool one = NVVAL_GET(operation, NVB197, SET_REPORT_SEMAPHORE_D, STRUCTURE_SIZE) ==
                    NVB197_SET_REPORT_SEMAPHORE_D_STRUCTURE_SIZE_ONE_WORD;
   const uint64_t value = release ? reg3d(NVB197_SET_REPORT_SEMAPHORE_C) :
                          counter == NVB197_SET_REPORT_SEMAPHORE_D_REPORT_ZPASS_PIXEL_CNT64 ? samples_ :
                          counter == NVB197_SET_REPORT_SEMAPHORE_D_REPORT_DA_VERTICES_GENERATED ? vertices_ : 0;
   const uint64_t address = address3d(NVB197_SET_REPORT_SEMAPHORE_A);
   /* On Windows the description of an indirect dispatch follows in the
    * stream; the KMD puts the address of its copy here. */
   if (one && address < TG_GPU_QMD_WORDS * 4)
      qmd_patches_[address / 4] = uint32_t(value);
   else
      semaphore(address, value, one);
}

/* What all classes write: one word, or four with the time. */
void
StreamModel::semaphore(uint64_t address, uint64_t value, bool one)
{
   ++time_;
   const uint32_t words[4] = {uint32_t(value), uint32_t(value >> 32), uint32_t(time_), uint32_t(time_ >> 32)};
   store(address, words, one ? 4 : 16);
}

void
StreamModel::store(uint64_t address, const void *data, uint32_t bytes)
{
   if (on_store)
      on_store(address, bytes);
   void *cpu = nvk_stream_map(address, bytes);
   if (cpu)
      memcpy(cpu, data, bytes);
   else
      fail("a store goes to memory which is not mapped");
}

/* Both classes have the same methods for this. */
void
StreamModel::inline_data(unsigned subc, uint32_t m, uint32_t v)
{
   const auto reg = [&](uint32_t method) { return state_[subc][method / 4]; };
   if (m == NVB197_LAUNCH_DMA) {
      finish_draw();
      inline_at_ = (uint64_t)(reg(NVB197_OFFSET_OUT_UPPER) & 0xff) << 32 | reg(NVB197_OFFSET_OUT);
      inline_left_ = reg(NVB197_LINE_LENGTH_IN) * reg(NVB197_LINE_COUNT);
      if (NVVAL_GET(v, NVB197, LAUNCH_DMA, DST_MEMORY_LAYOUT) != NVB197_LAUNCH_DMA_DST_MEMORY_LAYOUT_PITCH ||
          reg(NVB197_LINE_COUNT) != 1)
         fail("inline data which is not one line of plain memory");
      return;
   }
   const uint32_t bytes = std::min(inline_left_, 4u);
   if (!bytes) {
      fail("more inline data than announced");
      return;
   }
   store(inline_at_, &v, bytes);
   inline_at_ += bytes;
   inline_left_ -= bytes;
}

void
StreamModel::method(unsigned subc, uint32_t m, uint32_t v)
{
   if (m < 0x100) {
      if (m == NVB06F_WFI) {
         finish_draw();
         events.emplace_back(v == NVB06F_WFI_SCOPE_ALL ? "HOST_WFI all" : "HOST_WFI current");
         if (on_barrier)
            on_barrier(m, v);
      }
      return;
   }
   if (subc == 0) {
      method3d(m, v);
      return;
   }
   state_[subc][m / 4] = v;
   if (subc == 4 && m == NVB0B5_LAUNCH_DMA) {
      finish_draw();
      if (NVVAL_GET(v, NVB0B5, LAUNCH_DMA, DATA_TRANSFER_TYPE) != NVB0B5_LAUNCH_DMA_DATA_TRANSFER_TYPE_NONE)
         copy(v);
      const uint32_t type = NVVAL_GET(v, NVB0B5, LAUNCH_DMA, SEMAPHORE_TYPE);
      const auto reg = [this](uint32_t method) { return state_[4][method / 4]; };
      if (type != NVB0B5_LAUNCH_DMA_SEMAPHORE_TYPE_NONE)
         semaphore((uint64_t)(reg(NVB0B5_SET_SEMAPHORE_A) & 0xff) << 32 | reg(NVB0B5_SET_SEMAPHORE_B),
                   reg(NVB0B5_SET_SEMAPHORE_PAYLOAD),
                   type == NVB0B5_LAUNCH_DMA_SEMAPHORE_TYPE_RELEASE_ONE_WORD_SEMAPHORE);
   }
   if (subc == 1) {
      /* The names do not tell which class it was: both have the same caches
       * and data, and going from one to the other waits for the one before. */
      const char *what = nullptr;
      switch (m) {
      case NVB1C0_WAIT_FOR_IDLE: what = "WAIT_FOR_IDLE"; break;
      case NVB1C0_INVALIDATE_SHADER_CACHES: what = "INVALIDATE_SHADER_CACHES"; break;
      case NVB1C0_INVALIDATE_SHADER_CACHES_NO_WFI: what = "INVALIDATE_SHADER_CACHES_NO_WFI"; break;
      case NVB1C0_INVALIDATE_TEXTURE_DATA_CACHE: what = "INVALIDATE_TEXTURE_DATA_CACHE"; break;
      case NVB1C0_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI: what = "INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI"; break;
      case NVB1C0_INVALIDATE_SKED_CACHES: what = "INVALIDATE_SKED_CACHES"; break;
      }
      if (what) {
         finish_draw();
         char text[96];
         snprintf(text, sizeof(text), "%s %x", what, v);
         events.emplace_back(text);
         if (on_barrier)
            on_barrier(m, v);
      }
      if (m == NVB1C0_LAUNCH_DMA || m == NVB1C0_LOAD_INLINE_DATA)
         inline_data(1, m, v);
      if (m == NVB1C0_SET_REPORT_SEMAPHORE_D &&
          NVVAL_GET(v, NVB1C0, SET_REPORT_SEMAPHORE_D, OPERATION) ==
             NVB1C0_SET_REPORT_SEMAPHORE_D_OPERATION_RELEASE) {
         finish_draw();
         semaphore((uint64_t)(regcs(NVB1C0_SET_REPORT_SEMAPHORE_A) & 0xff) << 32 |
                      regcs(NVB1C0_SET_REPORT_SEMAPHORE_B),
                   regcs(NVB1C0_SET_REPORT_SEMAPHORE_C),
                   NVVAL_GET(v, NVB1C0, SET_REPORT_SEMAPHORE_D, STRUCTURE_SIZE) ==
                      NVB1C0_SET_REPORT_SEMAPHORE_D_STRUCTURE_SIZE_ONE_WORD);
      }
      if (m == NVB1C0_SEND_SIGNALING_PCAS_B) {
         finish_draw();
         counters.dispatches++;
         dispatch();
         qmd_.clear();
         events.clear();
      }
   }
}

void
StreamModel::dispatch()
{
   /* Windows carries the QMD inline; the KMD relocates it. */
   const uint64_t address = (uint64_t)regcs(NVB1C0_SEND_PCAS_A) << 8;
   const uint32_t *qmd = qmd_.empty() ? static_cast<const uint32_t *>(nvk_stream_map(address, 256)) : qmd_.data();
   if (!qmd) {
      fail("dispatch without a mapped QMD");
      return;
   }
   for (unsigned i = 0; i < 8; i++) {
      StreamCbuf &c = cbufs_[NVK_PROBE_COMPUTE_GROUP][i];
      c.valid = NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_VALID(i));
      c.address = (uint64_t)NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_UPPER(i)) << 32 |
                  NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_LOWER(i));
      c.size = NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_SIZE(i));
   }
   if (on_dispatch)
      on_dispatch(qmd);
}

void
StreamModel::copy(uint32_t launch)
{
   const auto reg = [this](uint32_t m) { return state_[4][m / 4]; };
   const auto pair = [&reg](uint32_t m) { return (uint64_t)(reg(m) & 0xff) << 32 | reg(m + 4); };
   StreamCopy c;
   c.src = pair(NVB0B5_OFFSET_IN_UPPER);
   c.dst = pair(NVB0B5_OFFSET_OUT_UPPER);
   c.src_linear = NVVAL_GET(launch, NVB0B5, LAUNCH_DMA, SRC_MEMORY_LAYOUT) ==
                  NVB0B5_LAUNCH_DMA_SRC_MEMORY_LAYOUT_PITCH;
   c.dst_linear = NVVAL_GET(launch, NVB0B5, LAUNCH_DMA, DST_MEMORY_LAYOUT) ==
                  NVB0B5_LAUNCH_DMA_DST_MEMORY_LAYOUT_PITCH;
   c.src_pitch = reg(NVB0B5_PITCH_IN);
   c.dst_pitch = reg(NVB0B5_PITCH_OUT);
   const bool multi = NVVAL_GET(launch, NVB0B5, LAUNCH_DMA, MULTI_LINE_ENABLE);
   c.lines = multi ? reg(NVB0B5_LINE_COUNT) : 1;
   const bool remap = NVVAL_GET(launch, NVB0B5, LAUNCH_DMA, REMAP_ENABLE);
   const uint32_t components = reg(NVB0B5_SET_REMAP_COMPONENTS);
   const uint32_t size = remap ? NVVAL_GET(components, NVB0B5, SET_REMAP_COMPONENTS, COMPONENT_SIZE) + 1 : 1;
   c.src_line_bytes = reg(NVB0B5_LINE_LENGTH_IN) * size *
      (remap ? NVVAL_GET(components, NVB0B5, SET_REMAP_COMPONENTS, NUM_SRC_COMPONENTS) + 1 : 1);
   c.dst_line_bytes = reg(NVB0B5_LINE_LENGTH_IN) * size *
      (remap ? NVVAL_GET(components, NVB0B5, SET_REMAP_COMPONENTS, NUM_DST_COMPONENTS) + 1 : 1);
   c.waits = NVVAL_GET(launch, NVB0B5, LAUNCH_DMA, DATA_TRANSFER_TYPE) ==
             NVB0B5_LAUNCH_DMA_DATA_TRANSFER_TYPE_NON_PIPELINED;
   if (!c.src_line_bytes || !c.lines) { /* only waits for those before */
      char text[96];
      snprintf(text, sizeof(text), "copy engine LAUNCH_DMA %x", launch);
      events.emplace_back(text);
      if (on_barrier)
         on_barrier(NVB0B5_LAUNCH_DMA, launch);
      return;
   }
   counters.copies++;
   c.fills = remap && NVVAL_GET(components, NVB0B5, SET_REMAP_COMPONENTS, DST_X) ==
                      NVB0B5_SET_REMAP_COMPONENTS_DST_X_CONST_A;
   if (remap) {
      const uint32_t count = NVVAL_GET(components, NVB0B5, SET_REMAP_COMPONENTS, NUM_DST_COMPONENTS) + 1;
      c.element_bytes = size * count;
      c.whole = c.fills ? c.element_bytes == 4 : c.src_line_bytes == c.dst_line_bytes;
      for (uint32_t i = 0; i < count && !c.fills; i++)
         c.whole &= (components >> 4 * i & 7) == i;
   }
   /* The registers of both sides have the same order */
   const auto blocks = [&reg](uint32_t m) {
      const uint32_t first = NVB0B5_SET_SRC_BLOCK_SIZE, origin = reg(m + NVB0B5_SET_SRC_ORIGIN - first);
      StreamCopy::Blocks b;
      b.size = reg(m);
      b.width = reg(m + NVB0B5_SET_SRC_WIDTH - first);
      b.height = reg(m + NVB0B5_SET_SRC_HEIGHT - first);
      b.depth = reg(m + NVB0B5_SET_SRC_DEPTH - first);
      b.layer = reg(m + NVB0B5_SET_SRC_LAYER - first);
      b.x = NVVAL_GET(origin, NVB0B5, SET_SRC_ORIGIN, X);
      b.y = NVVAL_GET(origin, NVB0B5, SET_SRC_ORIGIN, Y);
      return b;
   };
   if (!c.src_linear)
      c.src_blocks = blocks(NVB0B5_SET_SRC_BLOCK_SIZE);
   if (!c.dst_linear)
      c.dst_blocks = blocks(NVB0B5_SET_DST_BLOCK_SIZE);
   if (on_copy)
      on_copy(c);
   if (!c.dst_linear)
      return;
   for (uint32_t line = 0; line < c.lines; line++) {
      void *dst = nvk_stream_map(c.dst + (uint64_t)line * c.dst_pitch, c.dst_line_bytes);
      if (!dst) {
         fail("copy to an unmapped address");
         return;
      }
      if (c.fills && c.dst_line_bytes % 4 == 0) {
         for (uint32_t i = 0; i < c.dst_line_bytes / 4; i++)
            static_cast<uint32_t *>(dst)[i] = reg(NVB0B5_SET_REMAP_CONST_A);
         continue;
      }
      /* Reading an image back: nothing sensible to store. */
      if (!c.src_linear || c.src_line_bytes != c.dst_line_bytes)
         continue;
      const void *src = nvk_stream_map(c.src + (uint64_t)line * c.src_pitch, c.src_line_bytes);
      if (!src) {
         fail("copy from an unmapped address");
         return;
      }
      memmove(dst, src, c.dst_line_bytes);
   }
}

/* Walks one push.  A packet whose data runs into the following pushes (an
 * indirect draw or dispatch) takes the walk there; `consumed` counts those
 * extra pushes. */
bool
StreamModel::packets(const uint32_t *words, size_t count, const nvk_stream_push *next,
                     uint32_t left, uint32_t *consumed)
{
   *consumed = 0;
   for (size_t n = 0; n < count;) {
      const uint32_t header = words[n++];
      if (!header)
         continue;
      const uint32_t op = NVVAL_GET(header, NVB06F, DMA_INCR, OPCODE);
      const uint32_t subc = NVVAL_GET(header, NVB06F, DMA_INCR, SUBCHANNEL);
      const uint32_t addr = NVVAL_GET(header, NVB06F, DMA_INCR, ADDRESS) * 4;
      const uint32_t length = NVVAL_GET(header, NVB06F, DMA_INCR, COUNT);
      counters.packets++;
      const bool macro = subc == 0 && addr >= NVB197_CALL_MME_MACRO(0);
      bool indexed;
      uint32_t index_size;
      counters.packed_packets += subc == 0 && is_packed_draw(addr, &indexed, &index_size);
      if (op == NVB06F_DMA_IMMD_OPCODE_VALUE) {
         if (macro) {
            finish_draw();
            call_macro((addr - NVB197_CALL_MME_MACRO(0)) / 8, &length, 1);
            finish_draw();
         } else {
            method(subc, addr, length);
         }
         continue;
      }
      if (op != NVB06F_DMA_INCR_OPCODE_VALUE && op != NVB06F_DMA_NONINCR_OPCODE_VALUE &&
          op != NVB06F_DMA_ONEINCR_OPCODE_VALUE) {
         char text[96];
         snprintf(text, sizeof(text), "unknown packet header %08x", header);
         fail(text);
         return false;
      }
      std::vector<uint32_t> joined;
      const uint32_t *data = words + n;
      if (length > count - n) {
         joined.assign(words + n, words + count);
         n = count;
         while (joined.size() < length && *consumed < left) {
            const nvk_stream_push &p = next[(*consumed)++];
            if (!p.words) {
               fail("indirect data is not mapped");
               return false;
            }
            words = p.words;
            count = p.bytes / 4;
            n = std::min<size_t>(length - joined.size(), count);
            joined.insert(joined.end(), words, words + n);
         }
         if (joined.size() != length) {
            fail("packet runs past the submission");
            return false;
         }
         data = joined.data();
      } else {
         n += length;
      }
      if (macro) {
         finish_draw();
         call_macro((addr - NVB197_CALL_MME_MACRO(0)) / 8, data, length);
         finish_draw();
         continue;
      }
      if (subc == 1 && addr == NVB1C0_NO_OPERATION && length == TG_GPU_QMD_RECORD_WORDS) {
         qmd_.assign(data, data + TG_GPU_QMD_WORDS);
         for (const auto &[word, value] : qmd_patches_)
            qmd_[word] = value;
         qmd_patches_.clear();
         continue;
      }
      /* Every command buffer starts with a NOP, and only primary ones go on
       * with this.  One which has nothing from NVK starts with the caches of
       * samplers and texture headers. */
      const bool primary = addr == NVB197_NO_OPERATION && n < count &&
                           NVVAL_GET(words[n], NVB06F, DMA_INCR, SUBCHANNEL) == 1 &&
                           NVVAL_GET(words[n], NVB06F, DMA_INCR, ADDRESS) * 4 == NVB1C0_INVALIDATE_SKED_CACHES;
      const bool alone = writer_ == QUEUE && addr == NVB197_INVALIDATE_SAMPLER_CACHE_NO_WFI && length == 2;
      if (subc == 0 && (primary || alone)) {
         counters.alone += alone;
         finish_draw();
         begin_commands();
      }
      uint32_t m = addr;
      for (uint32_t i = 0; i < length; i++) {
         method(subc, m, data[i]);
         if (op == NVB06F_DMA_INCR_OPCODE_VALUE || (op == NVB06F_DMA_ONEINCR_OPCODE_VALUE && !i))
            m += 4;
      }
      if (!error.empty())
         return false;
   }
   return true;
}

struct UnmappedRange {
   uint64_t base, end;
};

static bool
range_mapped(void *data, uint64_t base, uint64_t end, enum tg_gpu_pitch_access)
{
   if (nvk_stream_mapped(base, end))
      return true;
   *static_cast<UnmappedRange *>(data) = {base, end};
   return false;
}

/* Everything up to the longest packet boundary the KMD accepts is fine, so
 * what follows it is at fault. */
static size_t
first_bad_packet(const nvk_stream_push &push, const std::function<bool(size_t)> &accepted)
{
   const size_t total = push.bytes / 4;
   size_t good = 0;
   for (size_t n = 0; n < total;) {
      const bool immediate = NVVAL_GET(push.words[n], NVB06F, DMA_INCR, OPCODE) == NVB06F_DMA_IMMD_OPCODE_VALUE;
      n += 1 + (immediate || !push.words[n] ? 0 : NVVAL_GET(push.words[n], NVB06F, DMA_INCR, COUNT));
      if (n <= total && accepted(n))
         good = n;
   }
   return good;
}

void
StreamModel::fail_at(const char *what, const nvk_stream_push &push, uint32_t index, uint32_t count, size_t at)
{
   const size_t total = push.bytes / 4;
   const uint32_t header = at < total ? push.words[at] : 0;
   char text[256];
   snprintf(text, sizeof(text), "%s: push %u of %u, word %zu/%zu, header %08x (subchannel %u, %s)", what, index,
            count, at, total, header, (unsigned)NVVAL_GET(header, NVB06F, DMA_INCR, SUBCHANNEL),
            stream_method_name(NVVAL_GET(header, NVB06F, DMA_INCR, ADDRESS) * 4));
   std::string message = text;
   for (size_t i = at + 1; i < total && i < at + 5; i++) {
      snprintf(text, sizeof(text), "%s%08x", i == at + 1 ? ", followed by " : " ", push.words[i]);
      message += text;
   }
   fail(message);
}

bool
StreamModel::exec(const nvk_stream_push *pushes, uint32_t count, bool continues)
{
   counters.submissions++;
   counters.pushes += count;
   if (!continues)
      writer_ = QUEUE; /* the queue may bring its own state up to date first */

   std::vector<tg_win_exec_slice> slices(count);
   for (uint32_t i = 0; i < count; i++) {
      if (!pushes[i].words) {
         fail("push is not mapped");
         return false;
      }
      counters.words += pushes[i].bytes / 4;
      slices[i].addr = pushes[i].va;
      slices[i].size_B = pushes[i].bytes;
      slices[i].no_prefetch = pushes[i].no_prefetch;
      slices[i].incomplete = !pushes[i].no_prefetch && i + 1 < count && pushes[i + 1].no_prefetch;
   }

   /* The Windows transport turns each step below into one or more kernel
    * submissions; the KMD copies and checks them exactly like this. */
   for (uint32_t i = 0; validate && i < count;) {
      const tg_win_exec_packet step = tg_win_exec_plan_step(slices.data(), i, count, pushes[i].words);
      if (step.status != TG_WIN_EXEC_LINEAR && step.status != TG_WIN_EXEC_INDIRECT) {
         fail(std::string("Windows transport: ") + tg_win_exec_status_str(step.status));
         return false;
      }
      std::vector<uint32_t> &copy = validator_->snapshot;
      copy.assign(pushes[i].words, pushes[i].words + pushes[i].bytes / 4);
      if (step.indirect.suffix_offset)
         copy.insert(copy.end(), pushes[i + 2].words, pushes[i + 2].words + pushes[i + 2].bytes / 4);
      copy.reserve(copy.size() + 64); /* room for the QMD alignment move */
      const tg_gpu_command_va va = {TG_GPU_VA_LIMIT, TG_GPU_VA_LIMIT - (1u << 20), TG_GPU_VA_LIMIT};
      tg_gpu_command_info info = {};
      const size_t bytes = copy.size() * 4;
      const bool indirect = step.status == TG_WIN_EXEC_INDIRECT;
      const bool admitted = indirect ?
         tg_gpu_prepare_indirect_command_stream(copy.data(), bytes, &step.indirect, &va, &info) :
         tg_gpu_prepare_command_stream(copy.data(), bytes, &va, &info);
      if (!admitted) {
         const size_t at = first_bad_packet(pushes[i], [&](size_t n) {
            tg_gpu_command_info scratch;
            return tg_gpu_inspect_command_stream(pushes[i].words, n * 4, &va, &scratch);
         });
         fail_at("KMD rejected", pushes[i], i, count, at);
         return false;
      }
      UnmappedRange missing = {};
      if (!tg_gpu_check_stream_mappings(copy.data(), bytes, indirect ? &step.indirect : nullptr,
                                        &validator_->programs, range_mapped, &missing)) {
         const size_t at = first_bad_packet(pushes[i], [&](size_t n) {
            tg_gpu_program_state programs = validator_->programs;
            return tg_gpu_check_stream_mappings(copy.data(), n * 4, nullptr, &programs, range_mapped, &missing);
         });
         char text[96];
         snprintf(text, sizeof(text), "KMD mapping check (%" PRIx64 "..%" PRIx64 ") failed", missing.base,
                  missing.end);
         fail_at(text, pushes[i], i, count, at);
         return false;
      }
      counters.validated_bytes += bytes;
      i += step.consumed;
   }

   for (uint32_t i = 0; i < count; i++) {
      uint32_t consumed = 0;
      if (!packets(pushes[i].words, pushes[i].bytes / 4, pushes + i + 1, count - i - 1, &consumed))
         return false;
      finish_draw();
      i += consumed;
   }
   return error.empty();
}
