/* SPDX-License-Identifier: MIT */
#include "nvk_programs.h"

#include <cstring>
#include <fstream>
#include <iterator>

const VkShaderStageFlagBits stage_bits[STAGES] = {
   VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT,
   VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
};

namespace {

/* What can follow each of them */
constexpr VkShaderStageFlags next_stages[STAGES] = {
   VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
   VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, VK_SHADER_STAGE_GEOMETRY_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
   VK_SHADER_STAGE_FRAGMENT_BIT, 0,
};

constexpr VkDynamicState dynamic_states[STATE_COUNT] = {
#define X(name) VK_DYNAMIC_STATE_##name,
   GRAPHICS_STATES(X)
#undef X
};

template <typename T> T *
chain(T &s, VkStructureType type, const void *&next)
{
   s.sType = type;
   s.pNext = next;
   next = &s;
   return &s;
}

GraphicsState
random_state(std::mt19937 &rng)
{
   const auto pick = [&](unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng); };
   GraphicsState s = {};
   s.viewport_count = pick(3) ? 1 : 1 + pick(3);
   for (unsigned i = 0; i < 3; i++) {
      s.viewports[i] = pick(2) ? VkViewport{float(pick(3)), 720, 1280, -720, 0, pick(2) ? 1.0f : 0.5f}
                               : VkViewport{0, float(pick(2)), 640, 368, pick(2) ? 0.0f : 0.25f, 1};
      s.scissors[i] = {{int32_t(pick(3)), 0}, {640u + pick(2) * 640u, 720}};
   }
   s.negative_one_to_one = !pick(4);

   s.binding.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT;
   s.binding.stride = pick(4) ? 32 : 48;
   s.binding.inputRate = pick(6) ? VK_VERTEX_INPUT_RATE_VERTEX : VK_VERTEX_INPUT_RATE_INSTANCE;
   s.binding.divisor = s.binding.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE ? pick(3) : 1;
   for (unsigned i = 0; i < 2; i++) {
      s.attributes[i].sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT;
      s.attributes[i].location = i;
      s.attributes[i].format = pick(3) ? VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R16G16B16A16_SNORM;
      s.attributes[i].offset = i * 16 + !pick(3) * 4;
   }
   s.attribute_count = pick(4) ? 2 : 1;
   s.topology = pick(3) ? 0 : pick(6);
   s.restart = !pick(4);
   s.patch_points = 3 + pick(2);
   s.origin = VkTessellationDomainOrigin(pick(2));

   s.discard = !pick(8);
   s.cull = pick(4);
   s.front_face = VkFrontFace(pick(2));
   s.polygon = pick(4) ? VK_POLYGON_MODE_FILL : VkPolygonMode(1 + pick(2));
   s.depth_bias = pick(2);
   s.bias = pick(3);
   s.bias_clamp = pick(2);
   s.bias_slope = pick(2);
   s.depth_clamp = pick(2);
   s.depth_clip = pick(2);
   s.line_width = 1 + pick(2);
   s.provoking = VkProvokingVertexModeEXT(pick(2));
   s.line_mode = VkLineRasterizationModeEXT(pick(4));
   s.stipple = !pick(3);
   s.stipple_factor = 1 + pick(2);
   s.stipple_pattern = pick(2) ? 0xf0f0 : 0xaaaa;
   s.conservative = VkConservativeRasterizationModeEXT(pick(4) ? 0 : pick(3));

   s.sample_mask = pick(3) ? ~0u : 5u;
   s.alpha_to_coverage = !pick(3);
   s.alpha_to_one = !pick(4);
   s.custom_locations = pick(2);
   s.sample_shading = !pick(3);
   s.min_sample_shading = pick(2) ? 1.0f : 0.25f;
   for (VkSampleLocationEXT &l : s.locations)
      l = {pick(8) / 8.0f, pick(8) / 8.0f};

   s.depth_test = pick(4) != 0;
   s.depth_write = pick(2);
   s.depth_compare = pick(2) ? VK_COMPARE_OP_LESS_OR_EQUAL : VkCompareOp(pick(8));
   s.bounds_test = !pick(4);
   s.bounds[0] = pick(2) * 0.25f;
   s.bounds[1] = 1.0f - pick(2) * 0.25f;
   s.stencil_test = pick(2);
   for (VkStencilOpState *f : {&s.front, &s.back}) {
      *f = {VkStencilOp(pick(3)), VkStencilOp(pick(3)), VkStencilOp(pick(3)), VkCompareOp(pick(8)),
            pick(2) ? 0xffu : 0x0fu, pick(2) ? 0xffu : pick(3), pick(3)};
   }
   if (pick(2))
      s.back = s.front;

   s.logic_enable = !pick(6);
   s.logic = VkLogicOp(pick(16));
   for (VkPipelineColorBlendAttachmentState &b : s.blend) {
      b.blendEnable = pick(2);
      b.srcColorBlendFactor = VkBlendFactor(pick(10));
      b.dstColorBlendFactor = VkBlendFactor(pick(10));
      b.colorBlendOp = VkBlendOp(pick(5));
      b.srcAlphaBlendFactor = VkBlendFactor(pick(2));
      b.dstAlphaBlendFactor = VkBlendFactor(pick(2));
      b.alphaBlendOp = VkBlendOp(pick(2));
      b.colorWriteMask = pick(2) ? 15 : pick(16);
   }
   if (pick(3)) {
      for (VkPipelineColorBlendAttachmentState &b : s.blend)
         b = s.blend[0];
   }
   for (VkBool32 &e : s.color_write)
      e = pick(6) != 0;
   for (float &c : s.constants)
      c = pick(3) / 2.0f;
   s.plain = !pick(3);
   return s;
}

bool
topology_fits(const StageShaders &stages, VkPrimitiveTopology topology)
{
   for (unsigned i = 0; i < 6; i++) {
      if (topology_for(stages, i) == topology)
         return true;
   }
   return false;
}

}

VkPrimitiveTopology
topology_for(const StageShaders &stages, unsigned choice)
{
   static const VkPrimitiveTopology all[6] = {
      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
      VK_PRIMITIVE_TOPOLOGY_LINE_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
   };
   if (stages[STAGE_CONTROL])
      return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
   return all[stages[STAGE_GEOMETRY] ? choice % 3 : choice];
}

