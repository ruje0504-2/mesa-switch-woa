/* SPDX-License-Identifier: MIT */
#include "nvk_transfers.h"

#include "nvk_probe.h"

#include <cinttypes>
#include <cstdarg>
#include <cstring>

namespace {

enum : uint32_t { BUFFER_BYTES = 1 << 20, ODD_BYTES = 1022, QUERIES = 64, INVOCATIONS = 128 };

std::string __attribute__((format(printf, 1, 2)))
text(const char *format, ...)
{
   char buffer[240];
   va_list args;
   va_start(args, format);
   vsnprintf(buffer, sizeof(buffer), format, args);
   va_end(args);
   return buffer;
}

struct FormatSize {
   uint32_t bytes, width, height; /* of one block */
};

FormatSize
format_size(VkFormat format, VkImageAspectFlags aspect)
{
   switch (format) {
   case VK_FORMAT_R8_UNORM: case VK_FORMAT_S8_UINT: return {1, 1, 1};
   case VK_FORMAT_D16_UNORM: return {2, 1, 1};
   case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT:
      return {aspect == VK_IMAGE_ASPECT_STENCIL_BIT ? 1u : 4u, 1, 1};
   case VK_FORMAT_R16G16B16A16_SFLOAT: return {8, 1, 1};
   case VK_FORMAT_R32G32B32A32_SFLOAT: return {16, 1, 1};
   case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return {8, 4, 4};
   default: return {4, 1, 1};
   }
}

bool
is_color(const PassImage &image)
{
   return image.aspects == VK_IMAGE_ASPECT_COLOR_BIT;
}

bool
is_compressed(const PassImage &image)
{
   return image.format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
}

uint32_t
level_size(uint32_t size, uint32_t level)
{
   return std::max(size >> level, 1u);
}

} // namespace

Transfers::Transfers(scene *s, const Passes &passes, std::mt19937 &rng) : vk_(*s->host), rng_(rng)
{
   add("bc1", VK_IMAGE_TYPE_2D, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, {256, 128, 1}, 3, 2);
   add("volume", VK_IMAGE_TYPE_3D, VK_FORMAT_R8G8B8A8_UNORM, {64, 64, 16}, 2, 1);
   add("volume16f", VK_IMAGE_TYPE_3D, VK_FORMAT_R16G16B16A16_SFLOAT, {64, 48, 8}, 1, 1);
   add("rgba32f", VK_IMAGE_TYPE_2D, VK_FORMAT_R32G32B32A32_SFLOAT, {200, 100, 1}, 2, 3);
   for (const PassImage &image : passes.images()) {
      if (image.memory)
         all_.push_back(&image);
   }
   for (const PassImage &image : images_)
      all_.push_back(&image);
   for (unsigned i = 0; i < BUFFERS + 1; i++) {
      contents_[i].resize(i == ODD ? ODD_BYTES : BUFFER_BYTES);
      buffers_[i] = nvk_host_buffer_create(&vk_, contents_[i].size());
   }
   VkQueryPoolCreateInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
   info.queryType = VK_QUERY_TYPE_OCCLUSION;
   info.queryCount = QUERIES;
   NVK_HOST_VK(vk_.CreateQueryPool(vk_.device, &info, nullptr, &queries_));
   restart();
}

Transfers::~Transfers()
{
   vk_.DestroyQueryPool(vk_.device, queries_, nullptr);
   for (nvk_host_buffer &buffer : buffers_)
      nvk_host_buffer_finish(&vk_, &buffer);
   for (const PassImage &image : images_) {
      vk_.DestroyImage(vk_.device, image.handle, nullptr);
      vk_.FreeMemory(vk_.device, image.memory, nullptr);
   }
}

