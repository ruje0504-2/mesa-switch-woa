/* SPDX-License-Identifier: MIT
 *
 * Copies by the copy engine of GM20B as words of a command buffer.
 *
 * The encodings are those of nvk_cmd_copy.c, and the registers have the names
 * of the public class header. The engine is subchannel 4. Before the host turns
 * from there to the 3D engine, or back, it waits until the first one is idle
 * and its writes are in memory, see dev_ram.ref.txt of NVIDIA's open-gpu-doc.
 * A barrier says all of that once more, as NVK's do.
 *
 * It reads and writes rows, or a level of an image in blocks of GOBs, and does
 * not look at what an element means. The KMD wants every register again which
 * the next launch needs.
 */
#pragma once

#include "packets.h"

#include "nouveau/headers/nvidia/classes/clb0b5.h"
#include "vulkan/util/vk_internal_exts.h"

namespace tgd3d::gm20b {

/* Belongs into the header of each packet. */
constexpr uint32_t COPY_ENGINE = 4u << 13;

/* A copy may run beside those before it, or it starts when they are done. That
 * goes for the first launch, and the next ones cannot be earlier. */
constexpr uint32_t COPY_ANYTIME = uint32_t(NVDEF(NVB0B5, LAUNCH_DMA, DATA_TRANSFER_TYPE, PIPELINED));
constexpr uint32_t COPY_IN_ORDER = uint32_t(NVDEF(NVB0B5, LAUNCH_DMA, DATA_TRANSFER_TYPE, NON_PIPELINED));

constexpr uint32_t COPY_FLUSH = uint32_t(NVDEF(NVB0B5, LAUNCH_DMA, FLUSH_ENABLE, TRUE));
constexpr uint32_t COPY_LINES = uint32_t(NVDEF(NVB0B5, LAUNCH_DMA, MULTI_LINE_ENABLE, TRUE));
constexpr uint32_t COPY_ELEMENTS = uint32_t(NVDEF(NVB0B5, LAUNCH_DMA, REMAP_ENABLE, TRUE));
constexpr uint32_t COPY_FROM_ROWS = uint32_t(NVDEF(NVB0B5, LAUNCH_DMA, SRC_MEMORY_LAYOUT, PITCH));
constexpr uint32_t COPY_TO_ROWS = uint32_t(NVDEF(NVB0B5, LAUNCH_DMA, DST_MEMORY_LAYOUT, PITCH));

/* Waits for all copies: one of nothing. */
constexpr uint32_t COPIES_DONE[4] = {
   increasing(NVB0B5_LINE_LENGTH_IN, 2) | COPY_ENGINE, 0, 0,
   immediate(NVB0B5_LAUNCH_DMA, COPY_IN_ORDER | COPY_FLUSH | COPY_FROM_ROWS | COPY_TO_ROWS | COPY_ELEMENTS) | COPY_ENGINE,
};

/* ---- Launches ----
 *
 * Each of these structures is something to do, and what is `left` of it. The
 * function launch_next() writes a launch for the next part, up to WORDS. */

/* So much of a piece of memory. The engine moves lines, which here follow each
 * other. */
struct CopyLines { uint32_t length, count; };
constexpr CopyLines copy_lines(uint64_t left, uint32_t longest, uint32_t most)
{
   return left < longest ? CopyLines{uint32_t(left), 1} :
                           CopyLines{longest, left / longest < most ? uint32_t(left / longest) : most};
}

struct CopyBytes {
   uint64_t to, from, left;
   static constexpr uint32_t LONGEST = 1u << 17, MOST = 1u << 17, WORDS = 10;
};
static inline uint32_t *launch_next(uint32_t *p, CopyBytes *copy, uint32_t order)
{
   const CopyLines lines = copy_lines(copy->left, CopyBytes::LONGEST, CopyBytes::MOST);
   p[0] = increasing(NVB0B5_OFFSET_IN_UPPER, 8) | COPY_ENGINE;
   p[1] = uint32_t(copy->from >> 32);
   p[2] = uint32_t(copy->from);
   p[3] = uint32_t(copy->to >> 32);
   p[4] = uint32_t(copy->to);
   p[5] = p[6] = p[7] = lines.length;
   p[8] = lines.count;
   p[9] = immediate(NVB0B5_LAUNCH_DMA, order | COPY_FLUSH | COPY_LINES | COPY_FROM_ROWS | COPY_TO_ROWS) | COPY_ENGINE;
   const uint64_t done = uint64_t(lines.length) * lines.count;
   copy->to += done;
   copy->from += done;
   copy->left -= done;
   return p + CopyBytes::WORDS;
}

/* Memory which gets one word everywhere. That counts as an element. */
struct FillWords {
   uint64_t to, left;
   uint32_t value;
   static constexpr uint32_t LONGEST = 1u << 15, MOST = 1u << 15, WORDS = 12;
};
static inline uint32_t *launch_next(uint32_t *p, FillWords *fill, uint32_t order)
{
   const CopyLines lines = copy_lines(fill->left, FillWords::LONGEST, FillWords::MOST);
   p[0] = increasing(NVB0B5_SET_REMAP_CONST_A, 1) | COPY_ENGINE;
   p[1] = fill->value;
   p[2] = increasing(NVB0B5_SET_REMAP_COMPONENTS, 1) | COPY_ENGINE;
   p[3] = uint32_t(NVDEF(NVB0B5, SET_REMAP_COMPONENTS, DST_X, CONST_A) | NVDEF(NVB0B5, SET_REMAP_COMPONENTS, DST_Y, CONST_A) |
                   NVDEF(NVB0B5, SET_REMAP_COMPONENTS, DST_Z, CONST_A) | NVDEF(NVB0B5, SET_REMAP_COMPONENTS, DST_W, CONST_A) |
                   NVDEF(NVB0B5, SET_REMAP_COMPONENTS, COMPONENT_SIZE, FOUR) |
                   NVDEF(NVB0B5, SET_REMAP_COMPONENTS, NUM_SRC_COMPONENTS, ONE) |
                   NVDEF(NVB0B5, SET_REMAP_COMPONENTS, NUM_DST_COMPONENTS, ONE));
   p[4] = increasing(NVB0B5_OFFSET_OUT_UPPER, 6) | COPY_ENGINE;
   p[5] = uint32_t(fill->to >> 32);
   p[6] = uint32_t(fill->to);
   p[7] = p[8] = 4 * lines.length;
   p[9] = lines.length;
   p[10] = lines.count;
   p[11] = immediate(NVB0B5_LAUNCH_DMA, order | COPY_FLUSH | COPY_LINES | COPY_ELEMENTS | COPY_FROM_ROWS | COPY_TO_ROWS) |
           COPY_ENGINE;
   const uint64_t done = uint64_t(lines.length) * lines.count;
   fill->to += 4 * done;
   fill->left -= done;
   return p + FillWords::WORDS;
}

/* One of 1, 2, 4, 8, 12 or 16 bytes consists of components of up to four. */
constexpr uint32_t copy_components(uint32_t element_bytes)
{
   const uint32_t bytes = element_bytes < 4 ? element_bytes : 4;
   const uint32_t count = element_bytes / bytes;
   return uint32_t(NVDEF(NVB0B5, SET_REMAP_COMPONENTS, DST_X, SRC_X) | NVDEF(NVB0B5, SET_REMAP_COMPONENTS, DST_Y, SRC_Y) |
                   NVDEF(NVB0B5, SET_REMAP_COMPONENTS, DST_Z, SRC_Z) | NVDEF(NVB0B5, SET_REMAP_COMPONENTS, DST_W, SRC_W) |
                   NVVAL(NVB0B5, SET_REMAP_COMPONENTS, COMPONENT_SIZE, bytes - 1) |
                   NVVAL(NVB0B5, SET_REMAP_COMPONENTS, NUM_SRC_COMPONENTS, count - 1) |
                   NVVAL(NVB0B5, SET_REMAP_COMPONENTS, NUM_DST_COMPONENTS, count - 1));
}

/* Where a rectangle of elements begins. */
struct CopySide {
   uint64_t address;                     /* of its first byte, or of the layer if that is in blocks */
   uint32_t pitch;                       /* from one row to the next, in bytes */
   const nvk_tgd3d_native_level *blocks; /* null for rows */
   uint32_t x, y, z;                     /* with blocks: from there on, in elements */

