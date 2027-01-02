/* SPDX-License-Identifier: MIT
 *
 * Render passes for GM20B in tgd3d's own words, see gm20b/native.h.
 *
 * Which registers there are, and what goes into them, is the same as in
 * nvk_cmd_draw.c and nvk_cmd_clear.c, down to the arithmetic of viewports. The
 * KMD knows the packets which NVK makes and rejects others, so where it is
 * particular about their form there is a comment.
 */
#include "gm20b/native.h"
#include "gm20b/tgd3d_gm20b_shader.h"

#include <string.h>

namespace tgd3d {

using namespace gm20b;

/* ---- Room in the command buffer ---- */

static_assert(CommandMemory::PIECE_WORDS == NVK_TGD3D_NATIVE_PIECE &&
              NATIVE_ROOM + CommandMemory::LAST_WORDS <= CommandMemory::PIECE_WORDS);

[[gnu::noinline, gnu::cold]]
void native_grow(Device *dev)
{
   /* What is full now can be a submission of its own. None ends while the copy
    * engine is at work: the system may move memory as soon as it is over. */
   native_finish_copies(dev);
   if (!dev->commands.grow())
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
}

/* Takes the cursor over, with room for at least so many words. */
static uint32_t *take_cursor(Device *dev, uint32_t words)
{
   NativeState &n = dev->native;
   CommandMemory &m = dev->commands;
   if (m.next) {
      if (m.end - m.next < ptrdiff_t(words))
         native_grow(dev);
      n.next = m.next;
      n.end = m.end;
   } else {
      const auto &w = dev->gmWriter;
      dev->vk.Native.reserve(dev->cmd, words);
      n.base = n.next = *w.cursor;
      n.end = *w.bound;
      /* NVK has this much even when it runs out of memory, and then fails the
       * command buffer. Nobody may write behind it. */
      if (n.end - n.next < ptrdiff_t(words))
         __builtin_trap();
   }
   native_asks(n, words);
   return n.next;
}

/* Gives it back behind the words from here. */
static void return_cursor(Device *dev)
{
   NativeState &n = dev->native;
   CommandMemory &m = dev->commands;
   native_kept(n);
   /* No draw may join a packet from before: it may be with NVK already, and when
    * the memory is in use again, an unrelated word may be where that was. */
   n.joins[0] = n.joins[1] = NativeState::NO_PACKET;
   /* Somebody else has written in the same place, or somebody here behind the
    * end. None of this may be executed. What NVK has stays as it is. */
   const auto &w = dev->gmWriter;
   if (__builtin_expect((!m.next && *w.cursor != n.base) || n.next > n.end, false)) {
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
      return;
   }
   if (m.next) {
      m.next = n.next;
      return;
   }
   /* As in nvk_cmd_buffer_push_commit(), NVK may not add to the last packet. */
   *w.limit = *w.cursor = n.next;
   *w.last = nullptr;
}

[[gnu::noinline]]
uint32_t *native_more(Device *dev, uint32_t words)
{
   return_cursor(dev);
   return take_cursor(dev, words);
}

void NativeGap::pause()
{
   return_cursor(dev);
   dev->native.next = dev->native.end = nullptr;
}

void NativeGap::resume()
{
   take_cursor(dev, 1);
}

/* ---- Passes ---- */

/* What unordered access views, captured vertices, and textures in slots without
 * a handle need is in descriptor sets, or NVK keeps track of it. */
static Shader::Native classify(const Device *dev, const Shader *shader)
{
   bool sets = shader->uavMask || shader->so;
   for (uint32_t slot = dev->directSrvs; slot < D3D_SRV_SLOTS; ++slot)
      sets |= shader->reads_srv(slot);
   return sets ? Shader::Native::Unfit : Shader::Native::Fits;
}

bool native_fits(Device *dev)
{
   if (dev->native.refused)
      return false;
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; ++s) {
      Shader *shader = dev->stage[s].shader;
      if (!shader || shader->native == Shader::Native::Fits)
         continue;
      if (shader->native == Shader::Native::Unknown)
         shader->native = classify(dev, shader);
      if (shader->native == Shader::Native::Unfit)
         return false;
   }
   return !dev->rasterizer || !dev->rasterizer->forceSampleCount;
}