struct Programs::Source {
   const char *name;
   unsigned stage;
   uint32_t ubos;
   unsigned flags;

   /* Sets which the layout has to have */
   unsigned sets() const
   {
      return (ubos != 0) | !!(flags & READS_TEXTURES) << 1 | !!(flags & (READS_ARRAY | READS_IMAGE)) << EXTRA_SET;
   }
};

const Programs::Source Programs::sources[] = {
   {"scene.vert", STAGE_VERTEX, 3},
   {"scene_pc.vert", STAGE_VERTEX, 3, READS_PUSH},
   {"scene_planes.vert", STAGE_VERTEX, 3},
   {"scene_layer.vert", STAGE_VERTEX, 3, SETS_LAYER},
   {"scene_stream.vert", STAGE_VERTEX, 3, WRITES_XFB},
   {"scene_material.vert", STAGE_VERTEX, 7},
   {"scene_image.vert", STAGE_VERTEX, 3, READS_IMAGE},
   {"scene.tesc", STAGE_CONTROL, 4},
   {"scene.tese", STAGE_EVALUATION, 1},
   {"scene_odd.tese", STAGE_EVALUATION, 1},
   {"scene.geom", STAGE_GEOMETRY, 2},
   {"scene_layer.geom", STAGE_GEOMETRY, 2, SETS_LAYER},
   {"scene.frag", STAGE_FRAGMENT, 4, READS_TEXTURES},
   {"scene_early.frag", STAGE_FRAGMENT, 4, READS_TEXTURES},
   {"scene_samples.frag", STAGE_FRAGMENT, 4, READS_TEXTURES},
   {"scene_depth.frag", STAGE_FRAGMENT, 4, READS_TEXTURES},
   {"scene_frame.frag", STAGE_FRAGMENT, 7, READS_TEXTURES},
   {"flat.frag", STAGE_FRAGMENT},
   {"array.frag", STAGE_FRAGMENT, 0, READS_ARRAY | READS_PUSH | READS_LATE_PUSH},
   {"image.frag", STAGE_FRAGMENT, 0, READS_IMAGE},
};

/* SCENE_UBO_DIRECT has samplers and images in bindings of their own. */
std::string
Programs::file(const Source &source, scene_ubo_mode mode) const
{
   std::string name = source.name;
   if ((source.flags & READS_TEXTURES) && mode == SCENE_UBO_DIRECT)
      name.insert(name.find('.'), "_separate");
   return name;
}

VkShaderModule
Programs::load(const std::string &name, std::vector<uint32_t> &code)
{
   auto &entry = modules_[name];
   if (entry.second.empty()) {
      std::ifstream in(directory_ + "/" + name + ".spv", std::ios::binary);
      const std::vector<char> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
      if (bytes.empty())
         fprintf(stderr, "cannot read %s.spv\n", name.c_str());
      NVK_HOST_CHECK(!bytes.empty() && bytes.size() % 4 == 0);
      entry.second.resize(bytes.size() / 4);
      memcpy(entry.second.data(), bytes.data(), bytes.size());
      VkShaderModuleCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
      info.codeSize = bytes.size();
      info.pCode = entry.second.data();
      NVK_HOST_VK(vk_.CreateShaderModule(vk_.device, &info, nullptr, &entry.first));
   }
   code = entry.second;
   return entry.first;
}

Programs::Programs(scene *s, const char *spirv_dir, const Passes &passes)
   : s_(s), vk_(*s->host), passes_(passes), directory_(spirv_dir)
{
   for (unsigned m = 0; m < s->modes; m++) {
      const scene_ubo_mode mode = scene_ubo_mode(m);
      create_layouts(mode);
      create_objects(mode);
      std::mt19937 rng(100 + m);
      for (unsigned i = 0; i < 20; i++)
         create_pipeline(mode, PASS_PLAIN, rng);
      for (unsigned i = 0; i < 8; i++)
         create_pipeline(mode, PASS_SEVERAL, rng);
      for (unsigned i = 0; i < 4; i++)
         create_pipeline(mode, PASS_MULTIVIEW, rng);
      /* Its library does not know how many dynamic buffers the sets before
       * have, and linking alone does not tell the shader. */
      for (unsigned i = 0; i < 2; i++)
         create_pipeline(mode, PASS_PLAIN, rng, "array.frag");
   }
}

Programs::~Programs()
{
   for (const StageShader &shader : shaders_)
      vk_.DestroyShaderEXT(vk_.device, shader.object, nullptr);
   for (auto &mode : pipelines_) {
      for (auto &kind : mode) {
         for (const Pipeline &p : kind)
            vk_.DestroyPipeline(vk_.device, p.handle, nullptr);
      }
   }
   for (const auto &m : modules_)
      vk_.DestroyShaderModule(vk_.device, m.second.first, nullptr);
   for (const ProgramLayout &layout : layouts_) {
      for (VkPipelineLayout partial : layout.partial)
         vk_.DestroyPipelineLayout(vk_.device, partial, nullptr);
      vk_.DestroyDescriptorSetLayout(vk_.device, layout.sets[EXTRA_SET], nullptr);
   }
}

constexpr VkPushConstantRange push_range = {push_stages, 0, 64};

void
Programs::create_layouts(scene_ubo_mode mode)
{
   ProgramLayout &layout = layouts_[mode];
   layout.sets[0] = s_->layouts[mode].ubo;
   layout.sets[1] = s_->layouts[mode].texture;
   const VkDescriptorSetLayoutBinding bindings[2] = {
      {0, mode == SCENE_UBO_DYNAMIC ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
       EXTRA_UBOS, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr},
      {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_ALL_GRAPHICS, nullptr},
   };
   VkDescriptorSetLayoutCreateInfo set = {};
   set.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
   set.flags = mode == SCENE_UBO_SET ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0;
   set.bindingCount = 2;
   set.pBindings = bindings;
   NVK_HOST_VK(vk_.CreateDescriptorSetLayout(vk_.device, &set, nullptr, &layout.sets[EXTRA_SET]));

   const unsigned all = (1 << LAYOUT_SETS) - 1;
   for (unsigned mask = 0; mask <= all; mask++) {
      VkDescriptorSetLayout sets[LAYOUT_SETS];
      for (unsigned i = 0; i < LAYOUT_SETS; i++)
         sets[i] = mask >> i & 1 ? layout.sets[i] : VK_NULL_HANDLE;
      VkPipelineLayoutCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
      info.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
      info.setLayoutCount = LAYOUT_SETS;
      info.pSetLayouts = sets;
      info.pushConstantRangeCount = 1;
      info.pPushConstantRanges = &push_range;
      NVK_HOST_VK(vk_.CreatePipelineLayout(vk_.device, &info, nullptr, &layout.partial[mask]));
   }
   layout.pipeline = layout.partial[all];
}

