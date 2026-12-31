/* SPDX-License-Identifier: MIT */
#include "nvk_internal.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>

extern "C" {
#include "drf.h"
#include "clb197.h"
#include "clb1c0.h"
#include "clb1c0qmd.h"
}

namespace {

enum : uint32_t {
   UNWRITTEN = 0xf1f1f1f1, /* what NVK_DEBUG=trash_memory leaves in upload memory */
   PUSH_BYTES = 256,
};

const VkShaderStageFlagBits graphics_stages[] = {
   VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
};

template <typename... Args> void
append(std::string &text, const char *format, Args... args)
{
   char piece[240];
   snprintf(piece, sizeof(piece), format, args...);
   text += piece;
}

} // namespace

InternalPipelines::InternalPipelines(nvk_host &vk)
   : vk_(vk), pool_(nvk_host_command_pool(&vk))
{
   nvk_watch_pipelines(vk_.device, [](void *self, const nvk_watch_pipeline *p) {
      static_cast<InternalPipelines *>(self)->add(*p);
   }, this);
}

InternalPipelines::~InternalPipelines()
{
   nvk_unwatch_pipelines(vk_.device);
   vk_.DestroyCommandPool(vk_.device, pool_, nullptr);
}

void
InternalPipelines::add(const nvk_watch_pipeline &pipeline)
{
   InternalPipeline p;
   p.name = pipeline.name;
   p.graphics = pipeline.bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
   nvk_probe_binding bindings[32];
   const uint32_t count = nvk_probe_layout_bindings(pipeline.layout, 0, bindings, std::size(bindings));
   for (uint32_t b = 0; b < std::min<size_t>(count, std::size(bindings)); b++) {
      if (pipeline.bindings >> b & 1)
         p.bindings[b] = bindings[b];
   }

   VkCommandBuffer cmd = nvk_host_command_buffer(&vk_, pool_);
   nvk_host_begin(&vk_, cmd);
   vk_.CmdBindPipeline(cmd, pipeline.bind_point, pipeline.handle);
   const auto shader = [&](VkShaderStageFlagBits stage) {
      InternalShader s = {stage, nvk_probe_bound_shader(cmd, stage), {}};
      if (!stream_root_reads(s.probe, [&](uint32_t offset, uint32_t bytes) {
             for (uint32_t b = offset & ~3u; b < offset + bytes; b += 4)
                s.root_reads.insert(b);
             if (!nvk_probe_root_read_known(&s.probe, offset, bytes))
                error = p.name + " reads the root table behind the driver's back";
          }))
         error = p.name + " has no listing";
      p.shaders.push_back(s);
   };
   if (!p.graphics)
      shader(VK_SHADER_STAGE_COMPUTE_BIT);
   for (VkShaderStageFlagBits stage : graphics_stages) {
      if (p.graphics && (pipeline.stages & stage))
         shader(stage);
   }
   NVK_HOST_VK(vk_.EndCommandBuffer(cmd));
   vk_.FreeCommandBuffers(vk_.device, pool_, 1, &cmd);
   pipelines_.push_back(p);
}

const InternalPipeline *
InternalPipelines::compute(uint32_t program)
{
   for (const InternalPipeline &p : pipelines_) {
      if (!p.graphics && p.shaders[0].probe.program == program)
         return &p;
   }
   nvk_probe_shader probe;
   if (!nvk_probe_query_copy_shader(vk_.device, &probe) || probe.program != program)
      return nullptr;
   if (query_copy_.shaders.empty()) {
      /* It has no listing, but only has push constants. */
      query_copy_.name = "copy of queries";
      query_copy_.shaders.push_back({VK_SHADER_STAGE_COMPUTE_BIT, probe, {}});
      for (uint32_t b = 0; b < 56; b += 4)
         query_copy_.shaders[0].root_reads.insert(nvk_probe_root_push() + b);
   }
   return &query_copy_;
}

const InternalPipeline *
InternalPipelines::graphics(const StreamModel &model) const
{
   for (const InternalPipeline &p : pipelines_) {
      bool same = p.graphics;
      for (const InternalShader &s : p.shaders) {
         const unsigned stage = s.stage == VK_SHADER_STAGE_VERTEX_BIT ? 1 : s.stage == VK_SHADER_STAGE_GEOMETRY_BIT ? 4 : 5;
         same &= model.reg3d(NVB197_SET_PIPELINE_PROGRAM(stage)) == s.probe.program;
      }
      if (same)
         return &p;
   }
   return nullptr;
}

