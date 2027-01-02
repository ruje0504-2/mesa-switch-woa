/* SPDX-License-Identifier: MIT
 *
 * Render passes which tgd3d records itself for GM20B.
 *
 * Such a pass begins with native_begin() in place of vkCmdBeginRendering() and
 * ends with native_end(). In between tgd3d_draw.cpp still decides what
 * Direct3D's state means, but everything goes from here right into the command
 * buffer: no VkCommandBuffer keeps a copy of the state or looks at a draw. What
 * the hardware already has is in Device::hardware, and only the difference is
 * written.
 *
 * The words go to memory of tgd3d's own, see commands.h, and so do the barriers
 * next to such passes, what a recording begins and ends with, timestamps, the
 * counting of samples, and copies, see copies.h. NVK tells what it knows about
 * its shaders, images and their views, see nvk_tgd3d_native_api, and still
 * records everything else: compute shaders, blits, other counters, and the
 * passes which native_fits() or native_begin() turn down. If a recording has any
 * of that, its command buffer takes over what comes before, see cmd_nvk().
 * Without memory of its own tgd3d writes into NVK's from the start.
 *
 * Neither side knows what the other one did to the 3D engine. NVK notices by
 * itself when it needs that again, and then sets everything anew. The next pass
 * from here does the same.
 */
#pragma once

#include "../tgd3d.h"
#include "packets.h"

#include <algorithm>
#include <stddef.h>

