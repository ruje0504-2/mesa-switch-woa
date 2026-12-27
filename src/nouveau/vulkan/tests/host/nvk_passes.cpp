/* SPDX-License-Identifier: MIT */
#include "nvk_passes.h"

#include "nvk_probe.h"

#include <algorithm>
#include <cinttypes>
#include <cstdarg>

extern "C" {
#include "drf.h"
#include "clb197.h"
}

namespace {

constexpr uint32_t WIDTH = 640, HEIGHT = 368;

VkImageAspectFlags
aspects_of(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_D16_UNORM:
   case VK_FORMAT_D32_SFLOAT: return VK_IMAGE_ASPECT_DEPTH_BIT;
   case VK_FORMAT_D24_UNORM_S8_UINT:
   case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   case VK_FORMAT_S8_UINT: return VK_IMAGE_ASPECT_STENCIL_BIT;
   default: return VK_IMAGE_ASPECT_COLOR_BIT;
   }
}

std::string
describe(const char *format, ...) __attribute__((format(printf, 1, 2)));
std::string
describe(const char *format, ...)
{
   char text[300];
   va_list args;
   va_start(args, format);
   vsnprintf(text, sizeof(text), format, args);
   va_end(args);
   return text;
}

}

unsigned
RenderPass::resolves() const
{
   return std::count_if(color, color + colors, [](const PassAttachment &a) { return a.resolve; }) +
          (depth.resolve || stencil.resolve);
}

std::string
RenderPass::text() const
{
   std::string text = describe("%ux%u+%d+%d, %u layers, views %x, attachments", area.extent.width, area.extent.height,
                               area.offset.x, area.offset.y, layers, view_mask);
   const auto add = [&](const PassAttachment &a) {
      text += a.view ? describe(" %s/%u/%u%s", a.view->image->name.c_str(), a.view->level, a.view->layer,
                                a.resolve ? "(resolved)" : "") : " none";
   };
   for (unsigned i = 0; i < colors; i++)
      add(color[i]);
   text += ", depth";
   add(depth);
   text += ", stencil";
   add(stencil);
   return text;
}

Passes::Passes(scene *s, std::mt19937 &rng) : s_(s), vk_(*s->host), rng_(rng)
{
   adopt(s->color[0], "color0");
   adopt(s->color[1], "color1");
   adopt(s->depth, "depth");

   add("rgba8", VK_FORMAT_R8G8B8A8_UNORM, WIDTH, HEIGHT, 3, 6, 1);
   add("bgra8", s->color[0].format, WIDTH, HEIGHT, 1, 3, 1);
   add("srgb", VK_FORMAT_B8G8R8A8_SRGB, WIDTH, HEIGHT, 1, 1, 1);
   add("rgba16f", VK_FORMAT_R16G16B16A16_SFLOAT, WIDTH, HEIGHT, 3, 6, 1);
   add("r11g11b10f", VK_FORMAT_B10G11R11_UFLOAT_PACK32, WIDTH / 2, HEIGHT / 2, 1, 1, 1);
   add("rgb10a2", VK_FORMAT_A2B10G10R10_UNORM_PACK32, WIDTH, HEIGHT, 2, 1, 1);
   add("r8", VK_FORMAT_R8_UNORM, WIDTH, HEIGHT, 1, 1, 1);
   add("rgba8 3D", VK_FORMAT_R8G8B8A8_UNORM, 128, 128, 2, 1, 1, 8);
   for (uint32_t samples = 2; samples <= 8; samples *= 2) {
      add(describe("rgba8 x%u", samples).c_str(), VK_FORMAT_R8G8B8A8_UNORM, WIDTH, HEIGHT, 1, 3, samples);
      add(describe("rgba16f x%u", samples).c_str(), VK_FORMAT_R16G16B16A16_SFLOAT, WIDTH, HEIGHT, 1, 1, samples);
      add(describe("d24s8 x%u", samples).c_str(), VK_FORMAT_D24_UNORM_S8_UINT, WIDTH, HEIGHT, 1, 3, samples);
   }
   add("d32f", VK_FORMAT_D32_SFLOAT, WIDTH, HEIGHT, 3, 6, 1);
   add("d32f x4", VK_FORMAT_D32_SFLOAT, WIDTH, HEIGHT, 1, 1, 4);
   add("d24s8", VK_FORMAT_D24_UNORM_S8_UINT, WIDTH, HEIGHT, 3, 6, 1);
   add("d16", VK_FORMAT_D16_UNORM, WIDTH, HEIGHT, 1, 1, 1);
   add("d32fs8", VK_FORMAT_D32_SFLOAT_S8_UINT, WIDTH, HEIGHT, 1, 2, 1);
   add("s8", VK_FORMAT_S8_UINT, WIDTH, HEIGHT, 1, 2, 1);
   if (vk_.has_format_modifiers) {
      add("linear", VK_FORMAT_B8G8R8A8_UNORM, WIDTH, HEIGHT, 1, 1, 1, 1, WIDTH * 4);
      add("linear2", VK_FORMAT_R8G8B8A8_UNORM, WIDTH, HEIGHT, 1, 1, 1, 1, WIDTH * 4 + 128);
      /* The hardware cannot render to this one */
      add("unaligned", VK_FORMAT_B8G8R8A8_UNORM, WIDTH, HEIGHT, 1, 1, 1, 1, WIDTH * 4 + 32);
   }

   for (const PassImage &image : images_) {
      if (image.depth > 1) {
         for (uint32_t level = 0; level < image.levels; level++) {
            add_view(image, level, 0, 2);
            add_view(image, level, 3, 1);
         }
         continue;
      }
      for (uint32_t level = 0; level < image.levels; level++) {
         add_view(image, level, 0, image.layers);
         if (image.layers > 1) {
            add_view(image, level, 0, 1);
            add_view(image, level, 1, image.layers - 1);
            add_view(image, level, image.layers - 1, 1);
         }
      }
   }
   last_ = plain(0);
}