std::string
InternalPipelines::descriptor(VkDescriptorType type, const uint32_t *words, const StreamModel &model, bool graphics,
                              const AddressName &name)
{
   std::string text;
   const auto pool = [&](uint32_t method_hi) {
      const auto reg = [&](uint32_t m) { return graphics ? model.reg3d(m) : model.regcs(m); };
      return (uint64_t)(reg(method_hi) & 0xff) << 32 | reg(method_hi + 4);
   };
   const auto entry = [&](uint32_t method_hi, uint32_t index) {
      return static_cast<const uint32_t *>(nvk_stream_map(pool(method_hi) + index * 32, 32));
   };
   const bool image = type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                      type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                      type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;
   if (words[0] == UNWRITTEN)
      return "unwritten";
   if (image) {
      const uint32_t *header = entry(NVB197_SET_TEX_HEADER_POOL_A, words[0] & 0xfffff);
      if (!header)
         return "no image header";
      /* The address depends on what else is in memory, the rest doesn't. */
      static const uint32_t address_bits[8] = {0xffffffff, 0xffffffe0, 0xffffffe0, 0xfffffe00, 0xfffffe00};
      const uint32_t low = address_bits[header[2] >> 21 & 7];
      const std::string at = name((uint64_t)(header[2] & 0xffff) << 32 | (header[1] & low));
      append(text, "image %s", at.empty() ? "internal" : at.c_str());
      append(text, " %x %x %x %x %x %x %x %x", header[0], header[1] & ~low, header[2] >> 16, header[3], header[4],
             header[5], header[6], header[7]);
   }
   if (type == VK_DESCRIPTOR_TYPE_SAMPLER || type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
      const uint32_t *sampler = entry(NVB197_SET_TEX_SAMPLER_POOL_A, words[0] >> 20);
      if (!sampler)
         return "no sampler header";
      text += " sampler";
      for (unsigned i = 0; i < 8; i++)
         append(text, " %x", sampler[i]);
   }
   if (type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
      const std::string at = name((uint64_t)words[1] << 32 | words[0]);
      append(text, "buffer %s size %x", at.empty() ? "internal" : at.c_str(), words[2]);
   }
   return text;
}

std::string
InternalPipelines::inputs(const InternalPipeline &p, const StreamModel &model, StreamBindings &bindings,
                          const AddressName &name)
{
   std::string text;
   const uint32_t push = nvk_probe_root_push();
   for (const InternalShader &s : p.shaders) {
      text += s.stage == VK_SHADER_STAGE_FRAGMENT_BIT ? "  fragment shader\n" : s.stage == VK_SHADER_STAGE_VERTEX_BIT ?
              "  vertex shader\n" : "  shader\n";
      for (auto r = s.root_reads.begin(); r != s.root_reads.end(); r++) {
         if (*r < push || *r >= push + PUSH_BYTES)
            continue; /* the callers know the rest */
         const uint32_t low = bindings.root_word(s.probe.group, *r);
         if (!p.graphics && low == UNWRITTEN)
            error = p.name + " reads push constants which nobody has written";
         append(text, "    push %x = ", *r - push);
         const auto next = std::next(r);
         if (!(*r & 4) && next != s.root_reads.end() && *next == *r + 4) {
            const uint64_t address = (uint64_t)bindings.root_word(s.probe.group, *next) << 32 | low;
            const std::string at = name(address);
            if (!at.empty() || nvk_stream_mapped(address, address + 1)) {
               text += (at.empty() ? "internal" : at) + "\n";
               r = next;
               continue;
            }
         }
         append(text, "%x\n", low);
      }
      if (p.bindings.empty() ||
          (nvk_probe_set_slot(&s.probe, 0) < 0 && !s.root_reads.count(nvk_probe_root_set(0))))
         continue;
      for (const auto &[index, b] : p.bindings) {
         for (uint32_t i = 0; i < b.count; i++) {
            uint32_t words[4] = {};
            for (uint32_t w = 0; w < std::max(b.stride / 4, 1u) && w < 4; w++)
               words[w] = bindings.set_word(s.probe, 0, b.offset + i * b.stride + w * 4);
            append(text, "    binding %u[%u]: ", index, i);
            text += descriptor(b.type, words, model, p.graphics, name) + "\n";
         }
      }
   }
   return text;
}

std::string
describe_qmd(const uint32_t *qmd, const AddressName &name)
{
   std::string text = "  description";
   for (uint32_t w = 0; w < 64; w++) {
      const bool cbuf = w >= 29 && w < 29 + 2 * 8;
      if (w == 8 || w == 12 || w == 13 || cbuf || !qmd[w])
         continue; /* program, groups, buffers */
      append(text, " %u:%x", w, w == 20 ? qmd[w] & ~0xffu : qmd[w]); /* there: which buffers */
   }
   text += "\n~  buffers";
   for (uint32_t c = 0; c < 8; c++) {
      if (!NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_VALID(c)))
         continue;
      const uint64_t address = (uint64_t)NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_UPPER(c)) << 32 |
                               NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_LOWER(c));
      const std::string at = name(address);
      append(text, " %u: %s size %x", c, at.empty() ? "internal" : at.c_str(),
             (uint32_t)NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_SIZE(c)));
   }
   return text + "\n";
}
