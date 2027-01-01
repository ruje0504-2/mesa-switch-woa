/* SPDX-License-Identifier: MIT
 *
 * Methods of the 3D engine of GM20B as words of a command buffer.
 *
 * What the state of Direct3D means to the hardware is written here the way NVK
 * does it in nvk_cmd_draw.c, from which the encodings come. The macros also
 * are NVK's: it loads them into the channel, and the KMD knows them by their
 * number and by the words of a call. Registers have the names of the public
 * class header.
 */
#pragma once

#include <stdint.h>

#include <vulkan/vulkan_core.h>

#include "nouveau/headers/drf.h"
#include "nouveau/headers/nvidia/classes/clb06f.h"
#include "nouveau/headers/nvidia/classes/clb197.h"
#include "nouveau/vulkan/nvk_mme_slots.h"

namespace tgd3d::gm20b {

/* ---- Packets. The 3D engine is subchannel 0. ---- */

/* The next words go to neighbouring registers. */
constexpr uint32_t increasing(uint32_t method, uint32_t words) { return 1u << 29 | words << 16 | method >> 2; }
/* All of them go to the same one. */
constexpr uint32_t repeated(uint32_t method, uint32_t words) { return 3u << 29 | words << 16 | method >> 2; }
/* The first word goes to the method, all others to the one behind it. */
constexpr uint32_t once(uint32_t method, uint32_t words) { return 5u << 29 | words << 16 | method >> 2; }
/* The value is in the packet itself, if it is that small. */
constexpr uint32_t IMMEDIATE_END = 1u << 13;
constexpr uint32_t immediate(uint32_t method, uint32_t value) { return 4u << 29 | value << 16 | method >> 2; }
constexpr uint32_t macro(nvk_mme slot, uint32_t words) { return once(NVB197_CALL_MME_MACRO(slot), words); }
constexpr uint32_t scratch(nvk_mme_scratch index) { return NVB197_SET_MME_SHADOW_SCRATCH(index); }

/* One register: one word if the value fits, otherwise two. */
static inline uint32_t *set(uint32_t *p, uint32_t method, uint32_t value)
{
   const bool small = value < IMMEDIATE_END;
   p[0] = small ? immediate(method, value) : increasing(method, 1);
   p[1] = value; /* overwritten by whatever comes next unless it belongs here */
   return p + (small ? 1 : 2);
}

/* The most words of that, and those of a packet with so many values. */
constexpr uint32_t SET_WORDS = 2;
constexpr uint32_t packet_words(uint32_t values) { return 1 + values; }

/* Bits which a macro is to replace in a scratch register, and their values. */
constexpr uint32_t masked(uint32_t value, uint32_t mask) { return value | mask << 16; }

static inline uint32_t float_bits(float value)
{
   uint32_t bits;
   __builtin_memcpy(&bits, &value, sizeof(bits));
   return bits;
}

/* ---- Order and caches ----
 *
 * NVK's barriers for everything are made of the same words when the 3D engine
 * has had the last ones. What compute shaders are launched with has a cache of
 * its own, which only their engine can drop. */

/* Waits until what came before is done and its writes are in memory. */
constexpr uint32_t WAIT_FOR_WRITES =
   immediate(NVB197_INVALIDATE_SHADER_CACHES, uint32_t(NVDEF(NVB197, INVALIDATE_SHADER_CACHES, DATA, TRUE) |
                                                       NVDEF(NVB197, INVALIDATE_SHADER_CACHES, FLUSH_DATA, TRUE)));
/* What comes next reads textures, buffers and constants from memory again. */
constexpr uint32_t DROP_TEXELS =
   immediate(NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI,
             uint32_t(NVDEF(NVB197, INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI, LINES, ALL)));
constexpr uint32_t DROP_CONSTANTS =
   immediate(NVB197_INVALIDATE_SHADER_CACHES_NO_WFI,
             uint32_t(NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT, TRUE)));