Passes::~Passes()
{
   for (const PassView &view : views_)
      vk_.DestroyImageView(vk_.device, view.handle, nullptr);
   for (const PassImage &image : images_) {
      if (!image.memory)
         continue;
      vk_.DestroyImage(vk_.device, image.handle, nullptr);
      vk_.FreeMemory(vk_.device, image.memory, nullptr);
   }
}

void
Passes::adopt(const nvk_host_image &from, const char *name)
{
   PassImage image;
   image.handle = from.handle;
   image.format = from.format;
   image.aspects = aspects_of(from.format);
   image.width = from.width;
   image.height = from.height;
   image.address = nvk_probe_image_address(from.handle);
   VkMemoryRequirements req;
   vk_.GetImageMemoryRequirements(vk_.device, from.handle, &req);
   image.size = req.size;
   image.name = name;
   images_.push_back(image);
}

PassImage &
Passes::add(const char *name, VkFormat format, uint32_t width, uint32_t height, uint32_t levels, uint32_t layers,
            uint32_t samples, uint32_t depth, uint32_t pitch)
{
   PassImage image;
   image.format = format;
   image.aspects = aspects_of(format);
   image.width = width;
   image.height = height;
   image.depth = depth;
   image.levels = levels;
   image.layers = layers;
   image.samples = samples;
   image.pitch = pitch;
   image.name = name;

   VkSubresourceLayout plane = {};
   plane.rowPitch = pitch;
   VkImageDrmFormatModifierExplicitCreateInfoEXT modifier = {};
   modifier.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT;
   modifier.drmFormatModifier = 0; /* linear */
   modifier.drmFormatModifierPlaneCount = 1;
   modifier.pPlaneLayouts = &plane;
   VkImageCreateInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
   info.pNext = pitch ? &modifier : nullptr;
   info.flags = depth > 1 ? VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT : 0;
   info.imageType = depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
   info.format = format;
   info.extent = {width, height, depth};
   info.mipLevels = levels;
   info.arrayLayers = layers;
   info.samples = VkSampleCountFlagBits(samples);
   info.tiling = pitch ? VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT : VK_IMAGE_TILING_OPTIMAL;
   info.usage = VK_IMAGE_USAGE_SAMPLED_BIT |
                (image.aspects == VK_IMAGE_ASPECT_COLOR_BIT ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
                                                            : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
   NVK_HOST_VK(vk_.CreateImage(vk_.device, &info, nullptr, &image.handle));
   VkMemoryRequirements req;
   vk_.GetImageMemoryRequirements(vk_.device, image.handle, &req);
   image.size = req.size;
   VkMemoryAllocateInfo allocate = {};
   allocate.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
   allocate.allocationSize = req.size;
   allocate.memoryTypeIndex = __builtin_ctz(req.memoryTypeBits);
   NVK_HOST_VK(vk_.AllocateMemory(vk_.device, &allocate, nullptr, &image.memory));
   NVK_HOST_VK(vk_.BindImageMemory(vk_.device, image.handle, image.memory, 0));
   image.address = nvk_probe_image_address(image.handle);
   images_.push_back(image);
   return images_.back();
}

void
Passes::add_view(const PassImage &image, uint32_t level, uint32_t layer, uint32_t layers)
{
   PassView view;
   view.image = &image;
   view.level = level;
   view.layer = layer;
   view.layers = layers;
   VkImageViewCreateInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
   info.image = image.handle;
   info.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
   info.format = image.format;
   info.subresourceRange = {image.aspects, level, 1, layer, layers};
   NVK_HOST_VK(vk_.CreateImageView(vk_.device, &info, nullptr, &view.handle));
   views_.push_back(view);
}

RenderPass
Passes::plain(unsigned target) const
{
   RenderPass p;
   p.area = {{0, 0}, {1280, 720}};
   p.samples = 1;
   p.colors = 1;
   for (const PassView &view : views_) {
      if (view.image == &images_[target])
         p.color[0].view = &view;
      if (view.image == &images_[2])
         p.depth.view = &view;
   }
   return p;
}

RenderPass
Passes::example(PassKind kind) const
{
   const auto view = [&](const char *image) {
      const auto found = std::find_if(views_.begin(), views_.end(), [&](const PassView &v) {
         return v.image->name == image && !v.level && !v.layer;
      });
      return &*found;
   };
   RenderPass p = plain(0);
   if (kind == PASS_PLAIN)
      return p;
   p.area = {{0, 0}, {WIDTH, HEIGHT}};
   if (kind == PASS_MULTIVIEW) {
      p.view_mask = 5;
      p.color[0].view = view("bgra8");
      p.depth.view = view("d24s8");
      return p;
   }
   p.samples = 4;
   p.colors = 3;
   p.color[0].view = view("rgba16f x4");
   p.color[2].view = view("rgba8 x4");
   p.depth.view = p.stencil.view = view("d24s8 x4");
   return p;
}

PassKind
Passes::kind(const RenderPass &p) const
{
   const auto same = [](const PassAttachment &a, const PassAttachment &b) {
      return a.view && b.view ? a.view->image->format == b.view->image->format : !a.view && !b.view;
   };
   for (unsigned kind = 0; kind < PASS_KINDS; kind++) {
      const RenderPass e = example(PassKind(kind));
      bool fits = p.samples == e.samples && p.view_mask == e.view_mask && p.colors == e.colors &&
                  same(p.depth, e.depth) && same(p.stencil, e.stencil);
      for (unsigned i = 0; i < e.colors; i++)
         fits &= same(p.color[i], e.color[i]);
      if (fits)
         return PassKind(kind);
   }
   return PASS_OTHER;
}

std::vector<const PassView *>
Passes::candidates(bool color, uint32_t samples) const
{
   std::vector<const PassView *> found;
   for (const PassView &view : views_) {
      if ((view.image->aspects == VK_IMAGE_ASPECT_COLOR_BIT) == color && view.image->samples == samples)
         found.push_back(&view);
   }
   return found;
}

void
Passes::choose_operations(PassAttachment &a)
{
   static const VkAttachmentLoadOp load[8] = {
      VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_LOAD_OP_LOAD,
      VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_LOAD_OP_CLEAR,
      VK_ATTACHMENT_LOAD_OP_DONT_CARE,
   };
   static const VkAttachmentStoreOp store[8] = {
      VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_STORE_OP_STORE,
      VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_STORE_OP_STORE, VK_ATTACHMENT_STORE_OP_STORE,
      VK_ATTACHMENT_STORE_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_NONE,
   };
   a.load = load[pick(8)];
   a.store = store[pick(8)];
   if (a.view->image->aspects == VK_IMAGE_ASPECT_COLOR_BIT) {
      a.clear.color.float32[0] = pick(3) / 2.0f;
      a.clear.color.float32[3] = 1.0f;
   } else {
      a.clear.depthStencil.depth = pick(3) / 2.0f;
      a.clear.depthStencil.stencil = pick(3);
   }
}

/* Another image than the other attachments have */
void
Passes::choose_color(RenderPass &p, unsigned slot)
{
   PassAttachment &a = p.color[slot];
   a = {};
   if (!pick(5))
      return;
   std::vector<const PassView *> views = candidates(true, p.samples ? p.samples : 1);
   views.erase(std::remove_if(views.begin(), views.end(), [&](const PassView *v) {
      return std::any_of(p.color, p.color + p.colors, [&](const PassAttachment &o) {
         return o.view && o.view->image == v->image;
      });
   }), views.end());
   if (views.empty())
      return;
   a.view = views[pick(views.size())];
   choose_operations(a);
}

void
Passes::choose_colors(RenderPass &p, unsigned count)
{
   for (PassAttachment &a : p.color)
      a = {};
   p.colors = count;
   for (unsigned i = 0; i < count; i++)
      choose_color(p, i);
}

void
Passes::choose_depth(RenderPass &p)
{
   p.depth = p.stencil = {};
   if (!pick(3))
      return;
   const std::vector<const PassView *> views = candidates(false, p.samples ? p.samples : 1);
   PassAttachment a;
   a.view = views[pick(views.size())];
   const VkImageAspectFlags aspects = a.view->image->aspects;
   const bool both = aspects == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
   const unsigned use = both ? pick(4) : aspects == VK_IMAGE_ASPECT_DEPTH_BIT ? 0 : 1;
   if (use != 1) {
      choose_operations(a);
      p.depth = a;
   }
   if (use != 0) {
      choose_operations(a);
      p.stencil = a;
   }
}

const PassView *
Passes::resolve_target(const PassAttachment &from, uint32_t layers)
{
   std::vector<const PassView *> views = candidates(from.view->image->aspects == VK_IMAGE_ASPECT_COLOR_BIT, 1);
   views.erase(std::remove_if(views.begin(), views.end(), [&](const PassView *v) {
      return v->image->format != from.view->image->format || v->layers < layers || v->level ||
             v->image->width != from.view->image->width || v->image->pitch;
   }), views.end());
   return views.empty() ? nullptr : views[pick(views.size())];
}

/* Area, layers and resolves which suit the attachments */
void
Passes::fit(RenderPass &p, bool keep_area)
{
   uint32_t width = 1280, height = 720, layers = 6;
   p.samples = 0;
   const auto limit = [&](PassAttachment &a) {
      a.resolve = nullptr;
      if (!a.view)
         return;
      width = std::min(width, a.view->width());
      height = std::min(height, a.view->height());
      layers = std::min(layers, a.view->layers);
      p.samples = a.view->image->samples;
   };
   for (PassAttachment &a : p.color)
      limit(a);
   limit(p.depth);
   limit(p.stencil);

   if (p.layers > layers || !keep_area)
      p.layers = pick(3) ? 1 : 1 + pick(layers);
   if (!keep_area || p.area.offset.x + p.area.extent.width > width || p.area.offset.y + p.area.extent.height > height) {
      p.area = {{0, 0}, {width, height}};
      if (!pick(3)) {
         p.area.offset = {int32_t(pick(width)), int32_t(pick(height))};
         p.area.extent = {1 + pick(width - p.area.offset.x), 1 + pick(height - p.area.offset.y)};
      }
   }

   if (p.samples < 2)
      return;
   for (unsigned i = 0; i < p.colors; i++) {
      if (p.color[i].view && !pick(4))
         p.color[i].resolve = resolve_target(p.color[i], p.layers);
   }
   if (!pick(4)) {
      const PassView *view = nullptr;
      if (p.depth.view)
         view = resolve_target(p.depth, p.layers);
      else if (p.stencil.view)
         view = resolve_target(p.stencil, p.layers);
      if (p.depth.view)
         p.depth.resolve = view;
      if (p.stencil.view)
         p.stencil.resolve = view;
   }
   /* No two of them may end up in the same image. */
   for (unsigned i = 0; i < p.colors; i++) {
      for (unsigned j = 0; j < i; j++) {
         if (p.color[i].resolve && p.color[j].resolve && p.color[i].resolve->image == p.color[j].resolve->image)
            p.color[i].resolve = nullptr;
      }
   }
}

RenderPass
Passes::next()
{
   RenderPass p = last_;
   switch (pick(12)) {
   case 0: case 1:
      p = plain(pick(2));
      break;
   case 2: {
      p = example(PASS_SEVERAL);
      for (PassAttachment *a : {&p.color[0], &p.color[2], &p.depth, &p.stencil})
         choose_operations(*a);
      fit(p, false);
      break;
   }
   case 3: case 4: /* go on */
      for (unsigned i = 0; i < p.colors; i++) {
         if (p.color[i].view)
            choose_operations(p.color[i]);
      }
      if (p.depth.view)
         choose_operations(p.depth);
      if (p.stencil.view)
         choose_operations(p.stencil);
      break;
   case 5: /* other area or layers */
      fit(p, false);
      break;
   case 6:
      if (p.colors)
         choose_color(p, pick(p.colors));
      fit(p, true);
      break;
   case 7: /* one more or less, which keeps the others */
      if (p.colors && (p.colors == 8 || pick(2)))
         p.color[--p.colors] = {};
      else
         choose_color(p, p.colors++);
      fit(p, true);
      break;
   case 8:
      choose_depth(p);
      fit(p, true);
      break;
   default:
      p.samples = pick(3) ? 1 : 2u << pick(3);
      choose_colors(p, pick(8) ? pick(5) : pick(9));
      choose_depth(p);
      fit(p, false);
      break;
   }
   last_ = p;
   return p;
}

RenderPass
Passes::no_attachments()
{
   last_ = {};
   fit(last_, false);
   return last_;
}

RenderPass
Passes::multiview()
{
   const RenderPass p = example(PASS_MULTIVIEW);
   last_ = p;
   last_.view_mask = 0;
   return p;
}

void
Passes::begin(VkCommandBuffer cmd, const RenderPass &p, VkRenderingFlags flags) const
{
   const auto fill = [](const PassAttachment &a) {
      VkRenderingAttachmentInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
      if (!a.view)
         return info;
      info.imageView = a.view->handle;
      info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      info.loadOp = a.load;
      info.storeOp = a.store;
      info.clearValue = a.clear;
      if (a.resolve) {
         info.resolveMode = a.view->image->aspects == VK_IMAGE_ASPECT_COLOR_BIT ? VK_RESOLVE_MODE_AVERAGE_BIT
                                                                                : VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
         info.resolveImageView = a.resolve->handle;
         info.resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL;
      }
      return info;
   };
   VkRenderingAttachmentInfo color[8];
   for (unsigned i = 0; i < p.colors; i++)
      color[i] = fill(p.color[i]);
   const VkRenderingAttachmentInfo depth = fill(p.depth), stencil = fill(p.stencil);
   VkRenderingInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
   info.flags = flags;
   info.renderArea = p.area;
   info.layerCount = p.view_mask ? 0 : p.layers;
   info.viewMask = p.view_mask;
   info.colorAttachmentCount = p.colors;
   info.pColorAttachments = color;
   /* Both ways to say that there is none */
   info.pDepthAttachment = p.depth.view || (p.area.extent.width & 1) ? &depth : nullptr;
   info.pStencilAttachment = p.stencil.view || (p.area.extent.height & 1) ? &stencil : nullptr;
   vk_.CmdBeginRendering(cmd, &info);
}

void
Passes::begin_secondary(VkCommandBuffer cmd, const RenderPass &p, uint32_t samples) const
{
   VkFormat formats[8];
   for (unsigned i = 0; i < p.colors; i++)
      formats[i] = p.color[i].view ? p.color[i].view->image->format : VK_FORMAT_UNDEFINED;
   VkCommandBufferInheritanceRenderingInfo rendering = {};
   rendering.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO;
   rendering.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
   rendering.viewMask = p.view_mask;
   rendering.colorAttachmentCount = p.colors;
   rendering.pColorAttachmentFormats = formats;
   rendering.depthAttachmentFormat = p.depth.view ? p.depth.view->image->format : VK_FORMAT_UNDEFINED;
   rendering.stencilAttachmentFormat = p.stencil.view ? p.stencil.view->image->format : VK_FORMAT_UNDEFINED;
   rendering.rasterizationSamples = VkSampleCountFlagBits(samples);
   VkCommandBufferInheritanceInfo inheritance = {};
   inheritance.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
   inheritance.pNext = &rendering;
   VkCommandBufferBeginInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
   info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT;
   info.pInheritanceInfo = &inheritance;
   NVK_HOST_VK(vk_.BeginCommandBuffer(cmd, &info));
}

/* Can the hardware render to the attachments as they are? */
bool
Passes::linear(const RenderPass &p) const
{
   return !p.depth.view && !p.stencil.view && std::all_of(p.color, p.color + p.colors, [](const PassAttachment &a) {
      return !a.view || (a.view->image->pitch && a.view->image->pitch % 128 == 0);
   });
}

std::string
Passes::check_address(const PassView &view, bool zeta, bool shadow, uint64_t address)
{
   const PassImage &image = *view.image;
   const bool inside = address >= image.address && address < image.address + image.size;
   if (inside == shadow)
      return describe("%s is rendered to at %" PRIx64 ", which is %s the image", image.name.c_str(), address,
                      inside ? "inside" : "outside of");
   /* The layer of a depth target has a register of its own. */
   const std::pair<const PassImage *, uint32_t> part = {
      &image, uint32_t(shadow) << 31 | view.level << 16 | (zeta ? 0 : view.layer)};
   const auto known = addresses_.emplace(part, address).first;
   const auto owner = parts_.emplace(address, part).first;
   if (known->second != address || owner->second != part)
      return describe("%s level %u layer %u is rendered to at %" PRIx64 ", which is something else",
                      image.name.c_str(), view.level, view.layer, address);
   return "";
}

std::string
Passes::check(const StreamModel &m, const RenderPass &p, uint32_t samples)
{
   static const uint32_t samples_y[9] = {0, 1, 1, 0, 2, 0, 0, 0, 2};
   if (m.reg3d(NVB197_SET_SURFACE_CLIP_HORIZONTAL) != (p.area.extent.width << 16 | p.area.offset.x) ||
       m.reg3d(NVB197_SET_SURFACE_CLIP_VERTICAL) != (p.area.extent.height << 16 | p.area.offset.y))
      return describe("surface clip %x %x does not fit the render area", m.reg3d(NVB197_SET_SURFACE_CLIP_HORIZONTAL),
                      m.reg3d(NVB197_SET_SURFACE_CLIP_VERTICAL));

   const uint32_t layers = p.view_mask ? 32 - __builtin_clz(p.view_mask) : p.layers;
   const bool pitch = linear(p);
   for (unsigned i = 0; i < 8; i++) {
      const PassView *v = i < p.colors ? p.color[i].view : nullptr;
      const bool on = m.reg3d(NVB197_SET_COLOR_TARGET_FORMAT(i)) != NVB197_SET_COLOR_TARGET_FORMAT_V_DISABLED;
      if (on != (v != nullptr))
         return describe("color target %u is %s", i, on ? "still on" : "off");
      if (!v)
         continue;
      const uint32_t memory = m.reg3d(NVB197_SET_COLOR_TARGET_MEMORY(i));
      const bool is_pitch = NVVAL_GET(memory, NVB197, SET_COLOR_TARGET_MEMORY, LAYOUT) ==
                            NVB197_SET_COLOR_TARGET_MEMORY_LAYOUT_PITCH;
      if (is_pitch != pitch || (pitch && m.reg3d(NVB197_SET_COLOR_TARGET_WIDTH(i)) != v->image->pitch))
         return describe("color target %u, %s, has the wrong layout", i, v->image->name.c_str());
      if (m.reg3d(NVB197_SET_COLOR_TARGET_HEIGHT(i)) != v->height() * samples_y[v->image->samples] ||
          NVVAL_GET(m.reg3d(NVB197_SET_COLOR_TARGET_THIRD_DIMENSION(i)), NVB197, SET_COLOR_TARGET_THIRD_DIMENSION, V) !=
             layers)
         return describe("color target %u, %s, has height %u and %u layers", i, v->image->name.c_str(),
                         m.reg3d(NVB197_SET_COLOR_TARGET_HEIGHT(i)), m.reg3d(NVB197_SET_COLOR_TARGET_THIRD_DIMENSION(i)));
      const std::string wrong = check_address(*v, false, v->image->pitch && !pitch,
                                              m.address3d(NVB197_SET_COLOR_TARGET_A(i)));
      if (!wrong.empty())
         return describe("color target %u: %s", i, wrong.c_str());
   }

   const PassView *zeta = p.depth.view ? p.depth.view : p.stencil.view;
   if ((m.reg3d(NVB197_SET_ZT_SELECT) != 0) != (zeta != nullptr))
      return describe("depth target is %s", zeta ? "off" : "still on");
   if (zeta) {
      if (m.reg3d(NVB197_SET_ZT_SIZE_B) != zeta->height() * samples_y[zeta->image->samples] ||
          m.reg3d(NVB197_SET_ZT_LAYER) != zeta->layer ||
          NVVAL_GET(m.reg3d(NVB197_SET_ZT_SIZE_C), NVB197, SET_ZT_SIZE_C, THIRD_DIMENSION) != zeta->layer + layers)
         return describe("depth target %s has height %u, layer %u of %u", zeta->image->name.c_str(),
                         m.reg3d(NVB197_SET_ZT_SIZE_B), m.reg3d(NVB197_SET_ZT_LAYER), m.reg3d(NVB197_SET_ZT_SIZE_C));
      const std::string wrong = check_address(*zeta, true, false, m.address3d(NVB197_SET_ZT_A));
      if (!wrong.empty())
         return "depth target: " + wrong;
   }
   if (!p.depth.view && (m.reg3d(NVB197_SET_DEPTH_TEST) || m.reg3d(NVB197_SET_DEPTH_WRITE)))
      return "depth test or writes are on without a depth attachment";
   if (!p.stencil.view && m.reg3d(NVB197_SET_STENCIL_TEST))
      return "stencil test is on without a stencil attachment";

   static const uint32_t modes[9][2] = {
      {}, {NVB197_SET_ANTI_ALIAS_SAMPLES_MODE_1X1, NVB197_SET_ANTI_ALIAS_SAMPLES_MODE_1X1},
      {NVB197_SET_ANTI_ALIAS_SAMPLES_MODE_2X1, NVB197_SET_ANTI_ALIAS_SAMPLES_MODE_2X1_D3D}, {},
      {NVB197_SET_ANTI_ALIAS_SAMPLES_MODE_2X2, NVB197_SET_ANTI_ALIAS_SAMPLES_MODE_2X2}, {}, {}, {},
      {NVB197_SET_ANTI_ALIAS_SAMPLES_MODE_4X2, NVB197_SET_ANTI_ALIAS_SAMPLES_MODE_4X2_D3D},
   };
   const uint32_t mode = m.reg3d(NVB197_SET_ANTI_ALIAS);
   if (mode != modes[samples][0] && mode != modes[samples][1])
      return describe("sample layout %x instead of the one for %u samples", mode, samples);
   return "";
}
