/* SPDX-License-Identifier: MIT
 *
 * Pictures: what a Vulkan driver which executes commands on the CPU, such as
 * Mesa's lavapipe, makes of blits. Each one is compared with a calculation.
 *
 * NVK does nothing here. Passes which tgd3d records itself are words for a
 * Maxwell: the stream checks say what these do, and that they are for the same
 * texels. They have shaders of their own, though, which here draw in a pipeline.
 *
 * Usage: tgd3d-pixels <Vulkan driver> [seed]
 */
#include "host_d3d.h"
#include "shaders/blit_layers_spv.h"

#include <algorithm>
#include <cmath>
#include <random>

using namespace host;
using namespace tgd3d;

namespace {

using Texels = std::vector<uint32_t>; /* of four channels with eight bits each */

struct Picture {
   TextureDesc desc;
   Texture object;
   std::vector<Texels> texels; /* of every subresource as they should be */
   UINT width(UINT sub) const { return std::max(1u, desc.width >> sub % desc.mips); }
   UINT height(UINT sub) const { return std::max(1u, desc.height >> sub % desc.mips); }
};

/* A part of one level */
struct Place { UINT x, y, width, height; };

class Pixels : D3D {
public:
   Pixels(Device11 &device, unsigned seed);
   ~Pixels();
   void blits();
   void levels();
   void report() const;

private:
   Picture picture(UINT width, UINT height, UINT mips, UINT layers, UINT misc = 0);
   void paint(Picture &p, UINT sub);
   Texels read(const Picture &p, UINT sub);
   void compare(const Picture &p, UINT sub, const char *what, unsigned tolerance);
   void copy(Picture &to, const Picture &from);
   Place part(UINT width, UINT height);

   /* What the first `layers` layers from this subresource on should have */
   void expect(Picture &to, UINT sub, const Place &target, const Picture &from, UINT from_sub, const Place &source,
               unsigned turns, UINT layers);
   void draw_layers(Picture &to, UINT sub, const Place &target, Picture &from, UINT from_sub, const Place &source,
                    unsigned turns, UINT layers);

   unsigned pick(unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(m_random); }
   Device *state() const { return dev.state(); }
   template<typename F> F entry(const char *name) const
   {
      const auto f = reinterpret_cast<F>(state()->adapter->vk.vk.GetDeviceProcAddr(state()->vkdev, name));
      HOST_CHECK(f);
      return f;
   }
   template<typename T> T made(VkResult result, const T &object) { HOST_CHECK(result == VK_SUCCESS); return object; }

   std::mt19937 m_random;
   unsigned m_largest = 0;
   struct { unsigned blits, turned, scaled, layers, levels; } m_seen = {};