constexpr uint32_t DROP_BUFFERS =
   immediate(NVB197_INVALIDATE_SHADER_CACHES_NO_WFI,
             uint32_t(NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, GLOBAL_DATA, TRUE) |
                      NVDEF(NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT, TRUE)));
/* No engine gets the next command before all of them are idle. */
constexpr uint32_t WAIT_FOR_ENGINES = immediate(NVB06F_WFI, uint32_t(NVDEF(NVB06F, WFI, SCOPE, ALL)));

/* The headers of samplers and textures, which the CPU writes. A recording
 * begins with this packet, as it does for NVK. */
constexpr uint32_t DROP_HEADERS[3] = {
   increasing(NVB197_INVALIDATE_SAMPLER_CACHE_NO_WFI, 2),
   uint32_t(NVDEF(NVB197, INVALIDATE_SAMPLER_CACHE_NO_WFI, LINES, ALL)),
   uint32_t(NVDEF(NVB197, INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI, LINES, ALL)),
};
static_assert(NVB197_INVALIDATE_TEXTURE_HEADER_CACHE_NO_WFI == NVB197_INVALIDATE_SAMPLER_CACHE_NO_WFI + 4);

/* ---- Counters and time ----
 *
 * The four words of SET_REPORT_SEMAPHORE have the 3D engine write 16 bytes to
 * an address: a counter, or a value from the packet, and the time. */

constexpr uint32_t COUNT_FROM_ZERO =
   immediate(NVB197_CLEAR_REPORT_VALUE, uint32_t(NVDEF(NVB197, CLEAR_REPORT_VALUE, TYPE, ZPASS_PIXEL_CNT)));
constexpr uint32_t count_samples(bool enable) { return immediate(NVB197_SET_ZPASS_PIXEL_COUNT, enable); }
/* The number of samples, as soon as all draws before it have counted. */
constexpr uint32_t REPORT_SAMPLES =
   uint32_t(NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, OPERATION, REPORT_ONLY) |
            NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, FLUSH_DISABLE, TRUE) |
            NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, PIPELINE_LOCATION, ALL) |
            NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, REPORT, ZPASS_PIXEL_CNT64) |
            NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, STRUCTURE_SIZE, FOUR_WORDS));
/* The time when everything before it is done. */
constexpr uint32_t REPORT_TIME =
   uint32_t(NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, OPERATION, RELEASE) |
            NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, RELEASE, AFTER_ALL_PRECEEDING_WRITES_COMPLETE) |
            NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, PIPELINE_LOCATION, ALL) |
            NVDEF(NVB197, SET_REPORT_SEMAPHORE_D, STRUCTURE_SIZE, FOUR_WORDS));
constexpr uint32_t PUSH_WRITES = immediate(NVB197_FLUSH_PENDING_WRITES, 0);

/* ---- Render targets ----
 *
 * NVK keeps ten words for each view which can be one. Most of them go to
 * registers which follow each other. */

enum : uint32_t { TARGET_WORDS = 10, COLOR_LAYERS = 6, COLOR_COMPRESSION = 9,
                  DEPTH_SIZE = 5, DEPTH_LAYERS = 7, DEPTH_LAYER = 8, DEPTH_COMPRESSION = 9 };

/* In place of a target which is not there. */
constexpr uint32_t empty_target(uint32_t word, uint32_t layers)
{
   return word == 2 ? 64 : word == 4 ? NVB197_SET_COLOR_TARGET_FORMAT_V_DISABLED :
          word == 5 ? uint32_t(NVDEF(NVB197, SET_COLOR_TARGET_MEMORY, LAYOUT, BLOCKLINEAR)) :
          word == COLOR_LAYERS ? layers : word == COLOR_COMPRESSION ? NVB197_SET_COLOR_COMPRESSION_ENABLE_TRUE : 0;
}