void
Transfers::add(const char *name, VkImageType type, VkFormat format, VkExtent3D extent, uint32_t levels, uint32_t layers)
{
   PassImage image;
   image.name = name;
   image.format = format;
   image.width = extent.width;
   image.height = extent.height;
   image.depth = extent.depth;
   image.levels = levels;
   image.layers = layers;
   VkImageCreateInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
   info.imageType = type;
   info.format = format;
   info.extent = extent;
   info.mipLevels = levels;
   info.arrayLayers = layers;
   info.samples = VK_SAMPLE_COUNT_1_BIT;
   info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   NVK_HOST_VK(vk_.CreateImage(vk_.device, &info, nullptr, &image.handle));
   VkMemoryRequirements req;
   vk_.GetImageMemoryRequirements(vk_.device, image.handle, &req);
   VkMemoryAllocateInfo allocate = {};
   allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   allocate.allocationSize = req.size;
   allocate.memoryTypeIndex = __builtin_ctz(req.memoryTypeBits);
   NVK_HOST_VK(vk_.AllocateMemory(vk_.device, &allocate, nullptr, &image.memory));
   NVK_HOST_VK(vk_.BindImageMemory(vk_.device, image.handle, image.memory, 0));
   image.address = nvk_probe_image_address(image.handle);
   image.size = nvk_probe_image_bytes(image.handle);
   images_.push_back(image);
}

void
Transfers::restart()
{
   effects_.clear();
   draws = false;
   resolves = 0;
   for (unsigned b = 0; b < BUFFERS + 1; b++) {
      for (uint32_t i = 0; i < contents_[b].size(); i += 4) {
         const uint32_t word = (b + 1) << 28 | i / 4;
         memcpy(&contents_[b][i], &word, std::min<size_t>(contents_[b].size() - i, 4));
      }
      memcpy(buffers_[b].map, contents_[b].data(), contents_[b].size());
   }
}

const PassImage &
Transfers::any_image(const std::function<bool(const PassImage &)> &fits)
{
   std::vector<const PassImage *> candidates;
   for (const PassImage *image : all_) {
      if (fits(*image))
         candidates.push_back(image);
   }
   NVK_HOST_CHECK(!candidates.empty());
   return *candidates[pick(candidates.size())];
}

std::string
Transfers::copy_buffer()
{
   const unsigned from = pick(BUFFERS), to = pick(4) ? 1 - from : from;
   VkBufferCopy regions[4];
   const unsigned count = pick(3) ? 1 : 1 + pick(4), align = 1u << pick(6);
   std::string what = text("copy buffer %u -> %u", from, to);
   /* Each region stays in its own part of the buffers, and one buffer is
    * split into halves to copy from and to. */
   const uint32_t part = BUFFER_BYTES / 2 / count;
   for (unsigned i = 0; i < count; i++) {
      const uint32_t limit = pick(4) ? 2048 : part / 2;
      const uint32_t size = std::max((1 + pick(limit)) & ~(align - 1), align);
      const auto offset = [&] { return i * part + (pick(part - size + 1) & ~(align - 1)); };
      regions[i] = {offset(), BUFFER_BYTES / 2 + offset(), size};
      what += text(", %" PRIx64 "+%" PRIx64 " to %" PRIx64, regions[i].srcOffset, regions[i].size, regions[i].dstOffset);
      const VkBufferCopy r = regions[i];
      effects_.push_back([this, from, to, r] {
         memcpy(&contents_[to][r.dstOffset], &contents_[from][r.srcOffset], r.size);
      });
   }
   vk_.CmdCopyBuffer(cmd_, buffers_[from].handle, buffers_[to].handle, count, regions);
   return what;
}

std::string
Transfers::fill_buffer()
{
   const unsigned to = pick(8) ? pick(BUFFERS) : unsigned(ODD);
   const uint32_t offset = pick(contents_[to].size() / 4) * 4, value = pick(2) ? rng_() : 0;
   /* What is behind the last whole word stays as it is. */
   const uint32_t left = (contents_[to].size() - offset) & ~3u;
   const uint32_t size = 4 + 4 * pick(std::min(left / 4, pick(4) ? 1024u : left / 4));
   const bool whole = to == ODD || !pick(8);
   const uint32_t bytes = whole ? left : size;
   vk_.CmdFillBuffer(cmd_, buffers_[to].handle, offset, whole ? VK_WHOLE_SIZE : size, value);
   effects_.push_back([this, to, offset, bytes, value] {
      for (uint32_t i = 0; i < bytes; i += 4)
         memcpy(&contents_[to][offset + i], &value, 4);
   });
   return text("fill buffer %u at %x, %x bytes with %x", to, offset, bytes, value);
}

std::string
Transfers::update_buffer()
{
   const unsigned to = pick(BUFFERS);
   const uint32_t size = 4 + 4 * pick(pick(4) ? 64 : 1024), offset = pick((BUFFER_BYTES - size) / 4) * 4;
   std::vector<uint32_t> data(size / 4);
   for (uint32_t &d : data)
      d = rng_();
   vk_.CmdUpdateBuffer(cmd_, buffers_[to].handle, offset, size, data.data());
   effects_.push_back([this, to, offset, data] { memcpy(&contents_[to][offset], data.data(), data.size() * 4); });
   return text("update buffer %u at %x, %x bytes", to, offset, size);
}