void
Programs::create_objects(scene_ubo_mode mode)
{
   for (const Source &source : sources) {
      std::vector<uint32_t> code;
      load(file(source, mode), code);
      VkShaderCreateInfoEXT info = {};
      info.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT;
      info.flags = VK_SHADER_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_MESA;
      info.stage = stage_bits[source.stage];
      info.nextStage = next_stages[source.stage];
      info.codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT;
      info.codeSize = code.size() * 4;
      info.pCode = code.data();
      info.pName = "main";
      info.setLayoutCount = LAYOUT_SETS;
      info.pSetLayouts = layouts_[mode].sets;
      info.pushConstantRangeCount = 1;
      info.pPushConstantRanges = &push_range;
      StageShader shader;
      NVK_HOST_VK(vk_.CreateShadersEXT(vk_.device, 1, &info, nullptr, &shader.object));
      shader.name = "mode " + std::to_string(mode) + " " + source.name;
      shader.stage = source.stage;
      shader.probe = nvk_probe_shader_object(shader.object);
      shader.ubos = source.ubos;
      shader.flags = source.flags;
      shaders_.push_back(shader);
      objects_[mode][source.stage].push_back(&shaders_.back());
   }
}

static bool
line_restricts_multisampling(VkLineRasterizationModeEXT mode)
{
   return mode == VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT ||
          mode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT;
}

void
Programs::create_pipeline(scene_ubo_mode mode, PassKind kind, std::mt19937 &rng, const char *linked_fragments)
{
   const auto pick = [&](unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng); };
   Pipeline p;
   p.kind = kind;
   p.state = random_state(rng);
   p.state.attribute_count = 2;
   p.name = "mode " + std::to_string(mode) + " pipeline " + std::to_string(pipelines_[mode][kind].size()) + " of kind " +
            std::to_string(kind);

   bool used[STAGES] = {true};
   used[STAGE_CONTROL] = used[STAGE_EVALUATION] = !pick(4);
   used[STAGE_GEOMETRY] = !pick(5);
   used[STAGE_FRAGMENT] = pick(8) != 0 || linked_fragments;
   VkShaderModule modules[STAGES] = {};
   const Source *chosen[STAGES] = {};
   for (unsigned stage = 0; stage < STAGES; stage++) {
      if (!used[stage])
         continue;
      std::vector<const Source *> candidates;
      for (const Source &source : sources) {
         /* Only the last pre-rasterization stage can specify Xfb. */
         if ((source.flags & WRITES_XFB) && (used[STAGE_CONTROL] || used[STAGE_GEOMETRY]))
            continue;
         /* With views the layer is not the shader's to choose. */
         if (source.stage == stage && !((source.flags & SETS_LAYER) && kind == PASS_MULTIVIEW) &&
             (stage != STAGE_FRAGMENT || !linked_fragments || !strcmp(source.name, linked_fragments)))
            candidates.push_back(&source);
      }
      chosen[stage] = candidates[pick(candidates.size())];
      std::vector<uint32_t> code;
      modules[stage] = load(file(*chosen[stage], mode), code);
   }

   const unsigned share = 1 + pick(8); /* of the state is dynamic */
   for (unsigned i = 0; i < STATE_COUNT; i++)
      p.dynamic[i] = pick(8) < share;
   p.dynamic[STATE_CONSERVATIVE_RASTERIZATION_MODE_EXT] = false; /* not supported */
   for (const auto &one_of : {std::make_pair(STATE_VIEWPORT_WITH_COUNT, STATE_VIEWPORT),
                              std::make_pair(STATE_SCISSOR_WITH_COUNT, STATE_SCISSOR),
                              std::make_pair(STATE_VERTEX_INPUT_EXT, STATE_VERTEX_INPUT_BINDING_STRIDE)}) {
      if (p.dynamic[one_of.first])
         p.dynamic[one_of.second] = false;
   }
   if (!used[STAGE_CONTROL])
      p.dynamic[STATE_PATCH_CONTROL_POINTS_EXT] = p.dynamic[STATE_TESSELLATION_DOMAIN_ORIGIN_EXT] = false;
   /* Commands may only ask for sample locations which somebody has given. */
   if (p.state.plain && p.dynamic[STATE_SAMPLE_LOCATIONS_ENABLE_EXT])
      p.dynamic[STATE_SAMPLE_LOCATIONS_EXT] = true;

   if (p.state.plain && p.dynamic[STATE_LINE_STIPPLE_ENABLE_EXT])
      p.dynamic[STATE_LINE_STIPPLE_EXT] = true;

   /* The line state in the pipeline create info constrains the three
    * multisample enables even before we know what the draws will use. */
   if (!p.state.plain && line_restricts_multisampling(p.state.line_mode)) {
      p.state.alpha_to_coverage = p.state.alpha_to_one = p.state.sample_shading = false;
      if (!p.dynamic[STATE_LINE_RASTERIZATION_MODE_EXT]) {
         p.dynamic[STATE_ALPHA_TO_COVERAGE_ENABLE_EXT] = false;
         p.dynamic[STATE_ALPHA_TO_ONE_ENABLE_EXT] = false;
      }
   }

   /* So that create() can tell which stages there are */
   for (unsigned stage = 0; stage < STAGES; stage++) {
      if (!chosen[stage])
         continue;
      StageShader shader;
      shader.name = "mode " + std::to_string(mode) + " pipeline " + chosen[stage]->name;
      shader.stage = stage;
      shader.ubos = chosen[stage]->ubos;
      shader.flags = chosen[stage]->flags;
      shaders_.push_back(shader);
      p.stages[stage] = &shaders_.back();
   }
   unsigned sets[2] = {}; /* before and in fragment shaders */
   for (unsigned stage = 0; stage < STAGES; stage++)
      sets[stage == STAGE_FRAGMENT] |= chosen[stage] ? chosen[stage]->sets() : 0;
   if (linked_fragments)
      p.state.restart = false; /* no optimization while linking */
   p.handle = create(p, mode, modules, pick(3) == 0 || linked_fragments ? sets : nullptr);

   VkCommandBuffer cmd = nvk_host_command_buffer(&vk_, s_->commands);
   nvk_host_begin(&vk_, cmd);
   vk_.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.handle);
   for (auto shader = shaders_.end() - std::count_if(chosen, chosen + STAGES, [](const Source *c) { return c; });
        shader != shaders_.end(); shader++)
      shader->probe = nvk_probe_bound_shader(cmd, stage_bits[shader->stage]);
   NVK_HOST_VK(vk_.EndCommandBuffer(cmd));
   vk_.FreeCommandBuffers(vk_.device, s_->commands, 1, &cmd);
   pipelines_[mode][kind].push_back(p);
}