   /* The shaders of blit_layers, with the descriptors which tgd3d replaces. */
   static constexpr VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
   static constexpr UINT SETS = 2048, CONSTANTS = 256;
   VkDescriptorSetLayout m_sets[2];
   VkPipelineLayout m_layout;
   VkPipeline m_pipelines[4];
   VkDescriptorPool m_pool;
   VkSampler m_samplers[2];
   VkBuffer m_constants;
   VkDeviceMemory m_memory;
   uint8_t *m_mapped;
   UINT m_passes = 0;
   std::vector<VkImageView> m_views;
};

Pixels::Pixels(Device11 &device, unsigned seed) : D3D(device), m_random(seed)
{
   const auto &vk = state()->vk;
   const VkDevice d = state()->vkdev;
   const VkDescriptorSetLayoutBinding bindings[] = {
      {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
      {0, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
   };
   for (UINT i = 0; i < 2; i++) {
      VkDescriptorSetLayoutCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      info.bindingCount = 1 + i;
      info.pBindings = bindings + i;
      HOST_CHECK(vk.CreateDescriptorSetLayout(d, &info, nullptr, &m_sets[i]) == VK_SUCCESS);
   }
   VkPipelineLayoutCreateInfo layout = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   layout.setLayoutCount = 2;
   layout.pSetLayouts = m_sets;
   HOST_CHECK(vk.CreatePipelineLayout(d, &layout, nullptr, &m_layout) == VK_SUCCESS);

   const auto create_module = entry<PFN_vkCreateShaderModule>("vkCreateShaderModule");
   const auto destroy_module = entry<PFN_vkDestroyShaderModule>("vkDestroyShaderModule");
   VkShaderModule modules[2];
   VkShaderModuleCreateInfo code = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
   code.codeSize = sizeof(tgd3d_blit_layers_vert);
   code.pCode = tgd3d_blit_layers_vert;
   HOST_CHECK(create_module(d, &code, nullptr, &modules[0]) == VK_SUCCESS);
   code.codeSize = sizeof(tgd3d_blit_layers_frag);
   code.pCode = tgd3d_blit_layers_frag;
   HOST_CHECK(create_module(d, &code, nullptr, &modules[1]) == VK_SUCCESS);

   const auto create_pipelines = entry<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines");
   for (uint32_t turns = 0; turns < 4; turns++) {
      const VkSpecializationMapEntry map = {0, 0, sizeof(turns)};
      const VkSpecializationInfo constants = {1, &map, sizeof(turns), &turns};
      VkPipelineShaderStageCreateInfo stages[2] = {};
      for (UINT i = 0; i < 2; i++) {
         stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
         stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
         stages[i].module = modules[i];
         stages[i].pName = "main";
      }
      stages[0].pSpecializationInfo = &constants;
      const VkPipelineVertexInputStateCreateInfo input = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      VkPipelineInputAssemblyStateCreateInfo assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      const VkPipelineViewportStateCreateInfo viewport = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      raster.lineWidth = 1.0f;
      VkPipelineMultisampleStateCreateInfo samples = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
      VkPipelineColorBlendAttachmentState all = {};
      all.colorWriteMask = 0xf;
      VkPipelineColorBlendStateCreateInfo blend = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      blend.attachmentCount = 1;
      blend.pAttachments = &all;
      const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT};
      VkPipelineDynamicStateCreateInfo dynamic = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dynamic.dynamicStateCount = 2;
      dynamic.pDynamicStates = states;
      VkPipelineRenderingCreateInfo rendering = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
      rendering.colorAttachmentCount = 1;
      rendering.pColorAttachmentFormats = &format;
      VkGraphicsPipelineCreateInfo info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
      info.stageCount = 2;
      info.pStages = stages;
      info.pVertexInputState = &input;
      info.pInputAssemblyState = &assembly;
      info.pViewportState = &viewport;
      info.pRasterizationState = &raster;
      info.pMultisampleState = &samples;
      info.pColorBlendState = &blend;
      info.pDynamicState = &dynamic;
      info.layout = m_layout;
      HOST_CHECK(create_pipelines(d, VK_NULL_HANDLE, 1, &info, nullptr, &m_pipelines[turns]) == VK_SUCCESS);
   }
   for (const VkShaderModule module : modules) destroy_module(d, module, nullptr);

   const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, SETS}, {VK_DESCRIPTOR_TYPE_SAMPLER, SETS},
                                         {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SETS}};
   VkDescriptorPoolCreateInfo pool = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
   pool.maxSets = 2 * SETS;
   pool.poolSizeCount = 3;
   pool.pPoolSizes = sizes;
   HOST_CHECK(vk.CreateDescriptorPool(d, &pool, nullptr, &m_pool) == VK_SUCCESS);
   for (UINT i = 0; i < 2; i++) {
      VkSamplerCreateInfo sampler = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      sampler.magFilter = sampler.minFilter = i ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
      sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      sampler.maxLod = VK_LOD_CLAMP_NONE;
      HOST_CHECK(vk.CreateSampler(d, &sampler, nullptr, &m_samplers[i]) == VK_SUCCESS);
   }