std::string
Transfers::copy_buffer_image(bool to_image)
{
   const PassImage &image = any_image([](const PassImage &i) { return i.samples == 1; });
   VkBufferImageCopy regions[3] = {};
   const unsigned count = pick(3) ? 1 : 1 + pick(3), buffer = pick(BUFFERS);
   std::string what = text("copy %s %s buffer %u", image.name.c_str(), to_image ? "from" : "to", buffer);
   for (unsigned i = 0; i < count; i++) {
      VkBufferImageCopy &r = regions[i];
      const VkImageAspectFlagBits aspect = is_color(image) ? VK_IMAGE_ASPECT_COLOR_BIT :
         (image.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) && (!(image.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) || pick(2)) ?
         VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
      const FormatSize f = format_size(image.format, aspect);
      const uint32_t level = pick(image.levels);
      const uint32_t width = level_size(image.width, level), height = level_size(image.height, level),
                     depth = level_size(image.depth, level);
      /* In blocks; the last one of a level may be cut off. */
      const uint32_t across = (width + f.width - 1) / f.width, down = (height + f.height - 1) / f.height;
      const uint32_t x = pick(3) ? 0 : pick(across), y = pick(3) ? 0 : pick(down), z = pick(depth);
      /* Often just one group of the driver's shader, like many dispatches of the test */
      const bool small = pick(2);
      const uint32_t w = 1 + pick(std::min(across - x, small ? 8u : 128u));
      const uint32_t h = 1 + pick(std::min(down - y, small ? 8u : 64u));
      r.imageSubresource.aspectMask = aspect;
      r.imageSubresource.mipLevel = level;
      r.imageSubresource.baseArrayLayer = pick(image.layers);
      r.imageSubresource.layerCount = 1 + pick(std::min(image.layers - r.imageSubresource.baseArrayLayer, 3u));
      r.imageOffset = {int32_t(x * f.width), int32_t(y * f.height), int32_t(z)};
      r.imageExtent = {std::min(w * f.width, width - x * f.width), std::min(h * f.height, height - y * f.height),
                       1 + pick(std::min(depth - z, 4u))};
      r.bufferRowLength = pick(2) ? 0 : (w + pick(20)) * f.width;
      r.bufferImageHeight = pick(2) ? 0 : (h + pick(10)) * f.height;
      const uint32_t step = std::max(f.bytes, 4u); /* depth and stencil need multiples of 4 */
      r.bufferOffset = pick(4096) * step;
      what += text(", aspect %x level %u layers %u+%u at %d %d %d size %ux%ux%u, offset %" PRIx64 " row %u height %u",
                   aspect, level, r.imageSubresource.baseArrayLayer, r.imageSubresource.layerCount, r.imageOffset.x,
                   r.imageOffset.y, r.imageOffset.z, r.imageExtent.width, r.imageExtent.height, r.imageExtent.depth,
                   r.bufferOffset, r.bufferRowLength, r.bufferImageHeight);
   }
   if (to_image)
      vk_.CmdCopyBufferToImage(cmd_, buffers_[buffer].handle, image.handle, VK_IMAGE_LAYOUT_GENERAL, count, regions);
   else
      vk_.CmdCopyImageToBuffer(cmd_, image.handle, VK_IMAGE_LAYOUT_GENERAL, buffers_[buffer].handle, count, regions);
   return what;
}