/* In one go, or as four libraries which get linked.  The two with shaders then
 * only know those sets which they need. */
VkPipeline
Programs::create(const Pipeline &p, scene_ubo_mode mode, const VkShaderModule modules[STAGES],
                 const unsigned library_sets[2])
{
   const GraphicsState &s = p.state;
   const RenderPass pass = passes_.example(p.kind);
   const bool optional = !s.plain;

   VkPipelineShaderStageCreateInfo stages[STAGES] = {};
   uint32_t stage_count = 0;
   for (unsigned i = 0; i < STAGES; i++) {
      if (!modules[i])
         continue;
      VkPipelineShaderStageCreateInfo &stage = stages[stage_count++];
      stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stage.stage = stage_bits[i];
      stage.module = modules[i];
      stage.pName = "main";
   }

   const VkVertexInputBindingDescription binding = {0, s.binding.stride, s.binding.inputRate};
   VkVertexInputAttributeDescription attributes[2];
   for (unsigned i = 0; i < 2; i++)
      attributes[i] = {s.attributes[i].location, 0, s.attributes[i].format, s.attributes[i].offset};
   const VkVertexInputBindingDivisorDescriptionEXT divisor = {0, s.binding.divisor};
   VkPipelineVertexInputDivisorStateCreateInfoEXT divisors = {};
   VkPipelineVertexInputStateCreateInfo vertex_input = {};
   vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
   if (s.binding.inputRate == VK_VERTEX_INPUT_RATE_INSTANCE) {
      chain(divisors, VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT, vertex_input.pNext);
      divisors.vertexBindingDivisorCount = 1;
      divisors.pVertexBindingDivisors = &divisor;
   }
   vertex_input.vertexBindingDescriptionCount = 1;
   vertex_input.pVertexBindingDescriptions = &binding;
   vertex_input.vertexAttributeDescriptionCount = 2;
   vertex_input.pVertexAttributeDescriptions = attributes;

   VkPipelineInputAssemblyStateCreateInfo assembly = {};
   assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
   assembly.topology = topology_for(p.stages, s.topology);
   assembly.primitiveRestartEnable = s.restart;

   VkPipelineTessellationDomainOriginStateCreateInfo origin = {};
   VkPipelineTessellationStateCreateInfo tessellation = {};
   tessellation.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
   tessellation.patchControlPoints = s.patch_points;
   if (optional) {
      chain(origin, VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO, tessellation.pNext);
      origin.domainOrigin = s.origin;
   }

   VkPipelineViewportDepthClipControlCreateInfoEXT clip_control = {};
   VkPipelineViewportStateCreateInfo viewports = {};
   viewports.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
   if (optional) {
      chain(clip_control, VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT, viewports.pNext);
      clip_control.negativeOneToOne = s.negative_one_to_one;
   }
   viewports.viewportCount = p.dynamic[STATE_VIEWPORT_WITH_COUNT] ? 0 : s.viewport_count;
   viewports.pViewports = s.viewports;
   viewports.scissorCount = p.dynamic[STATE_SCISSOR_WITH_COUNT] ? 0 : s.viewport_count;
   viewports.pScissors = s.scissors;

   VkPipelineRasterizationDepthClipStateCreateInfoEXT depth_clip = {};
   VkPipelineRasterizationLineStateCreateInfoEXT line = {};
   VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking = {};
   VkPipelineRasterizationConservativeStateCreateInfoEXT conservative = {};
   VkPipelineRasterizationStateCreateInfo raster = {};
   raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
   if (optional) {
      chain(depth_clip, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT, raster.pNext);
      depth_clip.depthClipEnable = s.depth_clip;
      chain(line, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT, raster.pNext);
      line.lineRasterizationMode = s.line_mode;
      line.stippledLineEnable = s.stipple;
      line.lineStippleFactor = s.stipple_factor;
      line.lineStipplePattern = s.stipple_pattern;
      chain(provoking, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT, raster.pNext);
      provoking.provokingVertexMode = s.provoking;
      chain(conservative, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT, raster.pNext);
      conservative.conservativeRasterizationMode = s.conservative;
   }
   raster.depthClampEnable = s.depth_clamp;
   raster.rasterizerDiscardEnable = s.discard;
   raster.polygonMode = s.polygon;
   raster.cullMode = s.cull;
   raster.frontFace = s.front_face;
   raster.depthBiasEnable = s.depth_bias;
   raster.depthBiasConstantFactor = s.bias;
   raster.depthBiasClamp = s.bias_clamp;
   raster.depthBiasSlopeFactor = s.bias_slope;
   raster.lineWidth = s.line_width;

   VkPipelineSampleLocationsStateCreateInfoEXT locations = {};
   VkPipelineMultisampleStateCreateInfo multisample = {};
   multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
   /* Even a plain pipeline can enable custom locations at draw time.
    * If the pattern is static, the pipeline must supply it up front.
    */
   const bool needs_pattern = p.dynamic[STATE_SAMPLE_LOCATIONS_ENABLE_EXT] &&
                              !p.dynamic[STATE_SAMPLE_LOCATIONS_EXT];
   if (pass.samples > 1 && (optional || needs_pattern)) {
      chain(locations, VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT, multisample.pNext);
      locations.sampleLocationsEnable = s.custom_locations;
      locations.sampleLocationsInfo.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT;
      locations.sampleLocationsInfo.sampleLocationsPerPixel = VkSampleCountFlagBits(pass.samples);
      locations.sampleLocationsInfo.sampleLocationGridSize = {1, 1};
      locations.sampleLocationsInfo.sampleLocationsCount = pass.samples;
      locations.sampleLocationsInfo.pSampleLocations = s.locations;
   }
   multisample.rasterizationSamples = VkSampleCountFlagBits(pass.samples);
   multisample.sampleShadingEnable = s.sample_shading;
   multisample.minSampleShading = s.min_sample_shading;
   multisample.pSampleMask = optional ? &s.sample_mask : nullptr;
   multisample.alphaToCoverageEnable = s.alpha_to_coverage;
   multisample.alphaToOneEnable = s.alpha_to_one;

   VkPipelineDepthStencilStateCreateInfo depth_stencil = {};
   depth_stencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
   depth_stencil.depthTestEnable = s.depth_test;
   depth_stencil.depthWriteEnable = s.depth_write;
   depth_stencil.depthCompareOp = s.depth_compare;
   depth_stencil.depthBoundsTestEnable = s.bounds_test;
   depth_stencil.minDepthBounds = s.bounds[0];
   depth_stencil.maxDepthBounds = s.bounds[1];
   depth_stencil.stencilTestEnable = s.stencil_test;
   depth_stencil.front = s.front;
   depth_stencil.back = s.back;

   VkPipelineColorWriteCreateInfoEXT color_write = {};
   VkPipelineColorBlendStateCreateInfo blend = {};
   blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
   if (optional) {
      chain(color_write, VK_STRUCTURE_TYPE_PIPELINE_COLOR_WRITE_CREATE_INFO_EXT, blend.pNext);
      color_write.attachmentCount = pass.colors;
      color_write.pColorWriteEnables = s.color_write;
   }
   blend.logicOpEnable = s.logic_enable;
   blend.logicOp = s.logic;
   blend.attachmentCount = pass.colors;
   blend.pAttachments = s.blend;
   memcpy(blend.blendConstants, s.constants, sizeof(s.constants));

   std::vector<VkDynamicState> states;
   for (unsigned i = 0; i < STATE_COUNT; i++) {
      if (p.dynamic[i])
         states.push_back(dynamic_states[i]);
   }
   VkPipelineDynamicStateCreateInfo dynamic = {};
   dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
   dynamic.dynamicStateCount = states.size();
   dynamic.pDynamicStates = states.data();

   VkFormat formats[8];
   for (unsigned i = 0; i < pass.colors; i++)
      formats[i] = pass.color[i].view ? pass.color[i].view->image->format : VK_FORMAT_UNDEFINED;
   VkPipelineRenderingCreateInfo rendering = {};
   rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
   rendering.viewMask = pass.view_mask;
   rendering.colorAttachmentCount = pass.colors;
   rendering.pColorAttachmentFormats = formats;
   rendering.depthAttachmentFormat = pass.depth.view ? pass.depth.view->image->format : VK_FORMAT_UNDEFINED;
   rendering.stencilAttachmentFormat = pass.stencil.view ? pass.stencil.view->image->format : VK_FORMAT_UNDEFINED;

   VkGraphicsPipelineCreateInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
   info.flags = VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR;
   info.pNext = &rendering;
   info.stageCount = stage_count;
   info.pStages = stages;
   info.pVertexInputState = p.dynamic[STATE_VERTEX_INPUT_EXT] ? nullptr : &vertex_input;
   info.pInputAssemblyState = &assembly;
   info.pTessellationState = p.stages[STAGE_CONTROL] ? &tessellation : nullptr;
   info.pViewportState = &viewports;
   info.pRasterizationState = &raster;
   info.pMultisampleState = &multisample;
   info.pDepthStencilState = &depth_stencil;
   info.pColorBlendState = &blend;
   info.pDynamicState = &dynamic;
   info.layout = layouts_[mode].pipeline;

   VkPipeline pipeline;
   if (!library_sets) {
      NVK_HOST_VK(vk_.CreateGraphicsPipelines(vk_.device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline));
      return pipeline;
   }

   static const VkGraphicsPipelineLibraryFlagsEXT parts[4] = {
      VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,
      VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
      VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
   };
   const uint32_t before_fragments = stage_count - (p.stages[STAGE_FRAGMENT] != nullptr);
   VkPipeline part_pipelines[4];
   for (unsigned i = 0; i < 4; i++) {
      VkGraphicsPipelineLibraryCreateInfoEXT library = {};
      library.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT;
      library.pNext = &rendering;
      library.flags = parts[i];
      VkGraphicsPipelineCreateInfo part = info;
      part.pNext = &library;
      part.flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
      part.stageCount = i == 1 ? before_fragments : i == 2 ? stage_count - before_fragments : 0;
      part.pStages = i == 2 ? stages + before_fragments : stages;
      if (i == 1 || i == 2)
         part.layout = layouts_[mode].partial[library_sets[i - 1]];
      NVK_HOST_VK(vk_.CreateGraphicsPipelines(vk_.device, VK_NULL_HANDLE, 1, &part, nullptr, &part_pipelines[i]));
   }
   VkPipelineLibraryCreateInfoKHR link = {};
   link.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR;
   link.libraryCount = 4;
   link.pLibraries = part_pipelines;
   VkGraphicsPipelineCreateInfo linked = {};
   linked.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
   linked.pNext = &link;
   linked.flags = info.flags | (s.restart ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0); /* both ways */
   linked.layout = info.layout;
   NVK_HOST_VK(vk_.CreateGraphicsPipelines(vk_.device, VK_NULL_HANDLE, 1, &linked, nullptr, &pipeline));
   for (VkPipeline part : part_pipelines)
      vk_.DestroyPipeline(vk_.device, part, nullptr);
   return pipeline;
}