   VkBufferCreateInfo buffer = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
   buffer.size = SETS * CONSTANTS;
   buffer.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
   HOST_CHECK(vk.CreateBuffer(d, &buffer, nullptr, &m_constants) == VK_SUCCESS);
   VkMemoryRequirements needs;
   vk.GetBufferMemoryRequirements(d, m_constants, &needs);
   VkMemoryAllocateInfo memory = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
   memory.allocationSize = needs.size;
   memory.memoryTypeIndex = state()->adapter->vk.findMemoryType(needs.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   HOST_CHECK(vk.AllocateMemory(d, &memory, nullptr, &m_memory) == VK_SUCCESS);
   HOST_CHECK(vk.BindBufferMemory(d, m_constants, m_memory, 0) == VK_SUCCESS);
   HOST_CHECK(vk.MapMemory(d, m_memory, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void **>(&m_mapped)) == VK_SUCCESS);
}

Pixels::~Pixels()
{
   dev.flush();
   const auto &vk = state()->vk;
   const VkDevice d = state()->vkdev;
   HOST_CHECK(vk.DeviceWaitIdle(d) == VK_SUCCESS);
   const auto destroy_pipeline = entry<PFN_vkDestroyPipeline>("vkDestroyPipeline");
   for (const VkPipeline p : m_pipelines) destroy_pipeline(d, p, nullptr);
   for (const VkImageView v : m_views) vk.DestroyImageView(d, v, nullptr);
   for (const VkSampler s : m_samplers) vk.DestroySampler(d, s, nullptr);
   vk.DestroyDescriptorPool(d, m_pool, nullptr);
   vk.DestroyPipelineLayout(d, m_layout, nullptr);
   for (const VkDescriptorSetLayout l : m_sets) vk.DestroyDescriptorSetLayout(d, l, nullptr);
   vk.DestroyBuffer(d, m_constants, nullptr);
   vk.FreeMemory(d, m_memory, nullptr);
}

/* ------------------------------------------------------------------ */
/* Pictures                                                             */

Picture Pixels::picture(UINT width, UINT height, UINT mips, UINT layers, UINT misc)
{
   Picture p;
   p.desc = {width, height, mips, layers, DXGI_FORMAT_R8G8B8A8_UNORM,
             D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE, D3D10_DDI_USAGE_DEFAULT, misc};
   p.object = texture(p.desc);
   p.texels.resize(mips * layers);
   for (UINT sub = 0; sub < p.texels.size(); sub++) paint(p, sub);
   return p;
}

/* Neighbours have little to do with each other, but the corners are easy to
 * tell apart when somebody looks at it. */
void Pixels::paint(Picture &p, UINT sub)
{
   const UINT width = p.width(sub), height = p.height(sub);
   Texels &t = p.texels[sub];
   t.resize(width * height);
   for (UINT i = 0; i < t.size(); i++)
      t[i] = (i % width * 255 / width) | (i / width * 255 / height) << 8 | pick(256) << 16 | pick(256) << 24;
   ddi.pfnResourceUpdateSubresourceUP(h, p.object.handle, sub, nullptr, t.data(), width * 4, 0, 0);
   HOST_CHECK(dev.error == S_OK);
}

Texels Pixels::read(const Picture &p, UINT sub)
{
   const UINT width = p.width(sub), height = p.height(sub);
   TextureDesc desc = {width, height};
   desc.bind = 0;
   desc.usage = D3D10_DDI_USAGE_STAGING;
   const Texture staging = texture(desc);
   ddi.pfnResourceCopyRegion(h, staging.handle, 0, 0, 0, 0, p.object.handle, sub, nullptr, 0);
   D3D10DDI_MAPPED_SUBRESOURCE map = {};
   ddi.pfnStagingResourceMap(h, staging.handle, 0, D3D10_DDI_MAP_READ, 0, &map);
   HOST_CHECK(dev.error == S_OK && map.pData);
   Texels out(width * height);
   for (UINT y = 0; y < height; y++)
      memcpy(&out[y * width], static_cast<const uint8_t *>(map.pData) + size_t(y) * map.RowPitch, width * 4);
   ddi.pfnStagingResourceUnmap(h, staging.handle, 0);
   ddi.pfnDestroyResource(h, staging.handle);
   return out;
}

void Pixels::compare(const Picture &p, UINT sub, const char *what, unsigned tolerance)
{
   const Texels is = read(p, sub), &should = p.texels[sub];
   for (size_t i = 0; i < is.size(); i++) {
      for (unsigned shift = 0; is[i] != should[i] && shift < 32; shift += 8) {
         const int difference = std::abs(int(is[i] >> shift & 255) - int(should[i] >> shift & 255));
         if (unsigned(difference) <= tolerance) {
            m_largest = std::max(m_largest, unsigned(difference));
            continue;
         }
         printf("FAIL: %s: level %u layer %u has %08x at %zu, %zu instead of %08x\n", what, sub % p.desc.mips,
                sub / p.desc.mips, is[i], i % p.width(sub), i / p.width(sub), should[i]);
         exit(1);
      }
   }
}

void Pixels::copy(Picture &to, const Picture &from)
{
   ddi.pfnResourceCopy(h, to.object.handle, from.object.handle);
   to.texels = from.texels;
}

Place Pixels::part(UINT width, UINT height)
{
   if (!pick(3)) return {0, 0, width, height};
   const UINT w = 1 + pick(width), hh = 1 + pick(height);
   return {pick(width - w + 1), pick(height - hh + 1), w, hh};
}

/* ------------------------------------------------------------------ */
/* Blits                                                                */

/* DXGI counts turns counter-clockwise: after one, what has been at the right
 * is at the top. A picture which keeps its size keeps its texels; otherwise
 * each is where its middle falls, between the middles of four others. */
void Pixels::expect(Picture &to, UINT sub, const Place &target, const Picture &from, UINT from_sub, const Place &source,
                    unsigned turns, UINT layers)
{
   const bool quarter = turns & 1;
   const bool scaled = target.width != (quarter ? source.height : source.width) ||
                       target.height != (quarter ? source.width : source.height);
   const int width = from.width(from_sub), height = from.height(from_sub);
   for (UINT layer = 0; layer < layers; layer++) {
      const Texels &in = from.texels[from_sub + layer * from.desc.mips];
      Texels &out = to.texels[sub + layer * to.desc.mips];
      for (UINT y = 0; y < target.height; y++) {
         for (UINT x = 0; x < target.width; x++) {
            const double right = (x + 0.5) / target.width, down = (y + 0.5) / target.height;
            const double at[4][2] = {{right, down}, {1 - down, right}, {1 - right, 1 - down}, {down, 1 - right}};
            const double u = source.x + at[turns][0] * source.width, v = source.y + at[turns][1] * source.height;
            uint32_t &texel = out[(target.y + y) * to.width(sub) + target.x + x];
            if (!scaled) {
               texel = in[int(v) * width + int(u)];
               continue;
            }
            const double left = std::floor(u - 0.5), top = std::floor(v - 0.5);
            texel = 0;
            for (unsigned shift = 0; shift < 32; shift += 8) {
               double sum = 0;
               for (int n = 0; n < 4; n++) {
                  const double i = left + n % 2, j = top + n / 2;
                  const double weight = (1 - std::abs(u - 0.5 - i)) * (1 - std::abs(v - 0.5 - j));
                  const int column = std::clamp(int(i), 0, width - 1), row = std::clamp(int(j), 0, height - 1);
                  sum += weight * (in[row * width + column] >> shift & 255);
               }
               texel |= uint32_t(std::lround(sum)) << shift;
            }
         }
      }
   }
}

/* As native_blit() in tgd3d_blit.cpp does it, but in a pipeline of Vulkan's. */
void Pixels::draw_layers(Picture &to, UINT sub, const Place &target, Picture &from, UINT from_sub, const Place &source,
                         unsigned turns, UINT layers)
{
   HOST_CHECK(m_passes < SETS);
   const auto &vk = state()->vk;
   const VkDevice d = state()->vkdev;
   ImageStorage &output = R(to.object.handle)->storage, &input = R(from.object.handle)->storage;
   HOST_CHECK(prepare_own_pass(state(), output, &input));
   const VkCommandBuffer cmd = cmd_nvk(state());
   HOST_CHECK(cmd);

   const auto view = [&](const ImageStorage &image, const VkImageSubresourceRange &range) {
      VkImageViewCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      info.image = image.image;
      info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      info.format = format;
      info.subresourceRange = range;
      VkImageView v;
      HOST_CHECK(vk.CreateImageView(d, &info, nullptr, &v) == VK_SUCCESS);
      m_views.push_back(v);
      return v;
   };
   const float width = float(from.width(from_sub)), height = float(from.height(from_sub));
   const float region[4] = {source.x / width, source.y / height, source.width / width, source.height / height};
   memcpy(m_mapped + m_passes * CONSTANTS, region, sizeof(region));
   const VkDescriptorBufferInfo constants = {m_constants, m_passes * CONSTANTS, sizeof(region)};
   const bool quarter = turns & 1;
   const bool scaled = target.width != (quarter ? source.height : source.width) ||
                       target.height != (quarter ? source.width : source.height);
   const VkDescriptorImageInfo images[2] = {
      {m_samplers[scaled], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED},
      {VK_NULL_HANDLE, view(input, {VK_IMAGE_ASPECT_COLOR_BIT, 0, from.desc.mips, 0, from.desc.layers}), VK_IMAGE_LAYOUT_GENERAL},
   };
   VkDescriptorSetAllocateInfo allocate = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
   allocate.descriptorPool = m_pool;
   allocate.descriptorSetCount = 2;
   allocate.pSetLayouts = m_sets;
   VkDescriptorSet sets[2];
   HOST_CHECK(vk.AllocateDescriptorSets(d, &allocate, sets) == VK_SUCCESS);
   VkWriteDescriptorSet writes[3] = {};
   for (UINT i = 0; i < 3; i++) {
      writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[i].dstSet = sets[i != 0];
      writes[i].dstBinding = i == 2;
      writes[i].descriptorCount = 1;
      writes[i].descriptorType = i == 2 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE :
                                 i ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      writes[i].pBufferInfo = i ? nullptr : &constants;
      writes[i].pImageInfo = i ? &images[i - 1] : nullptr;
   }
   vk.UpdateDescriptorSets(d, 3, writes, 0, nullptr);

   VkRenderingAttachmentInfo attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
   attachment.imageView = view(output, {VK_IMAGE_ASPECT_COLOR_BIT, sub % to.desc.mips, 1, sub / to.desc.mips, layers});
   attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
   attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   VkRenderingInfo rendering = {VK_STRUCTURE_TYPE_RENDERING_INFO};
   rendering.renderArea.extent = {to.width(sub), to.height(sub)};
   rendering.layerCount = layers;
   rendering.colorAttachmentCount = 1;
   rendering.pColorAttachments = &attachment;
   vk.CmdBeginRendering(cmd, &rendering);
   entry<PFN_vkCmdBindPipeline>("vkCmdBindPipeline")(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelines[turns]);
   const VkViewport viewport = {float(target.x), float(target.y), float(target.width), float(target.height), 0.0f, 1.0f};
   const VkRect2D area = {{int32_t(target.x), int32_t(target.y)}, {target.width, target.height}};
   vk.CmdSetViewportWithCount(cmd, 1, &viewport);
   vk.CmdSetScissorWithCount(cmd, 1, &area);
   vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_layout, 0, 2, sets, 0, nullptr);
   vk.CmdDraw(cmd, 3, layers, 4 * (from_sub % from.desc.mips), from_sub / from.desc.mips << 11);
   vk.CmdEndRendering(cmd);
   m_passes++;
}