std::string
Transfers::copy_image()
{
   const PassImage &src = any_image([](const PassImage &) { return true; });
   const PassImage &dst = any_image([&](const PassImage &i) {
      if (i.samples != src.samples || is_color(i) != is_color(src) || is_compressed(i) != is_compressed(src))
         return false;
      return is_color(i) ? format_size(i.format, 0).bytes == format_size(src.format, 0).bytes : i.format == src.format;
   });
   const FormatSize f = format_size(src.format, 0);
   VkImageCopy regions[2] = {};
   const unsigned count = &src == &dst || pick(3) ? 1 : 2;
   std::string what = "copy " + src.name + " to " + dst.name;
   for (unsigned i = 0; i < count; i++) {
      VkImageCopy &r = regions[i];
      /* Within one image from one part to another */
      const bool same = &src == &dst, flat = src.layers == 1 && src.depth == 1;
      const uint32_t from = pick(src.levels), to = same && flat ? (from + 1) % dst.levels : pick(dst.levels);
      const auto side = [&](const PassImage &image, uint32_t level, bool target, VkImageSubresourceLayers &sub,
                            VkOffset3D &offset) {
         sub.aspectMask = image.aspects;
         sub.mipLevel = level;
         const bool volume = image.depth > 1;
         const uint32_t slices = volume ? level_size(image.depth, level) : image.layers;
         const uint32_t slice = same && slices > 1 ? (target ? slices - 1 : 0) : pick(slices);
         sub.baseArrayLayer = volume ? 0 : slice;
         sub.layerCount = 1;
         offset = {0, 0, int32_t(volume ? slice : 0)};
         return slices - slice;
      };
      uint32_t slices = side(src, from, false, r.srcSubresource, r.srcOffset);
      slices = std::min(slices, side(dst, to, true, r.dstSubresource, r.dstOffset));
      if (same && flat && from == to) {
         /* Left half to right half */
         r.extent = {src.width / 2, src.height, 1};
         r.dstOffset.x = src.width / 2;
      } else {
         const uint32_t width = std::min(level_size(src.width, from), level_size(dst.width, to)) / f.width;
         const uint32_t height = std::min(level_size(src.height, from), level_size(dst.height, to)) / f.height;
         const uint32_t w = std::max(pick(2) ? width : pick(width + 1), 1u);
         const uint32_t h = std::max(pick(2) ? height : pick(height + 1), 1u);
         r.extent = {w * f.width, h * f.height, 1};
         const bool volumes = src.depth > 1 && dst.depth > 1;
         const uint32_t n = same ? 1 : 1 + pick(std::min(slices, 3u));
         if (volumes || src.depth > 1 || dst.depth > 1)
            r.extent.depth = n;
         if (src.depth == 1)
            r.srcSubresource.layerCount = n;
         if (dst.depth == 1)
            r.dstSubresource.layerCount = n;
      }
      what += text(", level %u layers %u+%u z %d to level %u layers %u+%u at %d z %d size %ux%ux%u", from,
                   r.srcSubresource.baseArrayLayer, r.srcSubresource.layerCount, r.srcOffset.z, to,
                   r.dstSubresource.baseArrayLayer, r.dstSubresource.layerCount, r.dstOffset.x, r.dstOffset.z,
                   r.extent.width, r.extent.height, r.extent.depth);
   }
   vk_.CmdCopyImage(cmd_, src.handle, VK_IMAGE_LAYOUT_GENERAL, dst.handle, VK_IMAGE_LAYOUT_GENERAL, count, regions);
   draws = true;
   return what;
}