const StageShader *
Programs::shader(scene_ubo_mode mode, unsigned stage, std::mt19937 &rng) const
{
   const auto &from = objects_[mode][stage];
   const auto pick = [&](unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng); };
   if (stage == STAGE_FRAGMENT && !pick(8))
      return nullptr;
   return from[pick(from.size())];
}

const Pipeline *
Programs::pipeline(scene_ubo_mode mode, PassKind kind, std::mt19937 &rng) const
{
   const auto &from = pipelines_[mode][kind];
   return &from[std::uniform_int_distribution<size_t>(0, from.size() - 1)(rng)];
}

void
StateCommands::begin(VkCommandBuffer cmd)
{
   vk_ = s_->host;
   cmd_ = cmd;
   known_.reset();
   object_stages = 0;
   pipeline_ = nullptr;
   stages_ = {};
   viewports_ = scissors_ = 0;
   vb = vb_size = vb_bytes_ = 0;
   null_stride_ = false;
   for (GraphicsState &s : palette_)
      s = random_state(rng_);

   /* The driver programs each of these together with one that is always set. */
   unused_.reset();
   if (!pick(3)) {
      unused_[pick(2) ? STATE_DEPTH_CLAMP_ENABLE_EXT : STATE_DEPTH_CLIP_ENABLE_EXT] = pick(3);
      unused_[STATE_SAMPLE_LOCATIONS_ENABLE_EXT] = pick(3);
      unused_[STATE_COLOR_WRITE_ENABLE_EXT] = pick(3);
   }
}

