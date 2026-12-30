/* SPDX-License-Identifier: MIT
 *
 * Random transfers outside of render passes for the stream check.  Follows the
 * contents of the buffers they go to, for which it has to know what the
 * driver's own shaders do.  Contents of images are not followed.
 */
#ifndef NVK_TRANSFERS_H
#define NVK_TRANSFERS_H

#include "nvk_passes.h"

#include <functional>
#include <map>

class Transfers {
public:
   Transfers(scene *s, const Passes &passes, std::mt19937 &rng);
   ~Transfers();

   /* Nothing of what has been recorded will be submitted again. */
   void restart();
   /* Returns what it has recorded. */
   std::string record(VkCommandBuffer cmd);

   /* Does what a dispatch of the driver would do to buffers.  Returns what is
    * wrong with it, or an empty string. */
   std::string run(const std::string &shader, const uint32_t *push, const uint32_t groups[3]);
   /* Everything recorded has been submitted once more. */
   std::string check();

   const std::deque<PassImage> &images() const { return images_; }
   enum { BUFFERS = 2, ODD = BUFFERS }; /* and one which does not end with a word */
   const nvk_host_buffer &buffer(unsigned i) const { return buffers_[i]; }
   VkQueryPool queries() const { return queries_; }
   /* Graphics pipelines of the driver may have run. */
   bool draws = false;
   unsigned resolves = 0;
   uint64_t recorded = 0;

private:
   unsigned pick(unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng_); }
   const PassImage &any_image(const std::function<bool(const PassImage &)> &fits);
   void add(const char *name, VkImageType type, VkFormat format, VkExtent3D extent, uint32_t levels, uint32_t layers);
   std::string copy_buffer();
   std::string fill_buffer();
   std::string update_buffer();
   std::string copy_buffer_image(bool to_image);
   std::string copy_image();
   std::string blit_image();
   std::string resolve_image();
   std::string clear_image();
   std::string copy_queries();

   nvk_host &vk_;
   std::mt19937 &rng_;
   VkCommandBuffer cmd_ = VK_NULL_HANDLE;
   std::deque<PassImage> images_;          /* which no pass uses */
   std::vector<const PassImage *> all_;    /* those of the passes as well */
   nvk_host_buffer buffers_[BUFFERS + 1];
   std::vector<uint8_t> contents_[BUFFERS + 1]; /* what the buffers should hold */
   std::vector<std::function<void()>> effects_; /* on contents_, in their order */
   std::map<std::string, uint32_t> chunks_; /* bytes one invocation of each copy shader moves */
   VkQueryPool queries_;
};

#endif