std::string
Transfers::blit_image()
{
   const PassImage &src = any_image([](const PassImage &i) { return i.samples == 1 && !i.pitch; });
   const PassImage &dst = any_image([&](const PassImage &i) {
      if (i.samples != 1 || i.pitch || is_compressed(i) || !i.memory)
         return false;
      return is_color(src) ? is_color(i) : i.format == src.format;
   });
   VkImageBlit r = {};
   const auto side = [&](const PassImage &image, VkImageSubresourceLayers &sub, VkOffset3D offsets[2]) {
      sub.aspectMask = image.aspects;
      sub.mipLevel = pick(image.levels);
      sub.baseArrayLayer = pick(image.layers);
      sub.layerCount = 1;
      const int width = level_size(image.width, sub.mipLevel), height = level_size(image.height, sub.mipLevel);
      offsets[0] = {int32_t(pick(2) ? 0 : pick(width)), int32_t(pick(2) ? 0 : pick(height)), 0};
      offsets[1] = {width, height, int32_t(pick(3) ? 1 : level_size(image.depth, sub.mipLevel))};
      if (!pick(4))
         std::swap(offsets[0].x, offsets[1].x);
      if (!pick(4))
         std::swap(offsets[0].y, offsets[1].y);
   };
   side(src, r.srcSubresource, r.srcOffsets);
   side(dst, r.dstSubresource, r.dstOffsets);
   if (src.depth > 1 || dst.depth > 1) {
      r.srcSubresource.baseArrayLayer = r.dstSubresource.baseArrayLayer = 0;
   } else {
      const uint32_t layers = std::min(src.layers - r.srcSubresource.baseArrayLayer,
                                       dst.layers - r.dstSubresource.baseArrayLayer);
      r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1 + pick(layers);
   }
   const auto &from = r.srcSubresource;
   const auto &to = r.dstSubresource;
   if (&src == &dst && from.mipLevel == to.mipLevel &&
       from.baseArrayLayer < to.baseArrayLayer + to.layerCount &&
       to.baseArrayLayer < from.baseArrayLayer + from.layerCount) {
      /* Never blit a subresource over itself. Keep the random flips. */
      const int width = level_size(src.width, from.mipLevel);
      NVK_HOST_CHECK(width >= 2);
      const bool flip_src = r.srcOffsets[0].x > r.srcOffsets[1].x;
      const bool flip_dst = r.dstOffsets[0].x > r.dstOffsets[1].x;
      r.srcOffsets[flip_src].x = 0;
      r.srcOffsets[!flip_src].x = width / 2;
      r.dstOffsets[flip_dst].x = width / 2;
      r.dstOffsets[!flip_dst].x = width;
   }
   /* Log the final offsets and layers actually passed to the driver. */
   std::string what = "blit " + src.name + " to " + dst.name;
   const auto describe = [&](const VkImageSubresourceLayers &sub, const VkOffset3D offsets[2]) {
      what += text(", level %u layer %u from %d %d %d to %d %d %d", sub.mipLevel, sub.baseArrayLayer, offsets[0].x,
                   offsets[0].y, offsets[0].z, offsets[1].x, offsets[1].y, offsets[1].z);
   };
   describe(from, r.srcOffsets);
   describe(to, r.dstOffsets);
   const VkFilter filter = is_color(src) && pick(2) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
   vk_.CmdBlitImage(cmd_, src.handle, VK_IMAGE_LAYOUT_GENERAL, dst.handle, VK_IMAGE_LAYOUT_GENERAL, 1, &r, filter);
   draws = true;
   return what + text(", %u layers, filter %u", r.srcSubresource.layerCount, filter);
}

std::string
Transfers::resolve_image()
{
   const PassImage &src = any_image([](const PassImage &i) { return i.samples > 1 && is_color(i); });
   const PassImage &dst = any_image([&](const PassImage &i) {
      return i.samples == 1 && i.format == src.format && !i.pitch && i.depth == 1;
   });
   VkImageResolve r = {};
   const uint32_t level = pick(dst.levels);
   r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, pick(src.layers), 1};
   r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, pick(dst.layers), 1};
   const uint32_t layers = std::min(src.layers - r.srcSubresource.baseArrayLayer,
                                    dst.layers - r.dstSubresource.baseArrayLayer);
   r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1 + pick(layers);
   r.extent = {1 + pick(std::min(src.width, level_size(dst.width, level))),
               1 + pick(std::min(src.height, level_size(dst.height, level))), 1};
   vk_.CmdResolveImage(cmd_, src.handle, VK_IMAGE_LAYOUT_GENERAL, dst.handle, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
   resolves++;
   return "resolve " + src.name + " to " + dst.name + text(", level %u layers %u and %u, %u of them, %ux%u", level,
          r.srcSubresource.baseArrayLayer, r.dstSubresource.baseArrayLayer, r.srcSubresource.layerCount, r.extent.width,
          r.extent.height);
}

std::string
Transfers::clear_image()
{
   const PassImage &image = any_image([](const PassImage &i) { return !is_compressed(i) && !i.pitch; });
   VkImageSubresourceRange range = {};
   range.aspectMask = image.aspects;
   if (!is_color(image) && image.aspects != VK_IMAGE_ASPECT_DEPTH_BIT && image.aspects != VK_IMAGE_ASPECT_STENCIL_BIT &&
       pick(2))
      range.aspectMask = pick(2) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
   range.baseMipLevel = pick(image.levels);
   range.levelCount = 1 + pick(image.levels - range.baseMipLevel);
   range.baseArrayLayer = pick(image.layers);
   range.layerCount = 1 + pick(image.layers - range.baseArrayLayer);
   if (is_color(image)) {
      VkClearColorValue value = {};
      value.float32[pick(4)] = pick(3) / 2.0f;
      vk_.CmdClearColorImage(cmd_, image.handle, VK_IMAGE_LAYOUT_GENERAL, &value, 1, &range);
   } else {
      const VkClearDepthStencilValue value = {pick(3) / 2.0f, pick(3)};
      vk_.CmdClearDepthStencilImage(cmd_, image.handle, VK_IMAGE_LAYOUT_GENERAL, &value, 1, &range);
   }
   return "clear " + image.name + text(", aspects %x levels %u+%u layers %u+%u", range.aspectMask, range.baseMipLevel,
                                       range.levelCount, range.baseArrayLayer, range.layerCount);
}