namespace tgd3d {

/* ---- Room in the command buffer ---- */

/* The most words at a time. */
constexpr uint32_t NATIVE_ROOM = 512;

uint32_t *native_more(Device *dev, uint32_t words);
/* The next piece of Device::commands. */
void native_grow(Device *dev);
/* What comes next may depend on any copy, or is not from here. There always is
 * room for this. */
void native_finish_copies(Device *dev);

/* Who writes more words than asked for is not noticed as long as there are
 * more, which is nearly always. So the tests look at each function. */
#ifdef TGD3D_NATIVE_CHECKS
static inline void native_asks(NativeState &n, uint32_t words) { n.asked = n.next + words; }
static inline void native_kept(const NativeState &n)
{
   if (n.next > n.asked)
      __builtin_trap();
}
#else
static inline void native_asks(NativeState &, uint32_t) { }
static inline void native_kept(const NativeState &) { }
#endif

/* Where to write up to so many words. They count as soon as Device::native.next
 * is behind them. */
static inline uint32_t *native_room(Device *dev, uint32_t words)
{
   NativeState &n = dev->native;
   native_kept(n);
   uint32_t *p = __builtin_expect(n.end - n.next >= ptrdiff_t(words), true) ? n.next : native_more(dev, words);
   native_asks(n, words);
   return p;
}

/* The same between two passes, in Device::commands. */
static inline uint32_t *native_command_room(Device *dev, uint32_t words)
{
   if (__builtin_expect(dev->commands.end - dev->commands.next < ptrdiff_t(words), false))
      native_grow(dev);
   return dev->commands.next;
}

/* Whole packets there. */
template<typename... Words> static inline void native_words(Device *dev, Words... words)
{
   uint32_t *p = native_command_room(dev, sizeof...(words));
   ((*p++ = words), ...);
   dev->commands.next = p;
}

/* ---- Passes ---- */

/* Could the next draw, with what is bound, be in a pass from here? */
bool native_fits(Device *dev);
/* False if NVK has to begin this pass. Then nothing has happened. */
bool native_begin(Device *dev, const VkRenderingInfo &info, VkFormat depthFormat);
/* The same with one color target and no clear. Its words are here already, from
 * nvk_tgd3d_native_api::get_image_target(). */
bool native_begin(Device *dev, const uint32_t *target, VkExtent2D size, uint32_t layers);
void native_end(Device *dev);
/* Before NVK begins a pass for draws: it has none of the bindings. */
static inline void native_leave(Device *dev)
{
   if (dev->native.touched)
      bindings_reset(dev);
}

/* What a clear in the open pass does: either several targets, with one rectangle
 * for all of them, or up to so many rectangles of one. */
struct NativeClear {
   static constexpr uint32_t RECTS = 32;
   uint32_t colors = 0; /* which targets */
   const VkClearColorValue *color[NativeHardware::TARGETS]; /* nothing for the others */
   bool depth = false, stencil = false;
   VkClearDepthStencilValue value = {};
   uint32_t count = 0;
   const VkClearRect *rects = nullptr; /* from the first layer on */
};
void native_clear(Device *dev, const NativeClear &clear);

/* Lets NVK record a query in the open pass, if that is one from here. It goes
 * on afterwards. */
class NativeGap {
public:
   explicit NativeGap(Device *device) : dev(device->native.next ? device : nullptr)
   {
      if (dev)
         pause();
   }
   ~NativeGap()
   {
      if (dev)
         resume();
   }
   NativeGap(const NativeGap &) = delete;
   NativeGap &operator=(const NativeGap &) = delete;

private:
   void pause();
   void resume();
   Device *dev;
};

/* ---- Queries ----
 *
 * These also go into a pass of NVK's. There has to be memory for commands, see
 * Device::commands. */

/* What the GPU writes. The time is never zero. */
struct NativeReport { uint64_t value, time; };
static_assert(sizeof(NativeReport) == 16);
/* Counts samples from here, starting with zero. */
void native_count(Device *dev);
/* Stops that and reports how many there were. */
void native_counted(Device *dev, uint64_t address);
void native_time(Device *dev, uint64_t address);

/* ---- State ---- */

void native_static(Device *dev);
void native_sample_mask(Device *dev, uint32_t mask);
/* `points` is the size of a patch, if there are any. */
void native_topology(Device *dev, VkPrimitiveTopology topology, bool restart, uint32_t points);
void native_lines(Device *dev, VkLineRasterizationModeEXT mode);
void native_raster(Device *dev, const nvk_tgd3d_raster_state &state, bool exactBias);
void native_depth_stencil(Device *dev, const nvk_tgd3d_depth_stencil_state &state);
struct NativeBlend {
   bool logic, coverage;
   VkLogicOp logicOp;
   uint32_t count;
   const VkBool32 *enables;
   const VkColorBlendEquationEXT *equations;
   const VkColorComponentFlags *masks;
   const float *constants;
};
void native_blend(Device *dev, const NativeBlend &state);
void native_viewports(Device *dev, uint32_t count, const VkViewport *viewports);
void native_scissors(Device *dev, uint32_t count, const VkRect2D *rects);
void native_vertex_input(Device *dev, uint32_t bindings, const VkVertexInputBindingDescription2EXT *binding,
                         uint32_t attributes, const VkVertexInputAttributeDescription2EXT *attribute);
void native_vertex_buffers(Device *dev);
void native_index_buffer(Device *dev);
/* For a triangle which is to replace these channels of the target. What of
 * Direct3D's state makes no difference to it stays as it is. */
void native_plain(Device *dev, VkColorComponentFlags channels);

/* ---- Shaders and what they read ---- */

/* Binds StageBindings::bound of these stages. False if one of them is for NVK
 * only, which its Shader knows from then on. The pass is over then. */
bool native_shaders(Device *dev, uint32_t stages);
/* These two, and none of the other stages. */
void native_shaders(Device *dev, const nvk_tgd3d_native_shader *vertex, const nvk_tgd3d_native_shader *pixel);
/* The constant buffers of all stages which are marked in Device::dirty. */
void native_constant_buffers(Device *dev);

/* The group of constant buffers of a stage, which also is its place among the
 * pipeline shaders. */
constexpr uint8_t native_group[GRAPHICS_STAGE_COUNT] = {gm20b::GROUP_VS, gm20b::GROUP_GS, gm20b::GROUP_PS,
                                                        gm20b::GROUP_HS, gm20b::GROUP_DS};

/* Words of native_constant_buffer(). */
constexpr uint32_t NATIVE_CONSTANT_BUFFER_WORDS = 7;

/* Where a slot of Direct3D is in the hardware, whatever the shader is. */
static_assert(D3D_CB_SLOTS == NVK_TGD3D_NATIVE_BINDINGS);
constexpr uint32_t native_slot(uint32_t slot) { return NVK_TGD3D_NATIVE_FIRST_BINDING + slot; }

/* Makes a buffer the one with number c of a group, if there is another. A size
 * of zero stands for none. All writes of constants go to the root table, so
 * that is the selected buffer again behind this. */
static inline uint32_t *native_constant_buffer(NativeHardware &hw, uint32_t *p, uint32_t g, uint32_t c,
                                               uint64_t address, uint32_t bytes)
{
   constexpr uint32_t round = gm20b::CONSTANT_BUFFER_ALIGNMENT - 1;
   auto &bound = hw.groups[g].constants[c];
   const uint32_t size = std::min((bytes + round) & ~round, gm20b::CONSTANT_BUFFER_LIMIT);
   if (bound.address == address && bound.size == size)
      return p;
   bound.address = address;
   bound.size = size;
   if (__builtin_expect(!size, false)) {
      *p = gm20b::constant_buffer(g, c, false);
      return p + 1;
   }
   p[0] = gm20b::increasing(NVB197_SET_CONSTANT_BUFFER_SELECTOR_A, 3);
   p[1] = size;
   p[2] = uint32_t(address >> 32);
   p[3] = uint32_t(address);
   p[4] = gm20b::constant_buffer(g, c, true);
   p[5] = gm20b::macro(NVK_MME_SELECT_CB0, 1);
   p[6] = 0;
   return p + 7;
}

/* Words of the root table which shaders find textures and samplers with. */
static inline void native_handles(Device *dev, uint32_t first, uint32_t count, const uint32_t *values)
{
   uint32_t *p = native_room(dev, 2 + count);
   p[0] = gm20b::once(NVB197_LOAD_CONSTANT_BUFFER_OFFSET, 1 + count);
   p[1] = dev->vk.Native.handles + first * uint32_t(sizeof(uint32_t));
   for (uint32_t i = 0; i < count; ++i)
      p[2 + i] = values[i];
   dev->native.next = p + 2 + count;
}

/* Brings Device::handles and its copy in the command buffer up to date. Only
 * what differs gets written, in ascending order and in few packets. */
class HandleWriter {
public:
   HandleWriter(Device *device, VkCommandBuffer command) : dev(device), cmd(command) { }
   ~HandleWriter() { flush(); }
   void set(uint32_t n, uint32_t handle)
   {
      if (dev->handles[n] == handle)
         return;
      dev->handles[n] = handle;
      if (n > end + 2) { /* as long as the start of another packet */
         flush();
         first = n;
      }
      end = n + 1;
   }

private:
   void flush()
   {
      if (first >= end)
         return;
      if (dev->native.next)
         native_handles(dev, first, end - first, dev->handles + first);
      else
         dev->vk.Binding.set_handles(cmd, first, end - first, dev->handles + first);
   }
   Device *dev;
   VkCommandBuffer cmd;
   uint32_t first = 0, end = 0;
};

/* ---- Draws ----
 *
 * NVK has a macro for them, which the front end of the GPU runs for each one. It
 * takes any draw, and is the only one who tells shaders where a draw starts. In
 * its place most draws are a single word here. Those which follow each other
 * without anything in between, as in an application which draws many pieces of
 * a buffer, become one packet: that is the batch. */

/* A draw which fits a word, with what the last one has left. It goes to the
 * same packet if it can, or begins one. Otherwise nothing has happened. */
template<bool indexed>
[[gnu::always_inline]] static inline bool
native_draw_word(Device *dev, uint32_t count, uint32_t instances, uint32_t start, int32_t base, uint32_t firstInstance)
{
   NativeState &n = dev->native;
   const NativeHardware &hw = dev->hardware;
   if (instances != 1 || count - 1 >= gm20b::PACKED_COUNT_END - 1 || start >= gm20b::PACKED_START_END ||
       hw.baseVertex != (indexed ? uint32_t(base) : 0) || hw.baseInstance != firstInstance)
      return false;
   uint32_t *const p = n.next;
   const uint32_t draw = gm20b::packed_draw(start, count) | n.topology;
   if (p == n.joins[indexed] && p != n.end) {
      const uint32_t header = *n.packet;
      if (__builtin_expect(!(header & gm20b::NO_MORE_DRAWS), true)) {
         native_asks(n, 1);
         *n.packet = header + gm20b::ONE_MORE_DRAW;
         *p = draw;
         n.next = p + 1;
         n.joins[indexed] = p + 1;
         ++dev->stats.nativeJoined;
         return true;
      }
   }
   if (n.parameters || n.end - p < 2)
      return false;
   native_asks(n, 2);
   n.packet = p;
   p[0] = indexed ? n.indexedPacket : gm20b::repeated(gm20b::PACKED_VERTICES, 1);
   p[1] = draw;
   n.next = p + 2;
   n.joins[indexed] = p + 2;
   return true;
}

/* Any draw. */
template<bool indexed>
void native_draw_other(Device *dev, uint32_t count, uint32_t instances, uint32_t start, int32_t base, uint32_t firstInstance);

template<bool indexed>
[[gnu::always_inline]] static inline void
native_draw(Device *dev, uint32_t count, uint32_t instances, uint32_t start, int32_t base, uint32_t firstInstance)
{
   if (!native_draw_word<indexed>(dev, count, instances, start, base, firstInstance))
      native_draw_other<indexed>(dev, count, instances, start, base, firstInstance);
}

} // namespace tgd3d
