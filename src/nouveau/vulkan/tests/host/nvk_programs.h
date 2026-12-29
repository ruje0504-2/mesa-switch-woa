/* SPDX-License-Identifier: MIT
 *
 * Shaders, pipelines and dynamic state of all kinds for the stream check.
 * Shaders differ in what the hardware has to be set up for, and pipelines in
 * which state they have, how much of it they leave dynamic and whether they
 * were linked from libraries.
 */
#ifndef NVK_PROGRAMS_H
#define NVK_PROGRAMS_H

#include "nvk_passes.h"

#include <array>
#include <bitset>

extern "C" {
#include "nvk_probe.h"
}

/* In the order of the hardware's shader types, which start at 1 */
enum { STAGE_VERTEX, STAGE_CONTROL, STAGE_EVALUATION, STAGE_GEOMETRY, STAGE_FRAGMENT, STAGES };

extern const VkShaderStageFlagBits stage_bits[STAGES];

/* What sources do, apart from reading uniform buffers in set 0 */
enum {
   READS_TEXTURES = 1, /* set 1 */
   READS_PUSH = 2,     /* the first four words */
   READS_ARRAY = 4,    /* set 2, as the next one */
   READS_IMAGE = 8,
   SETS_LAYER = 16,
   READS_LATE_PUSH = 32, /* words 8 to 11 */
   WRITES_XFB = 64,
};

struct StageShader {
   std::string name;
   unsigned stage = STAGE_VERTEX;
   VkShaderEXT object = VK_NULL_HANDLE; /* NULL if only a pipeline has it */
   nvk_probe_shader probe = {};
   uint32_t ubos = 0; /* bindings of set 0 which the source reads */
   unsigned flags = 0;
};

/* NULL for stages which are not used */
using StageShaders = std::array<const StageShader *, STAGES>;

/* What a pipeline can have static, or a command buffer can set */
#define GRAPHICS_STATES(X)                                                    \
   X(VIEWPORT_WITH_COUNT)                                                     \
   X(SCISSOR_WITH_COUNT)                                                      \
   X(VIEWPORT)                                                                \
   X(SCISSOR)                                                                 \
   X(DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT)                                      \
   X(VERTEX_INPUT_EXT)                                                        \
   X(VERTEX_INPUT_BINDING_STRIDE)                                             \
   X(PRIMITIVE_TOPOLOGY)                                                      \
   X(PRIMITIVE_RESTART_ENABLE)                                                \
   X(PATCH_CONTROL_POINTS_EXT)                                                \
   X(TESSELLATION_DOMAIN_ORIGIN_EXT)                                          \
   X(RASTERIZER_DISCARD_ENABLE)                                               \
   X(CULL_MODE)                                                               \
   X(FRONT_FACE)                                                              \
   X(POLYGON_MODE_EXT)                                                        \
   X(DEPTH_BIAS_ENABLE)                                                       \
   X(DEPTH_BIAS)                                                              \
   X(DEPTH_CLAMP_ENABLE_EXT)                                                  \
   X(DEPTH_CLIP_ENABLE_EXT)                                                   \
   X(PROVOKING_VERTEX_MODE_EXT)                                               \
   X(LINE_WIDTH)                                                              \
   X(LINE_RASTERIZATION_MODE_EXT)                                             \
   X(LINE_STIPPLE_ENABLE_EXT)                                                 \
   X(LINE_STIPPLE_EXT)                                                        \
   X(RASTERIZATION_STREAM_EXT)                                                \
   X(CONSERVATIVE_RASTERIZATION_MODE_EXT)                                     \
   X(RASTERIZATION_SAMPLES_EXT)                                               \
   X(SAMPLE_MASK_EXT)                                                         \
   X(ALPHA_TO_COVERAGE_ENABLE_EXT)                                            \
   X(ALPHA_TO_ONE_ENABLE_EXT)                                                 \
   X(SAMPLE_LOCATIONS_ENABLE_EXT)                                             \
   X(SAMPLE_LOCATIONS_EXT)                                                    \
   X(DEPTH_TEST_ENABLE)                                                       \
   X(DEPTH_WRITE_ENABLE)                                                      \
   X(DEPTH_COMPARE_OP)                                                        \
   X(DEPTH_BOUNDS_TEST_ENABLE)                                                \
   X(DEPTH_BOUNDS)                                                            \
   X(STENCIL_TEST_ENABLE)                                                     \
   X(STENCIL_OP)                                                              \
   X(STENCIL_COMPARE_MASK)                                                    \
   X(STENCIL_WRITE_MASK)                                                      \
   X(STENCIL_REFERENCE)                                                       \
   X(LOGIC_OP_ENABLE_EXT)                                                     \
   X(LOGIC_OP_EXT)                                                            \
   X(COLOR_BLEND_ENABLE_EXT)                                                  \
   X(COLOR_BLEND_EQUATION_EXT)                                                \
   X(COLOR_WRITE_MASK_EXT)                                                    \
   X(COLOR_WRITE_ENABLE_EXT)                                                  \
   X(BLEND_CONSTANTS)