   /* The same place of the next slice, which is so far away in rows. */
   void next(uint64_t stride)
   {
      if (blocks)
         ++z;
      else
         address += stride;
   }
};

static inline uint32_t *copy_blocks(uint32_t *p, uint32_t method, const CopySide &side)
{
   const nvk_tgd3d_native_level &level = *side.blocks;
   p[0] = increasing(method, 6) | COPY_ENGINE;
   p[1] = uint32_t(NVDEF(NVB0B5, SET_SRC_BLOCK_SIZE, WIDTH, ONE_GOB) |
                   NVVAL(NVB0B5, SET_SRC_BLOCK_SIZE, HEIGHT, level.block_height) |
                   NVVAL(NVB0B5, SET_SRC_BLOCK_SIZE, DEPTH, level.block_depth) |
                   NVDEF(NVB0B5, SET_SRC_BLOCK_SIZE, GOB_HEIGHT, GOB_HEIGHT_FERMI_8));
   p[2] = level.row_elements; /* the engine does not know of rows with something behind them */
   p[3] = level.height;
   p[4] = level.depth;
   p[5] = side.z;
   p[6] = uint32_t(NVVAL(NVB0B5, SET_SRC_ORIGIN, X, side.x) | NVVAL(NVB0B5, SET_SRC_ORIGIN, Y, side.y));
   return p + 7;
}
static_assert(NVB0B5_SET_SRC_ORIGIN - NVB0B5_SET_SRC_BLOCK_SIZE == 5 * 4);

/* One in each slice of a level, or of what rows hold of it. */
struct CopySlices {
   CopySide to, from;
   uint32_t element_bytes;
   VkExtent2D size;    /* in elements */
   uint32_t left;      /* so many slices */
   uint64_t stride;    /* see CopySide::next() */
   static constexpr uint32_t WORDS = 26;
};
static inline uint32_t *launch_next(uint32_t *p, CopySlices *copy, uint32_t order)
{
   CopySide &to = copy->to, &from = copy->from;
   p[0] = increasing(NVB0B5_SET_REMAP_COMPONENTS, 1) | COPY_ENGINE;
   p[1] = copy_components(copy->element_bytes);
   p[2] = increasing(NVB0B5_OFFSET_IN_UPPER, 8) | COPY_ENGINE;
   p[3] = uint32_t(from.address >> 32);
   p[4] = uint32_t(from.address);
   p[5] = uint32_t(to.address >> 32);
   p[6] = uint32_t(to.address);
   p[7] = from.pitch;
   p[8] = to.pitch;
   p[9] = copy->size.width;
   p[10] = copy->size.height;
   p += 11;
   uint32_t launch = order | COPY_FLUSH | COPY_LINES | COPY_ELEMENTS;
   if (from.blocks)
      p = copy_blocks(p, NVB0B5_SET_SRC_BLOCK_SIZE, from);
   else
      launch |= COPY_FROM_ROWS;
   if (to.blocks)
      p = copy_blocks(p, NVB0B5_SET_DST_BLOCK_SIZE, to);
   else
      launch |= COPY_TO_ROWS;
   *p++ = immediate(NVB0B5_LAUNCH_DMA, launch) | COPY_ENGINE;
   to.next(copy->stride);
   from.next(copy->stride);
   --copy->left;
   return p;
}

/* ---- Regions as Vulkan has them, of one layer ---- */

/* A level from one of its texels on. */
static inline CopySide copy_side(const nvk_tgd3d_native_level &level, const VkImageSubresourceLayers &sub, const VkOffset3D &at)
{
   const uint32_t x = uint32_t(at.x) * level.samples_x / level.texels_x;
   const uint32_t y = uint32_t(at.y) * level.samples_y / level.texels_y;
   const uint64_t layer = level.address + sub.baseArrayLayer * level.layer_stride;
   if (level.linear)
      return {layer + uint64_t(y) * level.row_stride + x * level.element_bytes, level.row_stride, nullptr, 0, 0, 0};
   return {layer, level.row_stride, &level, x, y, uint32_t(at.z)};
}

/* So many texels as elements, of which the last ones may stick out. */
static inline VkExtent2D copy_elements(const nvk_tgd3d_native_level &level, uint32_t width, uint32_t height)
{
   return {(width + level.texels_x - 1) / level.texels_x * level.samples_x,
           (height + level.texels_y - 1) / level.texels_y * level.samples_y};
}

/* Between a level and rows in a buffer, as in vk_image_buffer_copy_layout(). */
static inline CopySlices copy_rows(const nvk_tgd3d_native_level &level, uint64_t buffer, const VkBufferImageCopy &region, bool upload)
{
   const VkExtent3D &texels = region.imageExtent;
   const VkExtent2D rows = copy_elements(level, region.bufferRowLength ? region.bufferRowLength : texels.width,
                                         region.bufferImageHeight ? region.bufferImageHeight : texels.height);
   const uint32_t pitch = rows.width * level.element_bytes;
   const CopySide memory = {buffer + region.bufferOffset, pitch, nullptr, 0, 0, 0};
   const CopySide image = copy_side(level, region.imageSubresource, region.imageOffset);
   return {upload ? image : memory, upload ? memory : image, level.element_bytes,
           copy_elements(level, texels.width, texels.height), texels.depth, uint64_t(pitch) * rows.height};
}

/* An element here is one there, even if they stand for different numbers of
 * texels: then one is a compressed block. The extent is that of the source. */
static inline CopySlices copy_levels(const nvk_tgd3d_native_level &to, const nvk_tgd3d_native_level &from, const VkImageCopy &region)
{
   return {copy_side(to, region.dstSubresource, region.dstOffset), copy_side(from, region.srcSubresource, region.srcOffset),
           from.element_bytes, copy_elements(from, region.extent.width, region.extent.height), region.extent.depth, 0};
}

} // namespace tgd3d::gm20b
