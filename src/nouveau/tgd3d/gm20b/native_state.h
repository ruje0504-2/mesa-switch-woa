/* SPDX-License-Identifier: MIT
 *
 * What tgd3d knows about the graphics state of GM20B in render passes which it
 * records itself, without the state of a VkCommandBuffer. See native.h.
 */
#pragma once

#include <stdint.h>

struct nvk_tgd3d_native_shader;

namespace tgd3d {

struct NativeState {
   /* Where the next words go while a render pass is recorded here, and where
    * they have to end. Null if none is open. The memory is that of
    * Device::commands, or NVK's. The cursor there stays where it was until
    * somebody else is to write something, see NativeGap: NVK's is at `base`. */
   uint32_t *next = nullptr, *end = nullptr;
   const uint32_t *base = nullptr;
#ifdef TGD3D_NATIVE_CHECKS
   const uint32_t *asked = nullptr; /* where the room ends which somebody has asked for */
#endif
   bool enabled = false;       /* the device has everything this takes */
   bool copies = false;        /* and the copy engine does copies, see tgd3d_copy.cpp */
   bool copying = false;       /* nothing has waited for the last ones so far */
   bool blits = false;         /* clears of rectangles, blits and mip levels are passes from here as well */
   bool known = false;         /* Device::hardware is that of this recording, unless NVK has taken the engine */
   bool touched = false;       /* what is bound is not bound for NVK's draws, see native_leave() */
   bool refused = false;       /* the next draw is one which only NVK records */
   bool again = false;         /* a shader turned out to be for NVK only while it was bound */
   /* The open pass. */
   uint32_t firstDraw = 0;     /* FrameStats::draws when it began */
   bool depth = false, stencil = false, floatDepth = false;
   uint8_t colors = 0;         /* which targets there are */
   /* Draws without NVK's macro, see native_draw(). */
   bool batch = false;
   uint8_t parameters = 0;     /* what the vertex shader reads of a draw, NVK_TGD3D_NATIVE_READS_*, or ALL_CALL */
   static constexpr uint8_t ALL_CALL = 0x80; /* without `batch` */
   uint32_t topology = 0;      /* as part of a packed draw */
   uint32_t indexedPacket = 0; /* begins one with a draw whose indices are as wide as those of the buffer */
   /* Where the last packet of each kind ends, if a draw may join it: one with
    * indices goes by the second pointer, others by the first. It only does
    * while the next words go to the same place. Whatever has been written since
    * is in between, unless the memory has another use, see return_cursor(). */
   static inline const uint32_t NO_PACKET[1] = {};
   const uint32_t *joins[2] = {NO_PACKET, NO_PACKET};
   uint32_t *packet = nullptr;
};

/* Registers which are set together. */
template<uint32_t N> struct NativeRegisters {
   static constexpr uint32_t ALL = uint32_t((uint64_t(1) << N) - 1);
   uint32_t unknown; /* a bit for each one which may have another value */
   uint32_t value[N];
};

/* What the hardware has. All ones everywhere mean that nothing is known: no
 * register here ever has that value, except for those with an `unknown` bit. */
struct NativeHardware {
   static constexpr uint32_t TARGETS = 8, VIEWPORTS = 16, STREAMS = 16, ATTRIBUTES = 32, GROUPS = 5,
                             CONSTANT_BUFFERS = 16;

   /* What a pass begins with. */
   uint32_t passUnknown;                  /* what is the same in all of them */
   uint32_t area[2];
   uint32_t colorUnknown, emptyUnknown;   /* whether there is the target below, or none */
   uint32_t emptyLayers;
   uint32_t depthTargets;                 /* how many: with one, that is `depth` */
   uint32_t color[TARGETS][10], depth[10];

   NativeRegisters<13> raster;
   NativeRegisters<18> depthStencil;
   NativeRegisters<7> blend[TARGETS];     /* enable, color and alpha equation */
   NativeRegisters<4> blendConstants;
   NativeRegisters<10> viewports[VIEWPORTS]; /* scale, offset, rectangle, depth range */
   NativeRegisters<3> scissors[VIEWPORTS];
   uint32_t swizzlesUnknown;              /* of the viewports */
   uint32_t depthClamp, logicOp, logicFunc, alphaControl, colorSelect, sampleMask;
   uint64_t writeMask;                    /* below the number of targets */
   uint32_t topology, restart, patch, lines;
   /* Added to indices and to the number of an instance. The last call of NVK's
    * macro has told shaders the other three. That is the first draw, so if one
    * of these is known, all are. */
   uint64_t baseVertex;
   uint32_t baseInstance, shownBase, shownVertex, shownInstance;

   uint32_t attributesActive, streamsActive;
   uint32_t attributes[ATTRIBUTES];
   struct { uint64_t divisor; uint32_t instanced; } rates[STREAMS]; /* applications may choose any 32 bits */
   struct { uint64_t address; uint32_t size, stride; } streams[STREAMS];
   struct { uint64_t address; uint32_t size, type; } indices;

   /* Of the shader stages, in the order of the hardware. */
   struct Group {
      uint64_t setup;
      uint32_t enabled, program, registers;
      struct { uint64_t address; uint32_t size; } constants[CONSTANT_BUFFERS];
   } groups[GROUPS];
   uint64_t lastSetup;                    /* of the last stage before the rasterizer */
   /* The shaders above. These are null if nothing is known. */
   const nvk_tgd3d_native_shader *shaders[GROUPS];
};

} // namespace tgd3d