enum {
#define X(name) STATE_##name,
   GRAPHICS_STATES(X)
#undef X
   STATE_COUNT
};
using StateSet = std::bitset<STATE_COUNT>;

struct GraphicsState {
   uint32_t viewport_count;
   VkViewport viewports[3];
   VkRect2D scissors[3];
   VkBool32 negative_one_to_one;

   VkVertexInputBindingDescription2EXT binding;
   VkVertexInputAttributeDescription2EXT attributes[2];
   uint32_t attribute_count;
   unsigned topology; /* one of those which the shaders can take */
   VkBool32 restart;
   uint32_t patch_points;
   VkTessellationDomainOrigin origin;

   VkBool32 discard, depth_bias, depth_clamp, depth_clip, stipple;
   VkCullModeFlags cull;
   VkFrontFace front_face;
   VkPolygonMode polygon;
   float bias, bias_clamp, bias_slope, line_width;
   VkProvokingVertexModeEXT provoking;
   VkLineRasterizationModeEXT line_mode;
   uint32_t stipple_factor;
   uint16_t stipple_pattern;
   VkConservativeRasterizationModeEXT conservative;

   VkSampleMask sample_mask;
   VkBool32 alpha_to_coverage, alpha_to_one, custom_locations, sample_shading;
   float min_sample_shading;
   VkSampleLocationEXT locations[8];

   VkBool32 depth_test, depth_write, bounds_test, stencil_test;
   VkCompareOp depth_compare;
   float bounds[2];
   VkStencilOpState front, back;

   VkBool32 logic_enable;
   VkLogicOp logic;
   VkPipelineColorBlendAttachmentState blend[8];
   VkBool32 color_write[8];
   float constants[4];

   bool plain; /* the pipeline does not mention what is optional */
};

VkPrimitiveTopology topology_for(const StageShaders &stages, unsigned choice);

struct Pipeline {
   std::string name;
   VkPipeline handle = VK_NULL_HANDLE;
   PassKind kind = PASS_PLAIN;
   StageShaders stages = {};
   StateSet dynamic;
   GraphicsState state = {}; /* what is not dynamic */
};

/* The scene's two sets come with a third one which only some shaders read.  It
 * has an array of uniform buffers with an index unknown to the compiler, and a
 * texture.  They are push descriptors if set 0 is an ordinary set, and have
 * dynamic offsets if set 0 has them. */
enum { EXTRA_SET = 2, EXTRA_UBOS = 2, EXTRA_SETS = 4, LAYOUT_SETS = 3 };

struct ProgramLayout {
   VkDescriptorSetLayout sets[LAYOUT_SETS]; /* the scene owns the first two */
   VkPipelineLayout pipeline;
   VkPipelineLayout partial[1 << LAYOUT_SETS]; /* with some of the sets, for pipeline libraries */
};

constexpr VkShaderStageFlags push_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

class Programs {
public:
   Programs(scene *s, const char *spirv_dir, const Passes &passes);
   ~Programs();

   const ProgramLayout &layout(scene_ubo_mode mode) const { return layouts_[mode]; }

   /* Choose among those for a mode.  The shader is an object. */
   const StageShader *shader(scene_ubo_mode mode, unsigned stage, std::mt19937 &rng) const;
   const Pipeline *pipeline(scene_ubo_mode mode, PassKind kind, std::mt19937 &rng) const;

   const std::deque<StageShader> &shaders() const { return shaders_; }

private:
   struct Source;
   static const Source sources[];