/* The results are not followed, only what the shader gets. */
std::string
Transfers::copy_queries()
{
   const uint32_t first = pick(QUERIES), count = 1 + pick(QUERIES - first);
   const VkQueryResultFlags flags = (pick(2) ? VK_QUERY_RESULT_64_BIT : 0) |
                                    (pick(2) ? VK_QUERY_RESULT_WITH_AVAILABILITY_BIT : 0) |
                                    (pick(2) ? VK_QUERY_RESULT_PARTIAL_BIT : 0);
   const VkDeviceSize offset = pick(64) * 16, stride = 16 + 8 * pick(3);
   vk_.CmdCopyQueryPoolResults(cmd_, queries_, first, count, buffers_[0].handle, offset, stride, flags);
   return text("copy queries %u+%u, offset %" PRIx64 " stride %" PRIx64 " flags %x", first, count, offset, stride, flags);
}

std::string
Transfers::record(VkCommandBuffer cmd)
{
   cmd_ = cmd;
   recorded++;
   switch (pick(16)) {
   case 0: case 1: case 2: return copy_buffer();
   case 3: case 4: return fill_buffer();
   case 5: case 6: return update_buffer();
   case 7: case 8: return copy_buffer_image(true);
   case 9: return copy_buffer_image(false);
   case 10: case 11: return copy_image();
   case 12: return blit_image();
   case 13: return resolve_image();
   case 14: return clear_image();
   default: return copy_queries();
   }
}

/* See vk_meta_copy_fill_update.c for what these shaders do. */
std::string
Transfers::run(const std::string &shader, const uint32_t *push, const uint32_t groups[3])
{
   const bool copy = !shader.rfind("vk-meta-copy-buffer ", 0);
   if (!copy && shader.rfind("vk-meta-fill-buffer ", 0))
      return "";
   const auto address = [push](unsigned i) { return (uint64_t)push[i + 1] << 32 | push[i]; };
   const uint32_t size = push[copy ? 4 : 3];
   /* A copy moves as much at a time as the addresses and the size allow. */
   uint32_t chunk = 4;
   if (copy) {
      const uint64_t all = address(0) | address(2) | size;
      chunk = std::min<uint64_t>(all & -all, 16);
      const auto known = chunks_.emplace(shader, chunk);
      if (known.first->second != chunk)
         return text("a copy in steps of %u bytes uses the shader for %u", chunk, known.first->second);
   }
   if (!size || groups[0] != (size + INVOCATIONS * chunk - 1) / (INVOCATIONS * chunk) || groups[1] != 1 || groups[2] != 1)
      return text("%u groups for %x bytes in steps of %u", groups[0], size, chunk);
   auto *dst = static_cast<uint8_t *>(nvk_stream_map(address(copy ? 2 : 0), size));
   if (!dst)
      return "it writes to memory which is not mapped";
   if (copy) {
      const void *src = nvk_stream_map(address(0), size);
      if (!src)
         return "it reads memory which is not mapped";
      memmove(dst, src, size);
   } else {
      for (uint32_t i = 0; i < size; i += 4)
         memcpy(dst + i, &push[2], 4);
   }
   return "";
}

std::string
Transfers::check()
{
   for (const auto &effect : effects_)
      effect();
   for (unsigned b = 0; b < BUFFERS + 1; b++) {
      const auto *got = static_cast<const uint8_t *>(buffers_[b].map);
      const uint32_t size = contents_[b].size();
      if (!memcmp(got, contents_[b].data(), size))
         continue;
      uint32_t i = 0;
      while (got[i] == contents_[b][i])
         i++;
      uint32_t word = 0, want = 0;
      memcpy(&word, got + (i & ~3u), std::min(size - (i & ~3u), 4u));
      memcpy(&want, &contents_[b][i & ~3u], std::min(size - (i & ~3u), 4u));
      return text("buffer %u holds %x at %x instead of %x", b, word, i & ~3u, want);
   }
   return "";
}