/* From any level and layer to any part of another image, in every direction */
void Pixels::blits()
{
   Picture from = picture(61, 43, 4, 3), to = picture(70, 66, 2, 4);
   const Picture before = picture(70, 66, 2, 4);
   static const DXGI_DDI_MODE_ROTATION angles[4] = {DXGI_DDI_MODE_ROTATION_IDENTITY, DXGI_DDI_MODE_ROTATION_ROTATE90,
                                                    DXGI_DDI_MODE_ROTATION_ROTATE180, DXGI_DDI_MODE_ROTATION_ROTATE270};
   for (unsigned n = 0; n < 400; n++) {
      const unsigned turns = n % 4;
      const UINT mip = pick(4), layer = pick(3), from_sub = layer * 4 + mip;
      const UINT to_mip = pick(2), to_layer = pick(4), sub = to_layer * 2 + to_mip;
      Place source = part(from.width(from_sub), from.height(from_sub)), target = part(to.width(sub), to.height(sub));
      if (pick(2)) {
         /* Without scaling as far as both have room for it. */
         target.width = std::min(to.width(sub), turns & 1 ? source.height : source.width);
         target.height = std::min(to.height(sub), turns & 1 ? source.width : source.height);
         target.x = pick(to.width(sub) - target.width + 1);
         target.y = pick(to.height(sub) - target.height + 1);
      }
      const bool scaled = target.width != (turns & 1 ? source.height : source.width) ||
                          target.height != (turns & 1 ? source.width : source.height);
      const unsigned tolerance = scaled ? 2 : 0;

      copy(to, before);
      expect(to, sub, target, from, from_sub, source, turns, 1);
      DXGI_DDI_ARG_BLT1 args = {};
      args.hDevice = DXGI_DDI_HDEVICE(h.pDrvPrivate);
      args.hDstResource = DXGI_DDI_HRESOURCE(to.object.handle.pDrvPrivate);
      args.DstSubresource = sub;
      args.DstLeft = target.x, args.DstTop = target.y, args.DstRight = target.x + target.width, args.DstBottom = target.y + target.height;
      args.hSrcResource = DXGI_DDI_HRESOURCE(from.object.handle.pDrvPrivate);
      args.SrcSubresource = from_sub;
      args.SrcLeft = source.x, args.SrcTop = source.y, args.SrcRight = source.x + source.width, args.SrcBottom = source.y + source.height;
      args.Rotate = angles[turns];
      HOST_CHECK(dev.dxgi.pfnBlt1(&args) == S_OK);
      compare(to, sub, "a blit of DXGI's", tolerance);

      const UINT layers = std::min(1 + pick(3), std::min(3 - layer, 4 - to_layer));
      copy(to, before);
      expect(to, sub, target, from, from_sub, source, turns, layers);
      draw_layers(to, sub, target, from, from_sub, source, turns, layers);
      for (UINT i = 0; i < to.texels.size(); i++) compare(to, i, "a blit with blit_layers", tolerance);
      m_seen.blits++;
      m_seen.turned += turns != 0;
      m_seen.scaled += scaled;
      m_seen.layers += layers;
   }
   for (const Picture *p : std::initializer_list<const Picture *>{&from, &to, &before}) ddi.pfnDestroyResource(h, p->object.handle);
}