/* Argument of the macro CLEAR: which parts of which target. */
constexpr uint32_t clear_color(uint32_t target)
{
   return uint32_t(NVDEF(NVB197, CLEAR_SURFACE, R_ENABLE, TRUE) | NVDEF(NVB197, CLEAR_SURFACE, G_ENABLE, TRUE) |
                   NVDEF(NVB197, CLEAR_SURFACE, B_ENABLE, TRUE) | NVDEF(NVB197, CLEAR_SURFACE, A_ENABLE, TRUE) |
                   NVVAL(NVB197, CLEAR_SURFACE, MRT_SELECT, target));
}
constexpr uint32_t clear_depth = uint32_t(NVDEF(NVB197, CLEAR_SURFACE, Z_ENABLE, TRUE));
constexpr uint32_t clear_stencil = uint32_t(NVDEF(NVB197, CLEAR_SURFACE, STENCIL_ENABLE, TRUE));

/* ---- Shader stages ----
 *
 * Each has a group of constant buffers of the same number, and is the pipeline
 * shader behind that: the first one is not in use. */

enum : uint32_t { GROUP_VS, GROUP_HS, GROUP_DS, GROUP_GS, GROUP_PS, GROUP_COUNT };

constexpr uint32_t no_shader(uint32_t group)
{
   return immediate(NVB197_SET_PIPELINE_SHADER(group + 1),
                    uint32_t(NVDEF(NVB197, SET_PIPELINE_SHADER, ENABLE, FALSE)) | (group + 1) << 4);
}
constexpr uint32_t same_shader(uint32_t group)
{
   return immediate(NVB197_SET_PIPELINE_SHADER(group + 1),
                    uint32_t(NVDEF(NVB197, SET_PIPELINE_SHADER, ENABLE, TRUE)) | (group + 1) << 4);
}

constexpr uint32_t constant_buffer(uint32_t group, uint32_t slot, bool valid)
{
   return immediate(NVB197_BIND_GROUP_CONSTANT_BUFFER(group), uint32_t(valid) | slot << 4);
}
constexpr uint32_t CONSTANT_BUFFER_LIMIT = 1u << 16, CONSTANT_BUFFER_ALIGNMENT = 256;

/* ---- Rasterizer ---- */

/* Bit of the macro SET_TESS_PARAMS, which every tessellation shader sets the
 * others of. */
constexpr uint32_t TESS_LOWER_LEFT = 1u << 6;

/* Clip coordinates go to the viewport as they are. */
constexpr uint32_t viewport_swizzle =
   uint32_t(NVDEF(NVB197, SET_VIEWPORT_COORDINATE_SWIZZLE, X, POS_X) |
            NVDEF(NVB197, SET_VIEWPORT_COORDINATE_SWIZZLE, Y, POS_Y) |
            NVDEF(NVB197, SET_VIEWPORT_COORDINATE_SWIZZLE, Z, POS_Z) |
            NVDEF(NVB197, SET_VIEWPORT_COORDINATE_SWIZZLE, W, POS_W));

enum : uint32_t {
   RASTER_CLIP_CONTROL, RASTER_FRONT_MODE, RASTER_BACK_MODE, RASTER_CULL, RASTER_CULL_FACE, RASTER_FRONT_FACE,
   RASTER_OFFSET_POINT, RASTER_OFFSET_LINE, RASTER_OFFSET_FILL, RASTER_BIAS_FORMAT, RASTER_BIAS, RASTER_SLOPE_BIAS,
   RASTER_BIAS_CLAMP, RASTER_COUNT
};
constexpr uint16_t raster_methods[RASTER_COUNT] = {
   NVB197_SET_VIEWPORT_CLIP_CONTROL, NVB197_SET_FRONT_POLYGON_MODE, NVB197_SET_BACK_POLYGON_MODE,
   NVB197_OGL_SET_CULL, NVB197_OGL_SET_CULL_FACE, NVB197_OGL_SET_FRONT_FACE,
   NVB197_SET_POLY_OFFSET_POINT, NVB197_SET_POLY_OFFSET_LINE, NVB197_SET_POLY_OFFSET_FILL,
   NVB197_SET_DEPTH_BIAS_CONTROL, NVB197_SET_DEPTH_BIAS, NVB197_SET_SLOPE_SCALE_DEPTH_BIAS,
   NVB197_SET_DEPTH_BIAS_CLAMP,
};