void
StateCommands::bound(const Pipeline *pipeline, const StageShaders &stages)
{
   pipeline_ = pipeline;
   stages_ = stages;
   if (pipeline) {
      /* Strides which came with the buffers don't go with this. */
      if (pipeline->dynamic[STATE_VERTEX_INPUT_EXT] && known_[STATE_VERTEX_INPUT_BINDING_STRIDE])
         known_[STATE_VERTEX_INPUT_EXT] = false;
      known_ &= pipeline->dynamic;
   }
   if (known_[STATE_PRIMITIVE_TOPOLOGY] && !topology_fits(stages, topology_))
      known_[STATE_PRIMITIVE_TOPOLOGY] = false;

   for (unsigned i = 0; i < STATE_COUNT; i++) {
      switch (i) {
      case STATE_VIEWPORT: case STATE_SCISSOR:
         /* Shader objects always take the count from commands. */
         if (!pipeline)
            continue;
         break;
      case STATE_VERTEX_INPUT_BINDING_STRIDE:
      case STATE_RASTERIZATION_SAMPLES_EXT: case STATE_SAMPLE_MASK_EXT:
      case STATE_SAMPLE_LOCATIONS_ENABLE_EXT: case STATE_SAMPLE_LOCATIONS_EXT:
         continue; /* done elsewhere */
      }
      if (dynamic(i) && !known_[i])
         set(i, palette_[pick(3)]);
   }
   match_counts();
   if (pipeline && !pipeline->dynamic[STATE_VERTEX_INPUT_EXT] && !pipeline->dynamic[STATE_VERTEX_INPUT_BINDING_STRIDE])
      vb_stride = pipeline->state.binding.stride;
   else if (pipeline && pipeline->dynamic[STATE_VERTEX_INPUT_BINDING_STRIDE] &&
            !known_[STATE_VERTEX_INPUT_BINDING_STRIDE] && vb_bytes_)
      vertex_buffer(vb_offset_, vb_bytes_);
}

/* There has to be a scissor for each viewport. */
void
StateCommands::match_counts()
{
   const bool v = dynamic(STATE_VIEWPORT_WITH_COUNT), s = dynamic(STATE_SCISSOR_WITH_COUNT);
   const uint32_t viewports = v ? viewports_ : pipeline_->state.viewport_count;
   const uint32_t scissors = s ? scissors_ : pipeline_->state.viewport_count;
   if (viewports == scissors)
      return;
   GraphicsState from = palette_[pick(3)];
   from.viewport_count = s ? viewports : scissors;
   set(s ? STATE_SCISSOR_WITH_COUNT : STATE_VIEWPORT_WITH_COUNT, from);
}

void
StateCommands::match_lines()
{
   if (!dynamic(STATE_LINE_RASTERIZATION_MODE_EXT) || !line_restricts_multisampling(line_mode_))
      return;
   const VkPrimitiveTopology topology = !pipeline_ || dynamic(STATE_PRIMITIVE_TOPOLOGY) ?
      topology_ : topology_for(stages_, pipeline_->state.topology);
   /* Our tessellation and geometry shaders both emit triangles. Polygon
    * mode can turn those into lines, or even turn direct lines into points. */
   const VkPolygonMode polygon = !pipeline_ || dynamic(STATE_POLYGON_MODE_EXT) ?
      polygon_ : pipeline_->state.polygon;
   if (polygon == VK_POLYGON_MODE_POINT || topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ||
       (polygon != VK_POLYGON_MODE_LINE && topology != VK_PRIMITIVE_TOPOLOGY_LINE_LIST &&
        topology != VK_PRIMITIVE_TOPOLOGY_LINE_STRIP))
      return;

   /* Shader objects always set both enables, including after a pipeline. */
   const bool coverage = !pipeline_ || dynamic(STATE_ALPHA_TO_COVERAGE_ENABLE_EXT) ?
      alpha_to_coverage_ : pipeline_->state.alpha_to_coverage;
   const bool one = !pipeline_ || dynamic(STATE_ALPHA_TO_ONE_ENABLE_EXT) ?
      alpha_to_one_ : pipeline_->state.alpha_to_one;
   if (coverage || one || (pipeline_ && pipeline_->state.sample_shading)) {
      line_mode_ = VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT;
      vk_->CmdSetLineRasterizationModeEXT(cmd_, line_mode_);
   }
}

void
StateCommands::change()
{
   const unsigned state = pick(STATE_COUNT);
   if (!dynamic(state) || !known_[state] || state == STATE_VERTEX_INPUT_BINDING_STRIDE ||
       state == STATE_RASTERIZATION_SAMPLES_EXT)
      return;
   set(state, palette_[pick(3)]);
   match_counts();
}