static bool float_depth(VkFormat format)
{
   return format == VK_FORMAT_D32_SFLOAT || format == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

/* What a pass draws into: words as from nvk_tgd3d_native_api::get_target(). */
struct PassTargets {
   uint32_t colors = 0; /* which of these there are */
   const uint32_t *color[NativeHardware::TARGETS], *depth = nullptr;
   bool stencil = false, floatDepth = false;
   VkExtent2D size = {};
   uint32_t layers = 0;
};

/* Is there a place for its words? */
static bool can_begin(const Device *dev)
{
   const auto &w = dev->gmWriter;
   return dev->native.enabled && (dev->commands.next || (w.cursor && *w.result == VK_SUCCESS));
}

/* Within both of its callers, which know most of `targets` */
[[gnu::always_inline]] static inline void begin_pass(Device *dev, const PassTargets &targets)
{
   constexpr uint32_t TARGETS = NativeHardware::TARGETS;
   NativeState &n = dev->native;
   const uint32_t *const depth = targets.depth;

   NativeHardware &hw = dev->hardware;
   if (dev->cmd && !dev->vk.Native.take(dev->cmd))
      n.known = false;
   if (!n.known) {
      n.known = true;
      memset(&hw, 0xff, offsetof(NativeHardware, shaders));
      memset(hw.shaders, 0, sizeof(hw.shaders));
      bindings_reset(dev);
   }
   n.touched = true;
   n.firstDraw = dev->stats.draws;
   ++dev->stats.nativePasses;

   /* What the state of Direct3D means depends on these as well. Whoever
    * replaces a target has seen to the blend state. */
   if (n.floatDepth != targets.floatDepth)
      dev->dirty |= DIRTY_RASTERIZER;
   if (n.depth != (depth != nullptr) || n.stencil != targets.stencil)
      dev->dirty |= DIRTY_DEPTH_STENCIL;
   n.floatDepth = targets.floatDepth;
   n.depth = depth != nullptr;
   n.stencil = targets.stencil;
   n.colors = uint8_t(targets.colors);

   uint32_t *p = take_cursor(dev, 160);
   if (hw.passUnknown) {
      hw.passUnknown = 0;
      *p++ = immediate(scratch(NVK_MME_SCRATCH_VIEW_MASK), 0);
      *p++ = immediate(NVB197_SET_ACTIVE_ZCULL_REGION, 0x3f); /* none */
      *p++ = immediate(NVB197_SET_ANTI_ALIAS, NVB197_SET_ANTI_ALIAS_SAMPLES_MODE_1X1);
      for (const auto masks : {NVK_MME_SCRATCH_SAMPLE_MASKS_2PASS_0, NVK_MME_SCRATCH_SAMPLE_MASKS_4PASS_0}) {
         *p++ = increasing(scratch(masks), 4);
         p[0] = p[1] = p[2] = p[3] = 0;
         p += 4;
      }
      *p++ = macro(NVK_MME_SET_ANTI_ALIAS, 1);
      *p++ = masked(0, 0xf0); /* log2 of the samples */
   }
   const uint32_t area[2] = {targets.size.width << 16, targets.size.height << 16};
   if (hw.area[0] != area[0] || hw.area[1] != area[1]) {
      p[0] = increasing(NVB197_SET_SURFACE_CLIP_HORIZONTAL, 2);
      p[1] = hw.area[0] = area[0];
      p[2] = hw.area[1] = area[1];
      p += 3;
   }

   /* Every target is something: colors which nobody takes go to an empty one,
    * and there are no pointers left over from the pass before. The KMD wants
    * the nine words of a target in one packet. */
   const uint32_t layers = targets.layers;
   if (hw.emptyLayers != layers) {
      hw.emptyLayers = layers;
      hw.emptyUnknown = ~0u;
   }
   for (uint32_t i = 0; i < TARGETS; ++i) {
      const uint32_t bit = 1u << i;
      uint32_t want[TARGET_WORDS];
      if (targets.colors & bit) {
         memcpy(want, targets.color[i], sizeof(want));
         want[COLOR_LAYERS] = layers;
         if (!(hw.colorUnknown & bit) && !memcmp(hw.color[i], want, sizeof(want)))
            continue;
         memcpy(hw.color[i], want, sizeof(want));
         hw.colorUnknown &= ~bit;
         hw.emptyUnknown |= bit;
      } else {
         if (!(hw.emptyUnknown & bit))
            continue;
         for (uint32_t word = 0; word < TARGET_WORDS; ++word)
            want[word] = empty_target(word, layers);
         hw.emptyUnknown &= ~bit;
         hw.colorUnknown |= bit;
      }
      *p++ = increasing(NVB197_SET_COLOR_TARGET_A(i), COLOR_COMPRESSION);
      memcpy(p, want, COLOR_COMPRESSION * sizeof(uint32_t));
      p = set(p + COLOR_COMPRESSION, NVB197_SET_COLOR_COMPRESSION(i), want[COLOR_COMPRESSION]);
   }
   if (depth) {
      uint32_t want[TARGET_WORDS];
      memcpy(want, depth, sizeof(want));
      want[DEPTH_LAYERS] += layers;
      if (hw.depthTargets != 1 || memcmp(hw.depth, want, sizeof(want))) {
         memcpy(hw.depth, want, sizeof(want));
         hw.depthTargets = 1;
         /* The KMD wants these packets in this order. */
         *p++ = increasing(NVB197_SET_ZT_A, DEPTH_SIZE);
         memcpy(p, want, DEPTH_SIZE * sizeof(uint32_t));
         p += DEPTH_SIZE;
         *p++ = immediate(NVB197_SET_ZT_SELECT, 1);
         *p++ = increasing(NVB197_SET_ZT_SIZE_A, 3);
         memcpy(p, want + DEPTH_SIZE, 3 * sizeof(uint32_t));
         p += 3;
         p = set(p, NVB197_SET_ZT_LAYER, want[DEPTH_LAYER]);
         p = set(p, NVB197_SET_Z_COMPRESSION, want[DEPTH_COMPRESSION]);
         *p++ = immediate(NVB197_SET_ZT_SPARSE, NVB197_SET_ZT_SPARSE_ENABLE_FALSE);
      }
   } else if (hw.depthTargets) {
      hw.depthTargets = 0;
      *p++ = immediate(NVB197_SET_ZT_SELECT, 0);
   }
   n.next = p;
}

bool native_begin(Device *dev, const VkRenderingInfo &info, VkFormat depthFormat)
{
   if (info.pNext || !can_begin(dev))
      return false;
   /* The ones with several samples are for NVK, and so are linear ones. */
   const auto get_target = dev->vk.Native.get_target;
   PassTargets targets;
   for (uint32_t i = 0; i < info.colorAttachmentCount; ++i) {
      if (const VkImageView view = info.pColorAttachments[i].imageView) {
         targets.color[i] = get_target(view);
         if (!targets.color[i])
            return false;
         targets.colors |= 1u << i;
      }
   }
   if (info.pDepthAttachment && !(targets.depth = get_target(info.pDepthAttachment->imageView)))
      return false;
   targets.stencil = info.pStencilAttachment != nullptr;
   targets.floatDepth = targets.depth && float_depth(depthFormat);
   targets.size = info.renderArea.extent;
   targets.layers = info.layerCount;
   begin_pass(dev, targets);

   NativeClear clear;
   auto clears = [](const VkRenderingAttachmentInfo *a) { return a && a->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR; };
   for (uint32_t i = 0; i < info.colorAttachmentCount; ++i) {
      if ((targets.colors & 1u << i) && clears(&info.pColorAttachments[i])) {
         clear.colors |= 1u << i;
         clear.color[i] = &info.pColorAttachments[i].clearValue.color;
      }
   }
   if (clears(info.pDepthAttachment)) {
      clear.depth = true;
      clear.value.depth = info.pDepthAttachment->clearValue.depthStencil.depth;
   }
   if (clears(info.pStencilAttachment)) {
      clear.stencil = true;
      clear.value.stencil = info.pStencilAttachment->clearValue.depthStencil.stencil;
   }
   if (clear.colors || clear.depth || clear.stencil) {
      const VkClearRect all = {info.renderArea, 0, info.layerCount};
      clear.rects = &all;
      clear.count = 1;
      uint32_t *p = native_room(dev, 2);
      p[0] = increasing(NVB197_SET_RENDER_ENABLE_OVERRIDE, 1);
      p[1] = NVB197_SET_RENDER_ENABLE_OVERRIDE_MODE_ALWAYS_RENDER;
      dev->native.next = p + 2;
      native_clear(dev, clear);
      p = native_room(dev, 2);
      p[0] = increasing(NVB197_SET_RENDER_ENABLE_OVERRIDE, 1);
      p[1] = NVB197_SET_RENDER_ENABLE_OVERRIDE_MODE_USE_RENDER_ENABLE;
      dev->native.next = p + 2;
   }
   return true;
}

bool native_begin(Device *dev, const uint32_t *target, VkExtent2D size, uint32_t layers)
{
   if (!can_begin(dev))
      return false;
   PassTargets targets;
   targets.colors = 1;
   targets.color[0] = target;
   targets.size = size;
   targets.layers = layers;
   begin_pass(dev, targets);
   return true;
}

void native_end(Device *dev)
{
   const uint32_t draws = dev->stats.draws - dev->native.firstDraw;
   dev->stats.nativeDraws += draws;
   dev->stats.gm20bDraws += draws;
   return_cursor(dev);
   dev->native.next = dev->native.end = nullptr;
}

/* ---- Queries ---- */

/* Behind everything so far. Draws of a pass of NVK's do not ask what is waiting
 * here. */
template<typename... Words> static void insert(Device *dev, Words... words)
{
   if (!dev->native.next) {
      native_words(dev, words...);
      if (dev->rendering)
         cmd_nvk(dev);
      return;
   }
   uint32_t *p = native_room(dev, sizeof...(words));
   ((*p++ = words), ...);
   dev->native.next = p;
}

void native_count(Device *dev)
{
   insert(dev, COUNT_FROM_ZERO, count_samples(true));
}

void native_counted(Device *dev, uint64_t address)
{
   insert(dev, increasing(NVB197_SET_REPORT_SEMAPHORE_A, 4), uint32_t(address >> 32), uint32_t(address), 0u, REPORT_SAMPLES,
          PUSH_WRITES, count_samples(false));
}

void native_time(Device *dev, uint64_t address)
{
   insert(dev, PUSH_WRITES,
          increasing(NVB197_SET_REPORT_SEMAPHORE_A, 4), uint32_t(address >> 32), uint32_t(address), 1u, REPORT_TIME);
}

/* ---- Clears ---- */

void native_clear(Device *dev, const NativeClear &clear)
{
   constexpr uint32_t start = 2 + SET_WORDS, value = packet_words(4), rect = packet_words(2) + packet_words(2);
   constexpr uint32_t once = start + NativeHardware::TARGETS * (value + rect);
   static_assert(once <= NATIVE_ROOM && start + value + NativeClear::RECTS * rect <= NATIVE_ROOM);
   uint32_t *p = native_room(dev, clear.count == 1 ? once : start + value + clear.count * rect);
   *p++ = immediate(NVB197_SET_CLEAR_SURFACE_CONTROL,
                    uint32_t(NVDEF(NVB197, SET_CLEAR_SURFACE_CONTROL, USE_CLEAR_RECT, TRUE)));
   if (clear.depth)
      p = set(p, NVB197_SET_Z_CLEAR_VALUE, float_bits(clear.value.depth));
   if (clear.stencil)
      *p++ = immediate(NVB197_SET_STENCIL_CLEAR_VALUE, clear.value.stencil & 0xff);
   auto edges = [&p](const VkRect2D &r) {
      const uint32_t x = uint32_t(r.offset.x), y = uint32_t(r.offset.y);
      p[0] = increasing(NVB197_SET_CLEAR_RECT_HORIZONTAL, 2);
      p[1] = x | (x + r.extent.width) << 16;
      p[2] = y | (y + r.extent.height) << 16;
      p += 3;
   };
   auto surfaces = [&p](uint32_t payload, uint32_t layers) {
      p[0] = macro(NVK_MME_CLEAR, 2);
      p[1] = payload;
      p[2] = layers;
      p += 3;
   };
   edges(clear.rects[0].rect);
   /* Depth and stencil go along with the first color. */
   uint32_t what = (clear.depth ? clear_depth : 0) | (clear.stencil ? clear_stencil : 0);
   uint32_t colors = clear.colors;
   for (;;) {
      if (colors) {
         const uint32_t i = __builtin_ctz(colors);
         colors &= colors - 1;
         what |= clear_color(i);
         *p++ = increasing(NVB197_SET_COLOR_CLEAR_VALUE(0), 4);
         memcpy(p, clear.color[i]->uint32, 4 * sizeof(uint32_t));
         p += 4;
      }
      surfaces(what, clear.rects[0].layerCount);
      if (!colors)
         break;
      what = 0;
   }
   for (uint32_t r = 1; r < clear.count; ++r) {
      edges(clear.rects[r].rect);
      surfaces(what, clear.rects[r].layerCount);
   }
   dev->native.next = p;
}

/* ---- State ---- */

/* Writes the registers which get another value, but for those in `except`: what
 * they have makes no difference now. */
template<uint32_t N>
[[gnu::always_inline]] static inline uint32_t *update(uint32_t *p, NativeRegisters<N> &hw, const uint16_t (&methods)[N],
                               const uint32_t (&want)[N], uint32_t except = 0)
{
   uint32_t changed = hw.unknown;
   for (uint32_t i = 0; i < N; ++i)
      changed |= uint32_t(hw.value[i] != want[i]) << i;
   changed &= NativeRegisters<N>::ALL & ~except;
   hw.unknown &= ~changed;
   for (; changed; changed &= changed - 1) {
      const uint32_t i = __builtin_ctz(changed);
      p = set(p, methods[i], hw.value[i] = want[i]);
   }
   return p;
}

/* The same for those of `count` from `first` on, which are neighbours. */
template<uint32_t N>
static inline uint32_t *update_row(uint32_t *p, NativeRegisters<N> &hw, uint32_t method, uint32_t first, uint32_t count,
                                   const uint32_t (&want)[N])
{
   const uint32_t row = ((1u << count) - 1) << first;
   if (!(hw.unknown & row) && !memcmp(hw.value + first, want + first, count * sizeof(uint32_t)))
      return p;
   hw.unknown &= ~row;
   *p++ = increasing(method, count);
   memcpy(p, want + first, count * sizeof(uint32_t));
   memcpy(hw.value + first, want + first, count * sizeof(uint32_t));
   return p + count;
}

/* One register, or the argument of a macro, on its own. */
template<typename T> static inline bool change(T &hw, uint32_t want)
{
   const bool changes = hw != want;
   hw = want;
   return changes;
}

void native_static(Device *dev)
{
   uint32_t *p = native_room(dev, 64);
   const uint32_t one = float_bits(1.0f);
   *p++ = immediate(NVB197_SET_RASTER_ENABLE, NVB197_SET_RASTER_ENABLE_V_TRUE);
   *p++ = immediate(NVB197_SET_RASTER_INPUT, 0);
   *p++ = immediate(NVB197_SET_PROVOKING_VERTEX, NVB197_SET_PROVOKING_VERTEX_V_FIRST);
   *p++ = immediate(NVB197_SET_VIEWPORT_Z_CLIP, NVB197_SET_VIEWPORT_Z_CLIP_RANGE_ZERO_TO_POSITIVE_W);
   *p++ = immediate(NVB197_SET_DEPTH_BOUNDS_TEST, NVB197_SET_DEPTH_BOUNDS_TEST_ENABLE_FALSE);
   *p++ = immediate(NVB197_SET_LINE_STIPPLE, NVB197_SET_LINE_STIPPLE_ENABLE_FALSE);
   *p++ = increasing(NVB197_SET_LINE_WIDTH_FLOAT, 2);
   *p++ = one;
   *p++ = one;
   *p++ = macro(NVK_MME_SET_TESS_PARAMS, 1);
   *p++ = masked(0, TESS_LOWER_LEFT);
   for (uint32_t i = 0; i < NativeHardware::TARGETS; ++i)
      *p++ = immediate(NVB197_SET_BLEND_PER_TARGET_SEPARATE_FOR_ALPHA(i), 1);
   /* The one sample is in the middle, for the hardware and for shaders. */
   *p++ = increasing(NVB197_SET_ANTI_ALIAS_SAMPLE_POSITIONS(0), 4);
   p[0] = p[1] = p[2] = p[3] = 0x88888888;
   p += 4;
   *p++ = once(NVB197_LOAD_CONSTANT_BUFFER_OFFSET, 5);
   p[0] = dev->vk.Native.sample_locations;
   p[1] = 0x88;
   p[2] = p[3] = p[4] = 0;
   dev->native.next = p + 5;
}

void native_sample_mask(Device *dev, uint32_t mask)
{
   mask &= 0xffff;
   if (!change(dev->hardware.sampleMask, mask))
      return;
   uint32_t *p = native_room(dev, 5);
   p[0] = increasing(NVB197_SET_SAMPLE_MASK_X0_Y0, 4);
   p[1] = p[2] = p[3] = p[4] = mask;
   dev->native.next = p + 5;
}

void native_topology(Device *dev, VkPrimitiveTopology topology, bool restart, uint32_t points)
{
   NativeHardware &hw = dev->hardware;
   uint32_t *p = native_room(dev, 5);
   if (points && change(hw.patch, points))
      *p++ = immediate(NVB197_SET_PATCH, points);
   if (change(hw.topology, primitive_topology(topology))) {
      p[0] = increasing(NVB197_SET_PRIMITIVE_TOPOLOGY, 1);
      p[1] = hw.topology;
      p += 2;
      dev->native.topology = begin_op(topology) << PACKED_TOPOLOGY_SHIFT;
   }
   if (change(hw.restart, restart))
      *p++ = immediate(NVB197_SET_DA_PRIMITIVE_RESTART, restart);
   dev->native.next = p;
}

void native_lines(Device *dev, VkLineRasterizationModeEXT mode)
{
   const bool smooth = mode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT;
   const bool one_sample = smooth || mode == VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT;
   if (!change(dev->hardware.lines, one_sample | smooth << 1))
      return;
   uint32_t *p = native_room(dev, 2);
   p[0] = immediate(NVB197_SET_LINE_MULTISAMPLE_OVERRIDE, one_sample);
   p[1] = immediate(NVB197_SET_ANTI_ALIASED_LINE, smooth);
   dev->native.next = p + 2;
}

void native_raster(Device *dev, const nvk_tgd3d_raster_state &state, bool exactBias)
{
   NativeHardware &hw = dev->hardware;
   const bool culls = state.cull_mode != VK_CULL_MODE_NONE, clamp = state.depth_clamp_enable != 0;
   const uint32_t mode = polygon_mode(state.polygon_mode), bias = state.depth_bias_enable != 0;
   const uint32_t want[RASTER_COUNT] = {
      clip_control(state.depth_clip_enable != 0, clamp, dev->native.floatDepth), mode, mode,
      culls, cull_face(state.cull_mode), front_face(state.front_face),
      bias, bias, bias, exactBias ? DEPTH_BIAS_PLAIN : DEPTH_BIAS_BY_FORMAT,
      float_bits(state.depth_bias), float_bits(state.slope_bias), float_bits(state.depth_bias_clamp),
   };
   uint32_t *p = native_room(dev, 2 * RASTER_COUNT + 2);
   p = update(p, hw.raster, raster_methods, want, culls ? 0 : 1u << RASTER_CULL_FACE);
   if (change(hw.depthClamp, clamp)) {
      p[0] = macro(NVK_MME_SET_Z_CLAMP, 1);
      p[1] = clamp;
      p += 2;
   }
   dev->native.next = p;
}

void native_depth_stencil(Device *dev, const nvk_tgd3d_depth_stencil_state &state)
{
   const bool depth = dev->native.depth, stencil = dev->native.stencil;
   const uint32_t read = state.read_mask & 0xff, write = state.write_mask & 0xff, reference = state.reference & 0xff;
   const uint32_t want[DEPTH_STENCIL_COUNT] = {
      depth && state.depth_test, depth && state.depth_write, compare_op(state.depth_compare),
      stencil && state.stencil_test,
      stencil_op(state.front[0]), stencil_op(state.front[2]), stencil_op(state.front[1]), compare_op(state.front[3]),
      stencil_op(state.back[0]), stencil_op(state.back[2]), stencil_op(state.back[1]), compare_op(state.back[3]),
      read, read, write, write, reference, reference,
   };
   uint32_t *p = native_room(dev, 2 * DEPTH_STENCIL_COUNT);
   dev->native.next = update(p, dev->hardware.depthStencil, depth_stencil_methods, want);
}

static inline uint32_t *set_blending(uint32_t *p, NativeHardware &hw, uint32_t i, uint32_t enable)
{
   auto &target = hw.blend[i];
   if ((target.unknown & 1) || target.value[0] != enable) {
      target.unknown &= ~1u;
      target.value[0] = enable;
      *p++ = immediate(NVB197_SET_BLEND(i), enable);
   }
   return p;
}

/* So many targets get what the shader has for them, with four bits in `write`
 * for each one's channels. */
static inline uint32_t *set_outputs(uint32_t *p, NativeHardware &hw, uint32_t count, uint32_t write)
{
   if (const uint64_t mask = uint64_t(count) << 32 | write; hw.writeMask != mask) {
      hw.writeMask = mask;
      p[0] = macro(NVK_MME_SET_WRITE_MASK, 2);
      p[1] = count;
      p[2] = write;
      p += 3;
   }
   if (change(hw.colorSelect, target_select(count)))
      p = set(p, NVB197_SET_CT_SELECT, hw.colorSelect);
   return p;
}

static inline uint32_t *set_coverage(uint32_t *p, NativeHardware &hw, uint32_t coverage)
{
   if (change(hw.alphaControl, coverage))
      *p++ = immediate(NVB197_SET_ANTI_ALIAS_ALPHA_CONTROL, coverage);
   return p;
}

void native_blend(Device *dev, const NativeBlend &state)
{
   NativeHardware &hw = dev->hardware;
   uint32_t *p = native_room(dev, 24 + 8 * NativeHardware::TARGETS);
   if (change(hw.logicOp, state.logic))
      *p++ = immediate(NVB197_SET_LOGIC_OP, state.logic);
   if (state.logic && change(hw.logicFunc, logic_op(state.logicOp)))
      *p++ = immediate(NVB197_SET_LOGIC_OP_FUNC, hw.logicFunc);

   uint32_t write = 0;
   for (uint32_t i = 0; i < state.count; ++i) {
      const VkColorBlendEquationEXT &e = state.equations[i];
      const uint32_t want[7] = {
         state.enables[i],
         blend_op(e.colorBlendOp), blend_factor(e.srcColorBlendFactor), blend_factor(e.dstColorBlendFactor),
         blend_op(e.alphaBlendOp), blend_factor(e.srcAlphaBlendFactor), blend_factor(e.dstAlphaBlendFactor),
      };
      p = set_blending(p, hw, i, want[0]);
      p = update_row(p, hw.blend[i], NVB197_SET_BLEND_PER_TARGET_COLOR_OP(i), 1, 6, want);
      write |= (state.masks[i] & 0xf) << (4 * i);
   }
   /* Nothing is written to a target which is not there. */
   for (uint32_t missing = ~uint32_t(dev->native.colors) & 0xff; missing; missing &= missing - 1)
      write &= ~(0xfu << (4 * __builtin_ctz(missing)));
   p = set_outputs(p, hw, state.count, write);

   uint32_t constants[4];
   memcpy(constants, state.constants, sizeof(constants));
   p = update_row(p, hw.blendConstants, NVB197_SET_BLEND_CONST_RED, 0, 4, constants);
   dev->native.next = set_coverage(p, hw, state.coverage);
}

void native_plain(Device *dev, VkColorComponentFlags channels)
{
   native_sample_mask(dev, ~0u);
   native_topology(dev, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, false, 0);

   NativeHardware &hw = dev->hardware;
   uint32_t *p = native_room(dev, 2 * 4 + 2 * 3 + 2 + 3 + SET_WORDS + 1);
   /* It is within the depth range, so any way to clip will do that is one. */
   constexpr uint32_t raster = 1u << RASTER_FRONT_MODE | 1u << RASTER_BACK_MODE | 1u << RASTER_CULL;
   constexpr uint32_t fill = polygon_mode(VK_POLYGON_MODE_FILL);
   static constexpr uint32_t filled[RASTER_COUNT] = {clip_control(true, false, false), fill, fill, false};
   p = update(p, hw.raster, raster_methods, filled, ~(raster | (hw.raster.unknown & 1u << RASTER_CLIP_CONTROL)));
   constexpr uint32_t tests = 1u << DEPTH_TEST | 1u << DEPTH_WRITE | 1u << STENCIL_TEST;
   static constexpr uint32_t off[DEPTH_STENCIL_COUNT] = {};
   p = update(p, hw.depthStencil, depth_stencil_methods, off, ~tests);
   if (change(hw.logicOp, 0))
      *p++ = immediate(NVB197_SET_LOGIC_OP, 0);
   p = set_blending(p, hw, 0, 0);
   p = set_outputs(p, hw, 1, channels);
   dev->native.next = set_coverage(p, hw, 0);
}

void native_viewports(Device *dev, uint32_t count, const VkViewport *viewports)
{
   /* Scale and offset, rectangle, range of depth, swizzle */
   constexpr uint32_t words = packet_words(6) + packet_words(2) + packet_words(3) + SET_WORDS;
   static_assert(words * NativeHardware::VIEWPORTS <= NATIVE_ROOM);
   NativeHardware &hw = dev->hardware;
   /* Not a number is zero as well. */
   auto pixels = [](float v) { return v > 0.0f ? v > 65535.0f ? 65535.0f : v : 0.0f; };
   uint32_t *p = native_room(dev, words * count);
   for (uint32_t i = 0; i < count; ++i) {
      const VkViewport &v = viewports[i];
      const float bottom = v.y + v.height;
      const float left = pixels(v.x), right = pixels(v.x + v.width);
      const float low = pixels(v.y < bottom ? v.y : bottom), high = pixels(v.y > bottom ? v.y : bottom);
      const uint32_t want[10] = {
         float_bits(0.5f * v.width), float_bits(0.5f * v.height), float_bits(v.maxDepth - v.minDepth),
         float_bits(v.x + 0.5f * v.width), float_bits(v.y + 0.5f * v.height), float_bits(v.minDepth),
         uint32_t(left) | uint32_t(right - left) << 16, uint32_t(low) | uint32_t(high - low) << 16,
         float_bits(v.minDepth < v.maxDepth ? v.minDepth : v.maxDepth),
         float_bits(v.minDepth > v.maxDepth ? v.minDepth : v.maxDepth),
      };
      auto &viewport = hw.viewports[i];
      p = update_row(p, viewport, NVB197_SET_VIEWPORT_SCALE_X(i), 0, 6, want);
      p = update_row(p, viewport, NVB197_SET_VIEWPORT_CLIP_HORIZONTAL(i), 6, 2, want);
      if ((viewport.unknown & 0x300) || viewport.value[8] != want[8] || viewport.value[9] != want[9]) {
         viewport.unknown &= ~0x300u;
         p[0] = macro(NVK_MME_SET_VIEWPORT_MIN_MAX_Z, 3);
         p[1] = i;
         p[2] = viewport.value[8] = want[8];
         p[3] = viewport.value[9] = want[9];
         p += 4;
      }
      if (hw.swizzlesUnknown & 1u << i) {
         hw.swizzlesUnknown &= ~(1u << i);
         p = set(p, NVB197_SET_VIEWPORT_COORDINATE_SWIZZLE(i), viewport_swizzle);
      }
   }
   dev->native.next = p;
}

void native_scissors(Device *dev, uint32_t count, const VkRect2D *rects)
{
   constexpr uint32_t words = packet_words(3);
   static_assert(words * NativeHardware::VIEWPORTS <= NATIVE_ROOM);
   NativeHardware &hw = dev->hardware;
   uint32_t *p = native_room(dev, words * NativeHardware::VIEWPORTS);
   for (uint32_t i = 0; i < NativeHardware::VIEWPORTS; ++i) {
      auto &scissor = hw.scissors[i];
      if (i < count) {
         const VkRect2D &r = rects[i];
         const uint32_t x = uint32_t(r.offset.x), y = uint32_t(r.offset.y);
         const uint32_t want[3] = {1, x | (x + r.extent.width) << 16, y | (y + r.extent.height) << 16};
         p = update_row(p, scissor, NVB197_SET_SCISSOR_ENABLE(i), 0, 3, want);
      } else if ((scissor.unknown & 1) || scissor.value[0]) {
         scissor.unknown &= ~1u;
         scissor.value[0] = 0;
         *p++ = immediate(NVB197_SET_SCISSOR_ENABLE(i), 0);
      }
   }
   dev->native.next = p;
}

/* ---- Vertices ---- */

void native_vertex_input(Device *dev, uint32_t bindings, const VkVertexInputBindingDescription2EXT *binding,
                         uint32_t attributes, const VkVertexInputAttributeDescription2EXT *attribute)
{
   constexpr uint32_t STREAMS = NativeHardware::STREAMS, ATTRIBUTES = NativeHardware::ATTRIBUTES;
   NativeHardware &hw = dev->hardware;
   uint32_t *p = native_room(dev, 2 + 2 * ATTRIBUTES + 3 * STREAMS);

   uint32_t streams = 0;
   for (uint32_t i = 0; i < bindings; ++i)
      streams |= 1u << binding[i].binding;
   if (change(hw.streamsActive, streams)) {
      p[0] = macro(NVK_MME_SET_VB_ENABLES, 1);
      p[1] = streams;
      p += 2;
   }

   uint32_t want[ATTRIBUTES], active = 0;
   for (uint32_t i = 0; i < attributes; ++i) {
      const auto &a = attribute[i];
      if (const uint32_t format = dev->vk.Native.get_vertex_format(dev->vkdev, a.format)) {
         active |= 1u << a.location;
         want[a.location] = format | a.binding | a.offset << 7;
      }
   }
   /* All which were in use at some time are looked at. Neighbours share the
    * start of a packet, whose length is known behind the last one. */
   uint32_t mask = hw.attributesActive | active;
   hw.attributesActive = active;
   uint32_t *start = nullptr, next = ATTRIBUTES;
   for (; mask; mask &= mask - 1) {
      const uint32_t a = __builtin_ctz(mask), value = active & 1u << a ? want[a] : inactive_attribute;
      if (!change(hw.attributes[a], value))
         continue;
      if (a != next) {
         start = p++;
         *start = increasing(NVB197_SET_VERTEX_ATTRIBUTE_A(a), 0);
      }
      *start += 1u << 16;
      *p++ = value;
      next = a + 1;
   }

   for (uint32_t i = 0; i < bindings; ++i) {
      const auto &b = binding[i];
      auto &rate = hw.rates[b.binding];
      const uint32_t instanced = b.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE;
      if (change(rate.instanced, instanced))
         *p++ = immediate(NVB197_SET_VERTEX_STREAM_INSTANCE_A(b.binding), instanced);
      if (change(rate.divisor, b.divisor))
         p = set(p, NVB197_SET_VERTEX_STREAM_A_FREQUENCY(b.binding), b.divisor);
   }
   dev->native.next = p;
}

/* Where an empty binding reads zeros. The KMD wants to see that right before
 * the call which binds it, in the same piece of the command buffer. */
static inline uint32_t *zero_address(const Device *dev, uint32_t *p)
{
   p[0] = increasing(scratch(NVK_MME_SCRATCH_ZERO_ADDR_HI), 2);
   p[1] = uint32_t(dev->vk.Native.zero_page >> 32);
   p[2] = uint32_t(dev->vk.Native.zero_page);
   return p + 3;
}

/* Streams which the layout does not read keep what they have. */
void native_vertex_buffers(Device *dev)
{
   constexpr uint32_t words = 3 + 5 + 2;
   static_assert(words * NativeHardware::STREAMS <= NATIVE_ROOM);
   NativeHardware &hw = dev->hardware;
   uint32_t *const start = native_room(dev, words * NativeHardware::STREAMS), *p = start;
   for (uint32_t mask = dev->vertexSlots; mask; mask &= mask - 1) {
      const uint32_t i = __builtin_ctz(mask);
      const VertexBinding &vb = dev->vb[i];
      Resource *res = vb.buffer;
      uint64_t address = 0; /* An unbound stream reads zero, for every vertex. */
      uint32_t size = 0, stride = 0;
      if (res && res->slice && vb.offset < res->size) {
         address = res->slice.address() + vb.offset;
         size = uint32_t(res->size - vb.offset);
         stride = uint16_t(vb.stride); /* the number of the stream is above that */
         buffer_use(dev, res);
      }
      auto &stream = hw.streams[i];
      if (stream.address != address || stream.size != size) {
         stream.address = address;
         stream.size = size;
         if (!size)
            p = zero_address(dev, p);
         p[0] = macro(NVK_MME_BIND_VB, 4);
         p[1] = i;
         p[2] = uint32_t(address >> 32);
         p[3] = uint32_t(address);
         p[4] = size;
         p += 5;
      }
      if (change(stream.stride, stride)) {
         p[0] = macro(NVK_MME_SET_VB_STRIDE, 1);
         p[1] = i << 16 | stride;
         p += 2;
      }
   }
   dev->frame.vertexBinds += p != start;
   dev->native.next = p;
}

/* Up to the end of the memory which holds the buffer. */
void native_index_buffer(Device *dev)
{
   Resource *res = dev->indexBuffer;
   buffer_use(dev, res);
   auto &indices = dev->hardware.indices;
   const VkDeviceSize offset = res->slice.offset + dev->indexOffset, end = res->slice.chunk->size;
   const uint64_t address = res->slice.chunk->address + offset;
   const uint32_t size = offset < end ? uint32_t(end - offset) : 0;
   const uint32_t type = dev->indexFormat == DXGI_FORMAT_R32_UINT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
   if (indices.address == address && indices.size == size && indices.type == type)
      return;
   indices.address = address;
   indices.size = size;
   indices.type = type;
   dev->native.indexedPacket = repeated(packed_indices(type == VK_INDEX_TYPE_UINT32), 1);
   uint32_t *p = native_room(dev, 3 + 5);
   if (!size)
      p = zero_address(dev, p);
   p[0] = macro(NVK_MME_BIND_IB, 4);
   p[1] = uint32_t(address >> 32);
   p[2] = uint32_t(address);
   p[3] = size;
   p[4] = type;
   dev->native.next = p + 5;
   ++dev->frame.indexBinds;
}

/* ---- Shaders ---- */

static inline void bind_shader(Device *dev, uint32_t g, const nvk_tgd3d_native_shader *shader)
{
   NativeState &n = dev->native;
   NativeHardware &hw = dev->hardware;
   auto &group = hw.groups[g];
   if (!shader) {
      hw.shaders[g] = nullptr;
      if (change(group.enabled, 0)) {
         uint32_t *p = native_room(dev, 1);
         *p = no_shader(g);
         n.next = p + 1;
      }
      return;
   }
   if (hw.shaders[g] == shader)
      return;
   /* Nearly all shaders of a stage only differ in these three. */
   uint32_t *p = native_room(dev, shader->count + 4 + NATIVE_CONSTANT_BUFFER_WORDS);
   if (!shader->setup || group.setup != shader->setup) {
      memcpy(p, shader->words, shader->count * sizeof(uint32_t));
      p += shader->count;
      group.setup = shader->setup;
      group.enabled = 1;
      group.program = shader->program;
      group.registers = shader->registers;
   } else {
      if (change(group.enabled, 1))
         *p++ = same_shader(g);
      if (change(group.program, shader->program))
         p = set(p, NVB197_SET_PIPELINE_PROGRAM(g + 1), shader->program);
      if (change(group.registers, shader->registers))
         *p++ = immediate(NVB197_SET_PIPELINE_REGISTER_COUNT(g + 1), shader->registers);
   }
   if (shader->data_size)
      p = native_constant_buffer(hw, p, g, 1, shader->data_address, shader->data_size);
   n.next = p;
   hw.shaders[g] = shader;
   if (g == GROUP_VS)
      n.parameters = shader->draw_parameters | (n.batch ? 0 : NativeState::ALL_CALL);
}

/* What goes with the last stage before the rasterizer. */
static inline void bind_last_stage(Device *dev)
{
   NativeHardware &hw = dev->hardware;
   const nvk_tgd3d_native_shader *last = hw.shaders[GROUP_GS] ? hw.shaders[GROUP_GS] :
                                         hw.shaders[GROUP_DS] ? hw.shaders[GROUP_DS] : hw.shaders[GROUP_VS];
   if (last && (!last->last_setup || hw.lastSetup != last->last_setup)) {
      const uint32_t words = last->last_count - last->count;
      uint32_t *p = native_room(dev, words);
      memcpy(p, last->words + last->count, words * sizeof(uint32_t));
      dev->native.next = p + words;
      hw.lastSetup = last->last_setup;
   }
}

bool native_shaders(Device *dev, uint32_t stages)
{
   /* From the first stage to the last one, as the hardware has them. */
   constexpr Stage order[GROUP_COUNT] = {STAGE_VS, STAGE_HS, STAGE_DS, STAGE_GS, STAGE_PS};
   for (uint32_t g = 0; g < GROUP_COUNT; ++g) {
      const uint32_t s = order[g];
      if (!(stages & 1u << s))
         continue;
      const VkShaderEXT handle = dev->stage[s].bound;
      const nvk_tgd3d_native_shader *shader = handle ? dev->vk.Native.get_shader(handle) : nullptr;
      if (__builtin_expect(handle && !shader, false)) {
         /* A pass of NVK's takes it. The next draws do not even try. */
         dev->stage[s].shader->native = Shader::Native::Unfit;
         dev->native.again = true;
         end_rendering(dev);
         return false;
      }
      bind_shader(dev, g, shader);
   }
   if (stages & ~(1u << STAGE_PS))
      bind_last_stage(dev);
   return true;
}

void native_shaders(Device *dev, const nvk_tgd3d_native_shader *vertex, const nvk_tgd3d_native_shader *pixel)
{
   for (uint32_t g = 0; g < GROUP_COUNT; ++g)
      bind_shader(dev, g, g == GROUP_VS ? vertex : g == GROUP_PS ? pixel : nullptr);
   bind_last_stage(dev);
}

/* A slot keeps its buffer until another one takes its place, whatever shaders
 * come in between. So only the first draw which can read a buffer binds it, and
 * from then on it is in use up to the end of the command buffer. */
void native_constant_buffers(Device *dev)
{
   constexpr uint32_t words = NATIVE_CONSTANT_BUFFER_WORDS * D3D_CB_SLOTS;
   static_assert(words <= NATIVE_ROOM);
   for (uint32_t dirty = dev->dirty & DIRTY_CONSTANTS; dirty; dirty &= dirty - 1) {
      const uint32_t s = __builtin_ctz(dirty) - DIRTY_CONSTANTS_SHIFT;
      StageBindings &stage = dev->stage[s];
      const uint32_t fresh = stage.shader ? stage.cbDirty & stage.shader->cbMask : 0;
      if (!fresh)
         continue;
      stage.cbDirty &= ~fresh;
      uint16_t lengths[D3D_CB_SLOTS];
      uint32_t *p = native_room(dev, words);
      for (uint32_t rest = fresh; rest; rest &= rest - 1) {
         const uint32_t slot = __builtin_ctz(rest);
         Resource *res = stage.cb[slot];
         const VkDeviceSize offset = stage.cbOffset[slot], bytes = stage.cbBytes[slot];
         uint64_t address = 0; /* reads zero */
         uint32_t size = 0;
         if (res && res->slice && offset < res->size && bytes) {
            address = res->slice.address() + offset;
            size = uint32_t(std::min(bytes, res->size - offset));
            buffer_use(dev, res);
         }
         lengths[slot] = uint16_t(size / 16);
         p = native_constant_buffer(dev->hardware, p, native_group[s], native_slot(slot), address, size);
      }
      dev->native.next = p;
      /* UAM's shaders look up how much of a buffer there is. */
      if (s == STAGE_VS && dev->vk.GmShader.upload && dev->directSrvs == 32) {
         HandleWriter out(dev, dev->cmd);
         for (uint32_t rest = fresh; rest; rest &= rest - 1) {
            const uint32_t slot = __builtin_ctz(rest);
            out.set(TGD3D_GM20B_VS_LENGTHS + slot, lengths[slot]);
         }
      }
   }
}

/* ---- Draws ---- */

/* Is what a shader sees of this draw still there from an earlier one? */
static inline bool shown(const NativeState &n, const NativeHardware &hw, uint32_t base, uint32_t vertex,
                         uint32_t instance)
{
   return (!(n.parameters & NVK_TGD3D_NATIVE_READS_VERTEX) ||
           (hw.shownBase == base && hw.shownVertex == vertex)) &&
          (!(n.parameters & NVK_TGD3D_NATIVE_READS_INSTANCE) || hw.shownInstance == instance);
}

template<bool indexed>
void native_draw_other(Device *dev, uint32_t count, uint32_t instances, uint32_t start, int32_t base, uint32_t firstInstance)
{
   NativeState &n = dev->native;
   NativeHardware &hw = dev->hardware;
   if (!count || !instances) {
      ++dev->stats.nativeEmpty;
      return;
   }
   const uint32_t vertexBase = indexed ? uint32_t(base) : 0, firstVertex = indexed ? uint32_t(base) : start;
   uint32_t *p = native_room(dev, 2 + 2 + 5);

   /* The first draw of a command buffer goes this way as well: the registers
    * are known behind it, and the KMD sees who draws. For the macro it does
    * not matter how many instances there are. */
   if (!n.batch || hw.baseVertex > UINT32_MAX || instances != 1 ||
       !shown(n, hw, vertexBase, firstVertex, firstInstance)) {
      constexpr uint32_t words = indexed ? 6 : 5;
      p[0] = macro(indexed ? NVK_MME_DRAW_INDEXED : NVK_MME_DRAW, words);
      p[1] = 0; /* draw index */
      p[2] = count;
      p[3] = instances;
      p[4] = start;
      if constexpr (indexed)
         p[5] = vertexBase;
      p[words] = firstInstance;
      n.next = p + 1 + words;
      hw.baseVertex = hw.shownBase = vertexBase;
      hw.baseInstance = hw.shownInstance = firstInstance;
      hw.shownVertex = firstVertex;
      ++dev->stats.nativeCalls;
      return;
   }

   if (hw.baseVertex != vertexBase) {
      hw.baseVertex = vertexBase;
      p = set(p, NVB197_SET_GLOBAL_BASE_VERTEX_INDEX, vertexBase);
   }
   if (hw.baseInstance != firstInstance) {
      hw.baseInstance = firstInstance;
      p = set(p, NVB197_SET_GLOBAL_BASE_INSTANCE_INDEX, firstInstance);
   }
   if (count >= PACKED_COUNT_END || start >= PACKED_START_END) {
      *p++ = immediate(NVB197_BEGIN, n.topology >> PACKED_TOPOLOGY_SHIFT);
      p[0] = increasing(indexed ? NVB197_SET_INDEX_BUFFER_F : NVB197_SET_VERTEX_ARRAY_START, 2);
      p[1] = start;
      p[2] = count;
      p[3] = immediate(NVB197_END, 0);
      n.next = p + 4;
      ++dev->stats.nativeLarge;
      return;
   }

   n.packet = p;
   p[0] = indexed ? n.indexedPacket : repeated(PACKED_VERTICES, 1);
   p[1] = packed_draw(start, count) | n.topology;
   n.next = p + 2;
   /* Another draw joins only with the same base and instance, so whatever a
    * shader sees of these is right for it as well. The first vertex of a draw
    * without indices is the one thing which may differ. */
   if (indexed || !(n.parameters & NVK_TGD3D_NATIVE_READS_VERTEX))
      n.joins[indexed] = p + 2;
}

template void native_draw_other<false>(Device *, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
template void native_draw_other<true>(Device *, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);

} // namespace tgd3d