/* Depth is clipped by the geometry clipper with a tight guard band, before the
 * depth bias. Without a clamp to the depth range of the viewport, a target
 * which is not of floating-point numbers still needs one to [0, 1]. */
constexpr uint32_t clip_control(bool clip, bool clamp, bool float_depth)
{
   return uint32_t(
      (!clamp && !float_depth ? NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, MIN_Z_ZERO_MAX_Z_ONE, TRUE) :
                                NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, MIN_Z_ZERO_MAX_Z_ONE, FALSE)) |
      NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, PIXEL_MIN_Z, CLAMP) |
      NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, PIXEL_MAX_Z, CLAMP) |
      NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, GEOMETRY_GUARDBAND, SCALE_256) |
      NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, LINE_POINT_CULL_GUARDBAND, SCALE_256) |
      (clip ? NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, GEOMETRY_CLIP, FRUSTUM_XYZ_CLIP) |
              NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, GEOMETRY_GUARDBAND_Z, SCALE_1) :
              NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, GEOMETRY_CLIP, FRUSTUM_XY_CLIP) |
              NVDEF(NVB197, SET_VIEWPORT_CLIP_CONTROL, GEOMETRY_GUARDBAND_Z, SCALE_256)));
}

constexpr uint32_t polygon_mode(uint32_t mode)
{
   return mode == VK_POLYGON_MODE_LINE ? NVB197_SET_FRONT_POLYGON_MODE_V_LINE : NVB197_SET_FRONT_POLYGON_MODE_V_FILL;
}

constexpr uint32_t cull_face(uint32_t mode)
{
   return mode == VK_CULL_MODE_FRONT_BIT ? NVB197_OGL_SET_CULL_FACE_V_FRONT :
          mode == VK_CULL_MODE_FRONT_AND_BACK ? NVB197_OGL_SET_CULL_FACE_V_FRONT_AND_BACK :
                                                NVB197_OGL_SET_CULL_FACE_V_BACK;
}

/* What one unit of the bias is: the least difference which the depth format has
 * room for around the value at hand, or always that of its integers. */
constexpr uint32_t DEPTH_BIAS_BY_FORMAT =
   uint32_t(NVDEF(NVB197, SET_DEPTH_BIAS_CONTROL, DEPTH_FORMAT_DEPENDENT, TRUE));
constexpr uint32_t DEPTH_BIAS_PLAIN =
   uint32_t(NVDEF(NVB197, SET_DEPTH_BIAS_CONTROL, DEPTH_FORMAT_DEPENDENT, FALSE));

/* As in Vulkan the origin is in the upper left, which turns the names around. */
constexpr uint32_t front_face(uint32_t face)
{
   return face == VK_FRONT_FACE_CLOCKWISE ? NVB197_OGL_SET_FRONT_FACE_V_CW : NVB197_OGL_SET_FRONT_FACE_V_CCW;
}

/* ---- Depth and stencil ---- */