/* Every level of a texture from the one before it */
void Pixels::levels()
{
   static const struct { UINT width, height, mips, layers; } sizes[] = {{64, 64, 7, 1}, {64, 32, 4, 6}, {37, 53, 6, 2}, {5, 90, 7, 3}};
   for (const auto &size : sizes) {
      for (const bool own : {false, true}) {
         Picture p = picture(size.width, size.height, size.mips, size.layers, D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP);
         const ShaderResourceView view = srv(p.object, p.desc);
         if (!own) ddi.pfnGenMips(h, view.handle);
         HOST_CHECK(dev.error == S_OK);
         for (UINT mip = 1; mip < size.mips; mip++) {
            const Place target = {0, 0, p.width(mip), p.height(mip)}, source = {0, 0, p.width(mip - 1), p.height(mip - 1)};
            expect(p, mip, target, p, mip - 1, source, 0, size.layers);
            if (own) draw_layers(p, mip, target, p, mip - 1, source, 0, size.layers);
            for (UINT layer = 0; layer < size.layers; layer++) {
               const UINT sub = layer * size.mips + mip;
               compare(p, sub, own ? "a level with blit_layers" : "GenerateMips", 2);
               p.texels[sub] = read(p, sub); /* the next one comes from what there is */
               m_seen.levels++;
            }
         }
         ddi.pfnDestroyShaderResourceView(h, view.handle);
         ddi.pfnDestroyResource(h, p.object.handle);
      }
   }
}

void Pixels::report() const
{
   printf("PASS: %u blits twice, %u of them turned, %u scaled, %u layers; %u levels; the largest difference to what is calculated is %u\n",
          m_seen.blits, m_seen.turned, m_seen.scaled, m_seen.layers, m_seen.levels, m_largest);
}

}

int main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: %s <Vulkan driver> [seed]\n", argv[0]);
      return 2;
   }
   VulkanConfig config;
   config.library = argv[1];
   vulkan_configure(config);
   host::Adapter adapter;
   Device11 device(adapter);
   HOST_CHECK(!device.state()->native.enabled); /* a driver which executes them has no words */
   hooks.completing = [&](uint64_t) { HOST_CHECK(device.state()->vk.DeviceWaitIdle(device.state()->vkdev) == VK_SUCCESS); };
   {
      Pixels pixels(device, argc > 2 ? atoi(argv[2]) : 1);
      pixels.blits();
      pixels.levels();
      pixels.report();
   }
   return 0;
}
