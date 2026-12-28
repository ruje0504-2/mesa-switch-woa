/* SPDX-License-Identifier: MIT
 *
 * Compute shaders and the state of a command buffer they run with, for the
 * stream check: they differ in which push constants, sizes and descriptors
 * they read, and what has changed since the last dispatch is random.
 */
#ifndef NVK_DISPATCHES_H
#define NVK_DISPATCHES_H

#include "stream_bindings.h"

#include <random>

extern "C" {
#include "nvk_scene.h"
}

struct BufferPart {
   uint64_t address = 0;
   uint32_t size = 0;
};

/* Pieces of dispatch.comp */
enum ComputeReads : uint32_t {
   CS_PUSH_FIRST = 1 << 0, /* words 0 and 3 */
   CS_PUSH_LAST = 1 << 1,  /* words 29 and 30 */
   CS_PUSH_ANY = 1 << 2,
   CS_COUNT = 1 << 3,
   CS_GROUP = 1 << 4,
   CS_PARAMS = 1 << 5,
   CS_MOVING = 1 << 6,     /* with dynamic offsets */
   CS_PUSHED = 1 << 7,     /* push descriptors */
   CS_SEVERAL = 1 << 8,
   CS_DATA = 1 << 9,
   CS_CROWD = 1 << 10,     /* so many buffers that the sets have no slot */
   CS_PUSHED_FIRST = 1 << 11, /* with CS_PUSHED: there is no other set, so this one is where the driver puts its own */
};

enum { CROWD = 7 };

struct ComputeShader {
   const char *name;
   uint32_t reads;
   uint32_t shared; /* bytes of memory for each workgroup */
   uint32_t invocations; /* in one */
   VkPipelineLayout layout;
   VkPipeline pipeline;
   nvk_probe_shader probe;
};

struct ComputeState {
   const ComputeShader *shader = nullptr;
   uint32_t push[32] = {}, pushed = 0; /* a bit for each word which has a value */
   VkPipelineLayout layout = VK_NULL_HANDLE; /* of the sets */
   bool sets[3] = {};                  /* are they bound? */
   uint32_t descriptors = 0;           /* a bit for each of those pushed */
   BufferPart params, data, moving, moving_data, crowd[CROWD], pushed_params, pushed_data, several[2];
   uint32_t image = 0;                 /* the word of its descriptor */
};

struct ExpectedDispatch {
   ComputeState state;
   uint32_t groups[3] = {}, base[3] = {};
   bool indirect = false;
};

class Dispatches {
public:
   Dispatches(scene *s, const char *spirv_dir, std::mt19937 &rng);
   ~Dispatches();

   /* Nothing uses the descriptor sets or arguments anymore. */
   void restart();
   /* This command buffer knows nothing yet. */
   void begin(VkCommandBuffer cmd);
   /* Somebody else took the shader away. */
   void unbind() { now_.shader = nullptr; }
   void change();
   ExpectedDispatch dispatch(bool require_nonzero_direct = false);
   /* Has the dispatches between these calls counted. */
   void begin_query();
   void end_query();
   /* After a submission.  Returns what is wrong, or an empty string. */
   std::string check_queries() const;

   /* What the hardware would do differently, or an empty string */
   std::string check(const ExpectedDispatch &want, const uint32_t *qmd, StreamBindings &bindings) const;

   const std::vector<ComputeShader> &shaders() const { return shaders_; }
   const nvk_host_buffer &arguments() const { return arguments_; }
   uint64_t direct = 0, indirect = 0, queries = 0, availability_only = 0;

private:
   enum { SETS = 6, QUERIES = 256 };
   struct Set {
      VkDescriptorSet handle = VK_NULL_HANDLE;
      BufferPart params, data, crowd[CROWD];
      uint32_t moving = 0, moving_data = 0; /* offsets */
      bool moving_null = false;
   };

   unsigned pick(unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng_); }
   VkDescriptorBufferInfo uniform(BufferPart &part, unsigned min_bytes = 48);
   VkDescriptorBufferInfo storage(BufferPart &part);
   void write(Set &set, bool all);
   void bind_shader(const ComputeShader &shader);
   void use_layout(VkPipelineLayout layout);
   void push(unsigned first, unsigned count);
   void bind_set();
   void bind_several();
   void push_descriptors(unsigned which);

   scene *s_;
   nvk_host &vk_;
   std::mt19937 &rng_;
   VkCommandBuffer cmd_ = VK_NULL_HANDLE;
   std::vector<ComputeShader> shaders_;
   VkDescriptorSetLayout layouts_[3];
   /* All sets, one which leaves out the pushed one, and one with only that.
    * Shaders with the second do not know how many dynamic buffers come before
    * those of the last set. */
   VkPipelineLayout layout_, partial_layout_, pushed_layout_;
   VkDescriptorPool pool_;
   Set sets_[SETS];
   VkDescriptorSet several_;
   uint32_t several_offsets_[2];
   VkImage images_[2];
   VkDeviceMemory image_memory_[2];
   VkImageView views_[2];
   nvk_host_buffer arguments_;
   uint32_t next_arguments_ = 0;
   VkQueryPool query_pool_;
   /* Before Turing the macro for indirect dispatches multiplies into registers which it has not cleared
    * (mme_fermi_umul_32x64_64_to_free_srcs), so what it counts depends on what ran before. The kernel driver
    * compares the macros word for word, so only both can correct this together. */
   static constexpr uint64_t UNKNOWN = ~0ull;
   std::vector<uint64_t> invocations_; /* by query */
   bool counting_ = false;
   ComputeState now_;
};

#endif
