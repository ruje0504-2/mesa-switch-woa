/* SPDX-License-Identifier: MIT
 *
 * The pipelines which the driver makes for itself to copy, blit and resolve,
 * and what their shaders would read at a dispatch or draw.
 */
#ifndef NVK_INTERNAL_H
#define NVK_INTERNAL_H

#include "stream_bindings.h"

#include <deque>
#include <map>

extern "C" {
#include "nvk_host.h"
}
#include "nvk_watch.h"

/* Returns the name and offset of an address in something the application made,
 * otherwise an empty string. */
using AddressName = std::function<std::string(uint64_t address)>;

struct InternalShader {
   VkShaderStageFlagBits stage;
   nvk_probe_shader probe;
   std::set<uint32_t> root_reads; /* offsets of words */
};

struct InternalPipeline {
   std::string name;
   bool graphics = false;
   std::map<uint32_t, nvk_probe_binding> bindings; /* of set 0, which it uses */
   std::vector<InternalShader> shaders;
};

class InternalPipelines {
public:
   explicit InternalPipelines(nvk_host &vk);
   ~InternalPipelines();

   /* The one of a dispatch, or NULL if it is one of the application's. */
   const InternalPipeline *compute(uint32_t program);
   /* The one of a draw */
   const InternalPipeline *graphics(const StreamModel &model) const;

   /* All push constants its shaders read, the images and buffers in their
    * descriptors and where a draw gets its vertices, for the log. */
   std::string inputs(const InternalPipeline &pipeline, const StreamModel &model, StreamBindings &bindings,
                      const AddressName &name);

   std::string error; /* a shader which reads what nobody has written */

private:
   void add(const nvk_watch_pipeline &pipeline);
   std::string descriptor(VkDescriptorType type, const uint32_t *words, const StreamModel &model, bool graphics,
                          const AddressName &name);

   nvk_host &vk_;
   VkCommandPool pool_;
   std::deque<InternalPipeline> pipelines_;
   InternalPipeline query_copy_;
};

/* The description of a dispatch, but for its size, program and addresses.  Its
 * constant buffers are up to the compiler. */
std::string describe_qmd(const uint32_t *qmd, const AddressName &name);

#endif