enum : uint32_t {
   DEPTH_TEST, DEPTH_WRITE, DEPTH_FUNC, STENCIL_TEST,
   STENCIL_FRONT,                     /* fail, depth fail, pass, compare */
   STENCIL_BACK = STENCIL_FRONT + 4,
   STENCIL_READ_MASK = STENCIL_BACK + 4, STENCIL_BACK_READ_MASK, STENCIL_WRITE_MASK, STENCIL_BACK_WRITE_MASK,
   STENCIL_REFERENCE, STENCIL_BACK_REFERENCE, DEPTH_STENCIL_COUNT
};
constexpr uint16_t depth_stencil_methods[DEPTH_STENCIL_COUNT] = {
   NVB197_SET_DEPTH_TEST, NVB197_SET_DEPTH_WRITE, NVB197_SET_DEPTH_FUNC, NVB197_SET_STENCIL_TEST,
   NVB197_SET_STENCIL_OP_FAIL, NVB197_SET_STENCIL_OP_ZFAIL, NVB197_SET_STENCIL_OP_ZPASS, NVB197_SET_STENCIL_FUNC,
   NVB197_SET_BACK_STENCIL_OP_FAIL, NVB197_SET_BACK_STENCIL_OP_ZFAIL, NVB197_SET_BACK_STENCIL_OP_ZPASS,
   NVB197_SET_BACK_STENCIL_FUNC,
   NVB197_SET_STENCIL_FUNC_MASK, NVB197_SET_BACK_STENCIL_FUNC_MASK, NVB197_SET_STENCIL_MASK,
   NVB197_SET_BACK_STENCIL_MASK, NVB197_SET_STENCIL_FUNC_REF, NVB197_SET_BACK_STENCIL_FUNC_REF,
};

constexpr uint32_t compare_op(uint32_t op) { return NVB197_SET_DEPTH_FUNC_V_OGL_NEVER + op; }
static_assert(compare_op(VK_COMPARE_OP_LESS) == NVB197_SET_DEPTH_FUNC_V_OGL_LESS &&
              compare_op(VK_COMPARE_OP_EQUAL) == NVB197_SET_DEPTH_FUNC_V_OGL_EQUAL &&
              compare_op(VK_COMPARE_OP_LESS_OR_EQUAL) == NVB197_SET_DEPTH_FUNC_V_OGL_LEQUAL &&
              compare_op(VK_COMPARE_OP_GREATER) == NVB197_SET_DEPTH_FUNC_V_OGL_GREATER &&
              compare_op(VK_COMPARE_OP_NOT_EQUAL) == NVB197_SET_DEPTH_FUNC_V_OGL_NOTEQUAL &&
              compare_op(VK_COMPARE_OP_GREATER_OR_EQUAL) == NVB197_SET_DEPTH_FUNC_V_OGL_GEQUAL &&
              compare_op(VK_COMPARE_OP_ALWAYS) == NVB197_SET_DEPTH_FUNC_V_OGL_ALWAYS);

constexpr uint32_t stencil_op(uint32_t op) { return NVB197_SET_STENCIL_OP_FAIL_V_D3D_KEEP + op; }
static_assert(stencil_op(VK_STENCIL_OP_ZERO) == NVB197_SET_STENCIL_OP_FAIL_V_D3D_ZERO &&
              stencil_op(VK_STENCIL_OP_REPLACE) == NVB197_SET_STENCIL_OP_FAIL_V_D3D_REPLACE &&
              stencil_op(VK_STENCIL_OP_INCREMENT_AND_CLAMP) == NVB197_SET_STENCIL_OP_FAIL_V_D3D_INCRSAT &&
              stencil_op(VK_STENCIL_OP_DECREMENT_AND_CLAMP) == NVB197_SET_STENCIL_OP_FAIL_V_D3D_DECRSAT &&
              stencil_op(VK_STENCIL_OP_INVERT) == NVB197_SET_STENCIL_OP_FAIL_V_D3D_INVERT &&
              stencil_op(VK_STENCIL_OP_INCREMENT_AND_WRAP) == NVB197_SET_STENCIL_OP_FAIL_V_D3D_INCR &&
              stencil_op(VK_STENCIL_OP_DECREMENT_AND_WRAP) == NVB197_SET_STENCIL_OP_FAIL_V_D3D_DECR);

/* ---- Output merger ---- */

