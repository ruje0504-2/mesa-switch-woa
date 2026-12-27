/* SPDX-License-Identifier: MIT
 *
 * Render passes of all kinds for the stream check: attachments of different
 * formats, sizes, layers and sample counts, with holes, linear ones, areas,
 * load and store operations and resolves.  Knows what the hardware has to be
 * set up for in each of them.
 */
#ifndef NVK_PASSES_H
#define NVK_PASSES_H

#include "stream_model.h"

#include <algorithm>
#include <deque>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

extern "C" {
#include "nvk_scene.h"
}

struct PassImage {
   VkImage handle = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE; /* NULL if the scene owns it */
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   uint32_t width = 0, height = 0, depth = 1, levels = 1, layers = 1, samples = 1;
   uint32_t pitch = 0; /* of a linear image */
   uint64_t address = 0, size = 0;
   std::string name;
};

struct PassView {
   const PassImage *image = nullptr;
   VkImageView handle = VK_NULL_HANDLE;
   uint32_t level = 0, layer = 0, layers = 1;

   uint32_t width() const { return std::max(image->width >> level, 1u); }
   uint32_t height() const { return std::max(image->height >> level, 1u); }
};

struct PassAttachment {
   const PassView *view = nullptr, *resolve = nullptr;
   VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_LOAD;
   VkAttachmentStoreOp store = VK_ATTACHMENT_STORE_OP_STORE;
   VkClearValue clear = {};
};

/* Kinds of passes for which there are pipelines */
enum PassKind {
   PASS_PLAIN,     /* one color and a depth attachment, like in the scene */
   PASS_SEVERAL,   /* color attachments with a hole, stencil, four samples */
   PASS_MULTIVIEW, /* views 0 and 2 */
   PASS_KINDS,
   PASS_OTHER = PASS_KINDS,
};

struct RenderPass {
   VkRect2D area = {};
   uint32_t layers = 1, view_mask = 0;
   uint32_t samples = 0; /* 0 if there is nothing to go by */
   uint32_t colors = 0;
   PassAttachment color[8], depth, stencil;

   unsigned resolves() const; /* at least this many draws of the driver */
   std::string text() const;
};

class Passes {
public:
   Passes(scene *s, std::mt19937 &rng);
   ~Passes();

   PassKind kind(const RenderPass &pass) const;
   RenderPass example(PassKind kind) const;
   /* Any kind, but often one which has a lot in common with the last one. */
   RenderPass next();
   void restart() { last_ = plain(0); }
   RenderPass no_attachments();
   RenderPass multiview();

   void begin(VkCommandBuffer cmd, const RenderPass &pass, VkRenderingFlags flags = 0) const;
   /* A secondary command buffer which continues the pass */
   void begin_secondary(VkCommandBuffer cmd, const RenderPass &pass, uint32_t samples) const;

   /* What the hardware is not set up for, or an empty string. The number of
    * samples is up to the draw if the pass has no attachments. */
   std::string check(const StreamModel &model, const RenderPass &pass, uint32_t samples);

   const std::deque<PassImage> &images() const { return images_; }

private:
   unsigned pick(unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng_); }
   PassImage &add(const char *name, VkFormat format, uint32_t width, uint32_t height, uint32_t levels,
                  uint32_t layers, uint32_t samples, uint32_t depth = 1, uint32_t pitch = 0);
   void adopt(const nvk_host_image &image, const char *name);
   void add_view(const PassImage &image, uint32_t level, uint32_t layer, uint32_t layers);
   std::vector<const PassView *> candidates(bool color, uint32_t samples) const;
   const PassView *resolve_target(const PassAttachment &from, uint32_t layers);
   RenderPass plain(unsigned target) const;
   void choose_operations(PassAttachment &a);
   void choose_colors(RenderPass &p, unsigned count);
   void choose_color(RenderPass &p, unsigned slot);
   void choose_depth(RenderPass &p);
   void fit(RenderPass &p, bool keep_area);
   bool linear(const RenderPass &p) const;
   std::string check_address(const PassView &view, bool zeta, bool shadow, uint64_t address);

   scene *s_;
   nvk_host &vk_;
   std::mt19937 &rng_;
   std::deque<PassImage> images_;
   std::deque<PassView> views_;
   RenderPass last_;
   /* Every part of an image has one address, and nothing else has it. */
   std::map<std::pair<const PassImage *, uint32_t>, uint64_t> addresses_;
   std::map<uint64_t, std::pair<const PassImage *, uint32_t>> parts_;
};

#endif