void
StateCommands::vertex_buffer(uint64_t offset, uint64_t size)
{
   vb_offset_ = offset;
   vb_bytes_ = size;
   const VkDeviceSize stride = pick(4) ? 32 : 48;
   const bool with_stride = pipeline_ ? pipeline_->dynamic[STATE_VERTEX_INPUT_BINDING_STRIDE] :
                                        stages_[STAGE_VERTEX] && (null_stride_ || pick(2));
   const bool null = !pick(6);
   const VkBuffer buffer = null ? VK_NULL_HANDLE : s_->geometry.handle;
   if (null)
      offset = 0;
   if (!null && !pick(4))
      size = VK_WHOLE_SIZE;
   if (!with_stride && size == VK_WHOLE_SIZE && pick(2))
      vk_->CmdBindVertexBuffers(cmd_, 0, 1, &buffer, &offset);
   else
      vk_->CmdBindVertexBuffers2(cmd_, 0, 1, &buffer, &offset, size == VK_WHOLE_SIZE && pick(2) ? nullptr : &size,
                                 with_stride ? &stride : nullptr);
   vb = null ? 0 : s_->geometry.address + offset;
   vb_size = null ? 0 : size == VK_WHOLE_SIZE ? s_->geometry.size - offset : size;
   if (with_stride) {
      vb_stride = null ? 0 : stride;
      null_stride_ = null;
      known_[STATE_VERTEX_INPUT_BINDING_STRIDE] = true;
   }
}

bool
StateCommands::need_samples(uint32_t samples)
{
   needed_samples_ = samples;
   for (unsigned i = 0; i < SAMPLE_STATES; i++) {
      const unsigned state = sample_states[i];
      if (dynamic(state) && (!known_[state] || set_for_samples_[i] != samples))
         return true;
   }
   return false;
}

void
StateCommands::set_samples()
{
   for (unsigned i = 0; i < SAMPLE_STATES; i++) {
      const unsigned state = sample_states[i];
      if (dynamic(state) && (!known_[state] || set_for_samples_[i] != needed_samples_))
         set(state, palette_[pick(3)]);
   }
}

