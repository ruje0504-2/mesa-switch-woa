/* SPDX-License-Identifier: MIT
 *
 * Copies and fills.
 *
 * On GM20B the copy engine does them, with commands from here: see
 * gm20b/copies.h. That takes a few words, and leaves alone what the 3D engine
 * has for draws. NVK records the ones which its images are too special for, and
 * all of them if tgd3d has no memory for commands. It takes shaders for most.
 */
#include "tgd3d.h"
#include "gm20b/copies.h"
#include "gm20b/native.h"

#include <iterator>

namespace tgd3d {

using namespace gm20b;

CopyRange bytes_of(const Slice &slice, VkDeviceSize begin, VkDeviceSize bytes)
{
   begin += slice.offset;
   return {(uint64_t)(uintptr_t)slice.chunk, 0, {uint32_t(begin), 0, 0}, {uint32_t(begin + bytes), 1, 1}};
}

CopyRange texels_of(const Resource *res, UINT sub, const VkOffset3D &at, const VkExtent3D &size)
{
   /* An allocation which is made to be opened can have two images here. */
   const bool shared = res->storage.preinitialized || res->storage.externalShared;
   return {shared ? CopyRange::ANYTHING : (uint64_t)res->storage.image, sub,
           {uint32_t(at.x), uint32_t(at.y), uint32_t(at.z)},
           {at.x + size.width, at.y + size.height, at.z + size.depth}};
}

static bool overlap(const CopyRange &a, const CopyRange &b)
{
   if (a.object == CopyRange::ANYTHING || b.object == CopyRange::ANYTHING) return true;
   if (a.object != b.object || a.sub != b.sub) return false;
   for (UINT i = 0; i < 3; ++i)
      if (a.begin[i] >= b.end[i] || b.begin[i] >= a.end[i]) return false;
   return true;
}

/* Everything which has to come before a copy, and notes that it writes. `here`
 * says who records it. Copies often come in a row: tiles of a window, glyphs of
 * a text, parts of a vertex buffer. One has to wait for another only if they
 * have something in common that one of them writes. The copy engine does that by
 * itself, and otherwise it takes a barrier. Returns the order for the launch,
 * which is never zero, or that if nothing can be recorded. */
static uint32_t copy_begin(Device *dev, ImageStorage *write, const CopyRange &to, const CopyRange &from, bool here)
{
   end_rendering(dev);
   /* Clears of images which the copy leaves alone wait for their render pass:
    * it can still begin with them. */
   auto touches = [](const CopyRange &range, const ImageStorage &cleared) {
      return range.object == CopyRange::ANYTHING || range.object == (uint64_t)cleared.image;
   };
   for (const PendingClear &clear : dev->pendingClears) {
      const ImageStorage &cleared = clear.view->res->storage;
      if (touches(to, cleared) || touches(from, cleared)) {
         flush_pending_clears(dev, nullptr);
         break;
      }
   }
   const ImageStorage *image = write;
   if (!prepare_image_writes(dev, &image, 1) || !(here ? open_recording(dev) : cmd_nvk(dev) != VK_NULL_HANDLE))
      return 0;
   const uint32_t before = dev->copiesSinceBarrier;
   bool wait = before == std::size(dev->copiesTo);
   for (uint32_t i = 0; !wait && i < before; ++i)
      wait = overlap(dev->copiesTo[i], to) || overlap(dev->copiesTo[i], from) || overlap(dev->copiesFrom[i], to);
   uint32_t order = COPY_ANYTIME;
   if (!dev->barrierDedup || dev->workSinceBarrier || (wait && !(here && dev->copiesHere))) {
      command_barrier(dev);
      dev->copiesSinceBarrier = 0;
   } else if (wait) {
      order = COPY_IN_ORDER;
      dev->copiesSinceBarrier = 0;
   }
   dev->copiesHere = here && (dev->copiesHere || !dev->copiesSinceBarrier);
   dev->copiesTo[dev->copiesSinceBarrier] = to;
   dev->copiesFrom[dev->copiesSinceBarrier++] = from;
   if (write)
      image_use(dev, *write, true);
   else
      dev->bufferWriteSerial = ++dev->writeSerial;
   /* Everything since the barrier is in the lists. A new image also got its
    * layout, but nothing before can have used that. */
   dev->workSinceBarrier = false;
   dev->cmdHasWork = true;
   ++(here ? dev->stats.nativeCopies : dev->stats.otherCopies);
   return SUCCEEDED(dev->lost) ? order : 0;
}

/* As many launches as it takes. The first one has to come first. */
template<typename Copy> static void launch(Device *dev, Copy copy, uint32_t order)
{
   for (; copy.left; order = COPY_ANYTIME) {
      uint32_t *const p = native_command_room(dev, Copy::WORDS);
      dev->native.copying = true; /* not before that: a new piece has waited for all others */
      dev->commands.next = launch_next(p, &copy, order);
   }
}

bool copy_bytes(Device *dev, const Slice &to, VkDeviceSize at, const Slice &from, VkDeviceSize source, VkDeviceSize bytes)
{
   const bool here = dev->native.copies;
   const uint32_t order = copy_begin(dev, nullptr, bytes_of(to, at, bytes), bytes_of(from, source, bytes), here);
   if (!order)
      return false;
   if (!here) {
      const VkBufferCopy region = {from.offset + source, to.offset + at, bytes};
      const VkBuffer reads = slice_buffer(dev, from), writes = slice_buffer(dev, to);
      if (!reads || !writes)
         return false;
      dev->vk.CmdCopyBuffer(dev->cmd, reads, writes, 1, &region);
      return true;
   }
   launch(dev, CopyBytes{to.address() + at, from.address() + source, bytes}, order);
   return true;
}

bool fill_bytes(Device *dev, const Slice &slice, VkDeviceSize at, VkDeviceSize bytes, uint32_t value)
{
   const bool here = dev->native.copies;
   const uint32_t order = copy_begin(dev, nullptr, bytes_of(slice, at, bytes), {}, here);
   if (!order)
      return false;
   if (!here) {
      const VkBuffer buffer = slice_buffer(dev, slice);
      if (buffer)
         dev->vk.CmdFillBuffer(dev->cmd, buffer, slice.offset + at, bytes, value);
      return buffer != VK_NULL_HANDLE;
   }
   launch(dev, FillWords{slice.address() + at, bytes / 4, value}, order);
   return true;
}

/* ---- Images ---- */

/* False if NVK has to copy it. Most images only ever have one level copied. */
static bool find_level(const Device *dev, ImageStorage &storage, const VkImageSubresourceLayers &sub, nvk_tgd3d_native_level *level)
{
   if (!dev->native.copies)
      return false;
   if (storage.copiedLevel != sub.mipLevel) {
      storage.copiedLevel = UINT32_MAX;
      if (!dev->vk.Native.get_level(storage.image, sub.mipLevel, &storage.level))
         return false;
      storage.copiedLevel = sub.mipLevel;
   }
   *level = storage.level;
   return true;
}

/* Depth and stencil lie in one element, and only NVK takes them apart. */
static bool whole_elements(VkImageAspectFlags aspects) { return !(aspects & VK_IMAGE_ASPECT_STENCIL_BIT); }

bool copy_to_image(Device *dev, ImageStorage &image, const Slice &slice, const VkBufferImageCopy &region, const CopyRange &to,
                   const CopyRange &from)
{
   nvk_tgd3d_native_level level;
   const bool here = whole_elements(image.aspects) && find_level(dev, image, region.imageSubresource, &level);
   const uint32_t order = copy_begin(dev, &image, to, from, here);
   if (!order)
      return false;
   if (!here) {
      const VkBuffer buffer = slice_buffer(dev, slice);
      if (buffer)
         dev->vk.CmdCopyBufferToImage(dev->cmd, buffer, image.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
      return buffer != VK_NULL_HANDLE;
   }
   launch(dev, copy_rows(level, slice.chunk->address, region, true), order);
   return true;
}

bool copy_from_image(Device *dev, const Slice &slice, ImageStorage &image, const VkBufferImageCopy &region, const CopyRange &to,
                     const CopyRange &from)
{
   nvk_tgd3d_native_level level;
   const bool here = whole_elements(image.aspects) && find_level(dev, image, region.imageSubresource, &level);
   const uint32_t order = copy_begin(dev, nullptr, to, from, here);
   if (order)
      image_use(dev, image, false);
   if (!order || FAILED(dev->lost))
      return false;
   if (!here) {
      const VkBuffer buffer = slice_buffer(dev, slice);
      if (buffer)
         dev->vk.CmdCopyImageToBuffer(dev->cmd, image.image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &region);
      return buffer != VK_NULL_HANDLE;
   }
   launch(dev, copy_rows(level, slice.chunk->address, region, false), order);
   return true;
}

bool copy_image(Device *dev, ImageStorage &target, ImageStorage &source, const VkImageCopy &region, const CopyRange &to,
                const CopyRange &from)
{
   nvk_tgd3d_native_level out, in;
   const bool here = (target.aspects == source.aspects || whole_elements(target.aspects | source.aspects)) &&
                     find_level(dev, target, region.dstSubresource, &out) && find_level(dev, source, region.srcSubresource, &in) &&
                     out.element_bytes == in.element_bytes && out.samples_x == in.samples_x && out.samples_y == in.samples_y;
   const uint32_t order = copy_begin(dev, &target, to, from, here);
   if (order)
      image_use(dev, source, false);
   if (!order || FAILED(dev->lost))
      return false;
   if (!here) {
      dev->vk.CmdCopyImage(dev->cmd, source.image, VK_IMAGE_LAYOUT_GENERAL, target.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
      return true;
   }
   launch(dev, copy_levels(out, in, region), order);
   return true;
}

}