   void create_layouts(scene_ubo_mode mode);
   void create_objects(scene_ubo_mode mode);
   void create_pipeline(scene_ubo_mode mode, PassKind kind, std::mt19937 &rng, const char *linked_fragments = nullptr);
   VkPipeline create(const Pipeline &p, scene_ubo_mode mode, const VkShaderModule modules[STAGES],
                     const unsigned library_sets[2]);
   VkShaderModule load(const std::string &name, std::vector<uint32_t> &code);
   std::string file(const Source &source, scene_ubo_mode mode) const;

   scene *s_;
   nvk_host &vk_;
   const Passes &passes_;
   std::string directory_;
   std::map<std::string, std::pair<VkShaderModule, std::vector<uint32_t>>> modules_;
   ProgramLayout layouts_[SCENE_UBO_MODES] = {};
   std::deque<StageShader> shaders_;
   std::vector<const StageShader *> objects_[SCENE_UBO_MODES][STAGES];
   std::deque<Pipeline> pipelines_[SCENE_UBO_MODES][PASS_KINDS];
};

/* Sets the dynamic state of a command buffer like an application has to: all
 * of what the pipeline leaves open, or everything for shader objects, but
 * nothing that is static in the bound pipeline.  A state is lost once a
 * pipeline was bound which has it static. */
class StateCommands {
public:
   /* The scene need not exist before begin(). */
   StateCommands(scene *s, std::mt19937 &rng) : s_(s), rng_(rng) {}

   void begin(VkCommandBuffer cmd);
   /* To be called after binding a pipeline or, without one, shader objects */
   void bound(const Pipeline *pipeline, const StageShaders &stages);
   /* Sets something again, often to what it was */
   void change();
   /* These bytes of the geometry buffer, or sometimes none */
   void vertex_buffer(uint64_t offset, uint64_t size);
   /* The render pass needs this number of samples.  Says whether the command
    * buffer still has to set it, and can wait with that until the draw. */
   bool need_samples(uint32_t samples);
   void set_samples();
   void match_lines();
   /* What the command buffer has set last, 0 if there is nothing */
   uint32_t samples() const { return known_[STATE_RASTERIZATION_SAMPLES_EXT] ? samples_ : 0; }
   /* Shader objects leave some state alone, which pipelines would set. */
   bool avoid_pipelines() const { return unused_.any(); }

   uint64_t vb = 0, vb_size = 0; /* both 0 for a null buffer */
   uint32_t vb_stride = 0; /* wherever it comes from */
   unsigned object_stages = 0; /* bound as shader objects since begin() */

private:
   unsigned pick(unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng_); }
   bool dynamic(unsigned state) const
   {
      return pipeline_ ? pipeline_->dynamic[state] : !unused_[state];
   }
   void set(unsigned state, const GraphicsState &from);
   void match_counts();

   scene *s_;
   const nvk_host *vk_ = nullptr;
   std::mt19937 &rng_;
   VkCommandBuffer cmd_ = VK_NULL_HANDLE;
   GraphicsState palette_[3];
   uint64_t vb_offset_ = 0, vb_bytes_ = 0; /* asked for last */
   bool null_stride_ = false; /* A null buffer has replaced it. */
   StateSet known_;
   /* What an application with shader objects does not set, because it has not
    * enabled the feature.  That has a default then, or keeps what pipelines
    * have set. */
   StateSet unused_;
   const Pipeline *pipeline_ = nullptr;
   StageShaders stages_ = {};
   VkPrimitiveTopology topology_ = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; /* set by a command, as the others here */
   VkPolygonMode polygon_ = VK_POLYGON_MODE_FILL;
   VkLineRasterizationModeEXT line_mode_ = VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT;
   bool alpha_to_coverage_ = false, alpha_to_one_ = false;
   uint32_t viewports_ = 0, scissors_ = 0, samples_ = 0;
   /* These depend on the number of samples: for how many they were set last */
   enum { SAMPLE_STATES = 4 };
   static constexpr unsigned sample_states[SAMPLE_STATES] = {
      STATE_RASTERIZATION_SAMPLES_EXT, STATE_SAMPLE_MASK_EXT, STATE_SAMPLE_LOCATIONS_ENABLE_EXT,
      STATE_SAMPLE_LOCATIONS_EXT,
   };
   uint32_t set_for_samples_[SAMPLE_STATES] = {};
   uint32_t needed_samples_ = 1;
};

#endif