void
StateCommands::set(unsigned state, const GraphicsState &from)
{
   /* Parts of an array will do once all of it is set. */
   const auto range = [&](unsigned count) {
      if (!known_[state] || pick(2))
         return std::make_pair(0u, count);
      const unsigned first = pick(count);
      return std::make_pair(first, 1 + pick(count - first));
   };
   for (unsigned i = 0; i < SAMPLE_STATES; i++) {
      if (sample_states[i] == state)
         set_for_samples_[i] = needed_samples_;
   }

   switch (state) {
   case STATE_VIEWPORT_WITH_COUNT:
      vk_->CmdSetViewportWithCount(cmd_, from.viewport_count, from.viewports);
      viewports_ = from.viewport_count;
      known_[STATE_VIEWPORT] = false;
      break;
   case STATE_SCISSOR_WITH_COUNT:
      vk_->CmdSetScissorWithCount(cmd_, from.viewport_count, from.scissors);
      scissors_ = from.viewport_count;
      known_[STATE_SCISSOR] = false;
      break;
   case STATE_VIEWPORT: {
      const auto r = range(3);
      vk_->CmdSetViewport(cmd_, r.first, r.second, from.viewports + r.first);
      known_[STATE_VIEWPORT_WITH_COUNT] = false;
      break;
   }
   case STATE_SCISSOR: {
      const auto r = range(3);
      vk_->CmdSetScissor(cmd_, r.first, r.second, from.scissors + r.first);
      known_[STATE_SCISSOR_WITH_COUNT] = false;
      break;
   }
   case STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT:
      vk_->CmdSetDepthClipNegativeOneToOneEXT(cmd_, from.negative_one_to_one);
      break;
   case STATE_VERTEX_INPUT_EXT:
      vk_->CmdSetVertexInputEXT(cmd_, 1, &from.binding, from.attribute_count, from.attributes);
      vb_stride = from.binding.stride;
      null_stride_ = false;
      known_[STATE_VERTEX_INPUT_BINDING_STRIDE] = false;
      break;
   case STATE_PRIMITIVE_TOPOLOGY:
      topology_ = topology_for(stages_, from.topology);
      vk_->CmdSetPrimitiveTopology(cmd_, topology_);
      break;
   case STATE_PRIMITIVE_RESTART_ENABLE: vk_->CmdSetPrimitiveRestartEnable(cmd_, from.restart); break;
   case STATE_PATCH_CONTROL_POINTS_EXT: vk_->CmdSetPatchControlPointsEXT(cmd_, from.patch_points); break;
   case STATE_TESSELLATION_DOMAIN_ORIGIN_EXT: vk_->CmdSetTessellationDomainOriginEXT(cmd_, from.origin); break;
   case STATE_RASTERIZER_DISCARD_ENABLE: vk_->CmdSetRasterizerDiscardEnable(cmd_, from.discard); break;
   case STATE_CULL_MODE: vk_->CmdSetCullMode(cmd_, from.cull); break;
   case STATE_FRONT_FACE: vk_->CmdSetFrontFace(cmd_, from.front_face); break;
   case STATE_POLYGON_MODE_EXT:
      polygon_ = from.polygon;
      vk_->CmdSetPolygonModeEXT(cmd_, polygon_);
      break;
   case STATE_DEPTH_BIAS_ENABLE: vk_->CmdSetDepthBiasEnable(cmd_, from.depth_bias); break;
   case STATE_DEPTH_BIAS: vk_->CmdSetDepthBias(cmd_, from.bias, from.bias_clamp, from.bias_slope); break;
   case STATE_DEPTH_CLAMP_ENABLE_EXT: vk_->CmdSetDepthClampEnableEXT(cmd_, from.depth_clamp); break;
   case STATE_DEPTH_CLIP_ENABLE_EXT: vk_->CmdSetDepthClipEnableEXT(cmd_, from.depth_clip); break;
   case STATE_PROVOKING_VERTEX_MODE_EXT: vk_->CmdSetProvokingVertexModeEXT(cmd_, from.provoking); break;
   case STATE_LINE_WIDTH: vk_->CmdSetLineWidth(cmd_, from.line_width); break;
   case STATE_LINE_RASTERIZATION_MODE_EXT:
      line_mode_ = from.line_mode;
      vk_->CmdSetLineRasterizationModeEXT(cmd_, line_mode_);
      break;
   case STATE_LINE_STIPPLE_ENABLE_EXT: vk_->CmdSetLineStippleEnableEXT(cmd_, from.stipple); break;
   case STATE_LINE_STIPPLE_EXT:
      vk_->CmdSetLineStippleEXT(cmd_, from.stipple_factor, from.stipple_pattern);
      break;
   case STATE_RASTERIZATION_STREAM_EXT: vk_->CmdSetRasterizationStreamEXT(cmd_, 0); break;
   case STATE_CONSERVATIVE_RASTERIZATION_MODE_EXT:
      vk_->CmdSetConservativeRasterizationModeEXT(cmd_, from.conservative);
      break;
   case STATE_RASTERIZATION_SAMPLES_EXT:
      vk_->CmdSetRasterizationSamplesEXT(cmd_, VkSampleCountFlagBits(needed_samples_));
      samples_ = needed_samples_;
      break;
   case STATE_SAMPLE_MASK_EXT:
      vk_->CmdSetSampleMaskEXT(cmd_, VkSampleCountFlagBits(needed_samples_), &from.sample_mask);
      break;
   case STATE_ALPHA_TO_COVERAGE_ENABLE_EXT:
      alpha_to_coverage_ = from.alpha_to_coverage;
      vk_->CmdSetAlphaToCoverageEnableEXT(cmd_, alpha_to_coverage_);
      break;
   case STATE_ALPHA_TO_ONE_ENABLE_EXT:
      alpha_to_one_ = from.alpha_to_one;
      vk_->CmdSetAlphaToOneEnableEXT(cmd_, alpha_to_one_);
      break;
   case STATE_SAMPLE_LOCATIONS_ENABLE_EXT:
      /* The hardware has no freedom with a single sample. */
      vk_->CmdSetSampleLocationsEnableEXT(cmd_, from.custom_locations && needed_samples_ > 1);
      break;
   case STATE_SAMPLE_LOCATIONS_EXT: {
      VkSampleLocationsInfoEXT info = {};
      info.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT;
      info.sampleLocationsPerPixel = VkSampleCountFlagBits(needed_samples_);
      info.sampleLocationGridSize = {1, 1};
      info.sampleLocationsCount = needed_samples_;
      info.pSampleLocations = from.locations;
      vk_->CmdSetSampleLocationsEXT(cmd_, &info);
      break;
   }
   case STATE_DEPTH_TEST_ENABLE: vk_->CmdSetDepthTestEnable(cmd_, from.depth_test); break;
   case STATE_DEPTH_WRITE_ENABLE: vk_->CmdSetDepthWriteEnable(cmd_, from.depth_write); break;
   case STATE_DEPTH_COMPARE_OP: vk_->CmdSetDepthCompareOp(cmd_, from.depth_compare); break;
   case STATE_DEPTH_BOUNDS_TEST_ENABLE: vk_->CmdSetDepthBoundsTestEnable(cmd_, from.bounds_test); break;
   case STATE_DEPTH_BOUNDS: vk_->CmdSetDepthBounds(cmd_, from.bounds[0], from.bounds[1]); break;
   case STATE_STENCIL_TEST_ENABLE: vk_->CmdSetStencilTestEnable(cmd_, from.stencil_test); break;
   case STATE_STENCIL_OP:
      vk_->CmdSetStencilOp(cmd_, VK_STENCIL_FACE_FRONT_BIT, from.front.failOp, from.front.passOp,
                          from.front.depthFailOp, from.front.compareOp);
      vk_->CmdSetStencilOp(cmd_, VK_STENCIL_FACE_BACK_BIT, from.back.failOp, from.back.passOp, from.back.depthFailOp,
                          from.back.compareOp);
      break;
   case STATE_STENCIL_COMPARE_MASK:
      vk_->CmdSetStencilCompareMask(cmd_, VK_STENCIL_FACE_FRONT_BIT, from.front.compareMask);
      vk_->CmdSetStencilCompareMask(cmd_, VK_STENCIL_FACE_BACK_BIT, from.back.compareMask);
      break;
   case STATE_STENCIL_WRITE_MASK:
      vk_->CmdSetStencilWriteMask(cmd_, VK_STENCIL_FACE_FRONT_AND_BACK, from.front.writeMask);
      break;
   case STATE_STENCIL_REFERENCE:
      vk_->CmdSetStencilReference(cmd_, VK_STENCIL_FACE_FRONT_BIT, from.front.reference);
      vk_->CmdSetStencilReference(cmd_, VK_STENCIL_FACE_BACK_BIT, from.back.reference);
      break;
   case STATE_LOGIC_OP_ENABLE_EXT: vk_->CmdSetLogicOpEnableEXT(cmd_, from.logic_enable); break;
   case STATE_LOGIC_OP_EXT: vk_->CmdSetLogicOpEXT(cmd_, from.logic); break;
   case STATE_COLOR_BLEND_ENABLE_EXT: {
      const auto r = range(8);
      VkBool32 enables[8];
      for (unsigned i = 0; i < 8; i++)
         enables[i] = from.blend[i].blendEnable;
      vk_->CmdSetColorBlendEnableEXT(cmd_, r.first, r.second, enables + r.first);
      break;
   }
   case STATE_COLOR_BLEND_EQUATION_EXT: {
      const auto r = range(8);
      VkColorBlendEquationEXT equations[8];
      for (unsigned i = 0; i < 8; i++) {
         const VkPipelineColorBlendAttachmentState &b = from.blend[i];
         equations[i] = {b.srcColorBlendFactor, b.dstColorBlendFactor, b.colorBlendOp,
                         b.srcAlphaBlendFactor, b.dstAlphaBlendFactor, b.alphaBlendOp};
      }
      vk_->CmdSetColorBlendEquationEXT(cmd_, r.first, r.second, equations + r.first);
      break;
   }
   case STATE_COLOR_WRITE_MASK_EXT: {
      const auto r = range(8);
      VkColorComponentFlags masks[8];
      for (unsigned i = 0; i < 8; i++)
         masks[i] = from.blend[i].colorWriteMask;
      vk_->CmdSetColorWriteMaskEXT(cmd_, r.first, r.second, masks + r.first);
      break;
   }
   case STATE_COLOR_WRITE_ENABLE_EXT:
      vk_->CmdSetColorWriteEnableEXT(cmd_, 8, from.color_write);
      break;
   case STATE_BLEND_CONSTANTS: vk_->CmdSetBlendConstants(cmd_, from.constants); break;
   }
   known_[state] = true;
}