constexpr uint32_t logic_op(uint32_t op) { return NVB197_SET_LOGIC_OP_FUNC_V_CLEAR + op; }
static_assert(logic_op(VK_LOGIC_OP_AND) == NVB197_SET_LOGIC_OP_FUNC_V_AND &&
              logic_op(VK_LOGIC_OP_COPY) == NVB197_SET_LOGIC_OP_FUNC_V_COPY &&
              logic_op(VK_LOGIC_OP_NO_OP) == NVB197_SET_LOGIC_OP_FUNC_V_NOOP &&
              logic_op(VK_LOGIC_OP_XOR) == NVB197_SET_LOGIC_OP_FUNC_V_XOR &&
              logic_op(VK_LOGIC_OP_EQUIVALENT) == NVB197_SET_LOGIC_OP_FUNC_V_EQUIV &&
              logic_op(VK_LOGIC_OP_OR_INVERTED) == NVB197_SET_LOGIC_OP_FUNC_V_OR_INVERTED &&
              logic_op(VK_LOGIC_OP_NAND) == NVB197_SET_LOGIC_OP_FUNC_V_NAND &&
              logic_op(VK_LOGIC_OP_SET) == NVB197_SET_LOGIC_OP_FUNC_V_SET);

constexpr uint32_t blend_op(VkBlendOp op)
{
   switch (op) {
   case VK_BLEND_OP_SUBTRACT: return NVB197_SET_BLEND_COLOR_OP_V_OGL_FUNC_SUBTRACT;
   case VK_BLEND_OP_REVERSE_SUBTRACT: return NVB197_SET_BLEND_COLOR_OP_V_OGL_FUNC_REVERSE_SUBTRACT;
   case VK_BLEND_OP_MIN: return NVB197_SET_BLEND_COLOR_OP_V_OGL_MIN;
   case VK_BLEND_OP_MAX: return NVB197_SET_BLEND_COLOR_OP_V_OGL_MAX;
   default: return NVB197_SET_BLEND_COLOR_OP_V_OGL_FUNC_ADD;
   }
}

constexpr uint32_t blend_factor(VkBlendFactor factor)
{
   switch (factor) {
   case VK_BLEND_FACTOR_ZERO: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_ZERO;
   case VK_BLEND_FACTOR_SRC_COLOR: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_SRC_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_ONE_MINUS_SRC_COLOR;
   case VK_BLEND_FACTOR_DST_COLOR: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_DST_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_ONE_MINUS_DST_COLOR;
   case VK_BLEND_FACTOR_SRC_ALPHA: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_SRC_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_ONE_MINUS_SRC_ALPHA;
   case VK_BLEND_FACTOR_DST_ALPHA: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_DST_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_ONE_MINUS_DST_ALPHA;
   case VK_BLEND_FACTOR_CONSTANT_COLOR: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR:
      return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_ONE_MINUS_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_CONSTANT_ALPHA: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA:
      return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_ONE_MINUS_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_SRC_ALPHA_SATURATE;
   case VK_BLEND_FACTOR_SRC1_COLOR: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_SRC1COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_INVSRC1COLOR;
   case VK_BLEND_FACTOR_SRC1_ALPHA: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_SRC1ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_INVSRC1ALPHA;
   default: return NVB197_SET_BLEND_COLOR_SOURCE_COEFF_V_OGL_ONE;
   }
}

/* Color output n of the shader goes to target n. The hardware wants one. */
constexpr uint32_t target_select(uint32_t count)
{
   uint32_t value = count ? count : 1;
   for (uint32_t i = 0; i < 8; ++i)
      value |= i << (4 + 3 * i);
   return value;
}

/* ---- Vertices ---- */

constexpr uint32_t primitive_topology(VkPrimitiveTopology topology)
{
   switch (topology) {
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return NVB197_SET_PRIMITIVE_TOPOLOGY_V_POINTLIST;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: return NVB197_SET_PRIMITIVE_TOPOLOGY_V_LINELIST;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return NVB197_SET_PRIMITIVE_TOPOLOGY_V_LINESTRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: return NVB197_SET_PRIMITIVE_TOPOLOGY_V_TRIANGLESTRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return NVB197_SET_PRIMITIVE_TOPOLOGY_V_LEGACY_TRIANGLEFAN;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: return NVB197_SET_PRIMITIVE_TOPOLOGY_V_LINELIST_ADJCY;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return NVB197_SET_PRIMITIVE_TOPOLOGY_V_LINESTRIP_ADJCY;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY:
      return NVB197_SET_PRIMITIVE_TOPOLOGY_V_TRIANGLELIST_ADJCY;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY:
      return NVB197_SET_PRIMITIVE_TOPOLOGY_V_TRIANGLESTRIP_ADJCY;
   case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return NVB197_SET_PRIMITIVE_TOPOLOGY_V_PATCHLIST;
   default: return NVB197_SET_PRIMITIVE_TOPOLOGY_V_TRIANGLELIST;
   }
}

/* ---- Draws ----
 *
 * NVK's macros, which come first, take any draw. A packed draw is a word: where
 * it starts, how many vertices or indices there are, and the topology. For each
 * size of an index there is a method. Anything larger is said in three packets.
 */

constexpr uint32_t PACKED_START_END = 1u << 16, PACKED_COUNT_END = 1u << 12;
constexpr uint32_t packed_draw(uint32_t start, uint32_t count) { return start | count << 16; }

/* A packet of them takes one more by its header, until that has this bit. */
constexpr uint32_t ONE_MORE_DRAW = 1u << 16, NO_MORE_DRAWS = 1024 * ONE_MORE_DRAW;

/* The topology as it is in a packed draw and in BEGIN, which have other numbers
 * than the register. While that is in charge nothing depends on them. */
constexpr uint32_t begin_op(VkPrimitiveTopology topology)
{
   switch (topology) {
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return NVB197_BEGIN_OP_POINTS;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST: return NVB197_BEGIN_OP_LINES;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return NVB197_BEGIN_OP_LINE_STRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: return NVB197_BEGIN_OP_TRIANGLE_STRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return NVB197_BEGIN_OP_TRIANGLE_FAN;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY: return NVB197_BEGIN_OP_LINELIST_ADJCY;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return NVB197_BEGIN_OP_LINESTRIP_ADJCY;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY: return NVB197_BEGIN_OP_TRIANGLELIST_ADJCY;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return NVB197_BEGIN_OP_TRIANGLESTRIP_ADJCY;
   case VK_PRIMITIVE_TOPOLOGY_PATCH_LIST: return NVB197_BEGIN_OP_PATCH;
   default: return NVB197_BEGIN_OP_TRIANGLES;
   }
}
constexpr uint32_t PACKED_TOPOLOGY_SHIFT = 28;

constexpr uint32_t PACKED_VERTICES = NVB197_DRAW_VERTEX_ARRAY_BEGIN_END_INSTANCE_FIRST;
constexpr uint32_t packed_indices(bool wide)
{
   return wide ? NVB197_DRAW_INDEX_BUFFER32_BEGIN_END_INSTANCE_FIRST :
                 NVB197_DRAW_INDEX_BUFFER16_BEGIN_END_INSTANCE_FIRST;
}

/* An attribute which no element supplies reads as zeros. */
constexpr uint32_t inactive_attribute =
   uint32_t(NVDEF(NVB197, SET_VERTEX_ATTRIBUTE_A, SOURCE, INACTIVE) |
            NVDEF(NVB197, SET_VERTEX_ATTRIBUTE_A, COMPONENT_BIT_WIDTHS, R32_G32_B32_A32) |
            NVDEF(NVB197, SET_VERTEX_ATTRIBUTE_A, NUMERICAL_TYPE, NUM_FLOAT));

} // namespace tgd3d::gm20b
