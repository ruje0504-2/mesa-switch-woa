/* SPDX-License-Identifier: MIT */
#include "nvk_dispatches.h"

#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <fstream>
#include <iterator>

extern "C" {
#include "drf.h"
#include "clb1c0qmd.h"
}

namespace {

enum { ARGUMENTS = 4096, ARGUMENT_BYTES = 16, PART = 1024 };

/* The shaders of meson.build, with as much shared memory as they are built for */
const struct {
   const char *name;
   uint32_t reads, shared, invocations;
} variants[] = {
   {"count", CS_PUSH_FIRST | CS_COUNT | CS_DATA, 0, 8},
   {"group", CS_PUSH_LAST | CS_GROUP | CS_MOVING, 1024, 32},
   {"index", CS_PUSH_ANY | CS_PARAMS | CS_DATA, 0, 16},
   {"pushed", CS_PUSHED, 0, 64},
   {"first", CS_PUSHED | CS_PUSHED_FIRST | CS_PUSH_LAST | CS_COUNT, 0, 4},
   {"several", CS_SEVERAL | CS_PARAMS | CS_PUSH_FIRST | CS_PUSH_LAST | CS_DATA, 0, 1},
   {"plain", CS_PARAMS | CS_DATA, 0, 64},
   {"crowd", CS_CROWD | CS_PUSHED | CS_DATA, 0, 12},
};

uint32_t
push_words(uint32_t reads)
{
   return reads & CS_PUSH_ANY ? ~0u : (reads & CS_PUSH_FIRST ? 1u << 0 | 1u << 3 : 0) |
                                      (reads & CS_PUSH_LAST ? 1u << 29 | 1u << 30 : 0);
}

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

} // namespace

Dispatches::Dispatches(scene *s, const char *spirv_dir, std::mt19937 &rng) : s_(s), vk_(*s->host), rng_(rng)
{
   const VkDescriptorType types[3][5] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
       VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
       VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC},
   };
   const unsigned counts[3] = {5, 3, 1};
   for (unsigned set = 0; set < 3; set++) {
      VkDescriptorSetLayoutBinding bindings[5] = {};
      for (unsigned b = 0; b < counts[set]; b++)
         bindings[b] = {b, types[set][b], b == 4 ? CROWD : set == 2 ? 2u : 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
      VkDescriptorSetLayoutCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
      info.flags = set == 1 ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0;
      info.bindingCount = counts[set];
      info.pBindings = bindings;
      NVK_HOST_VK(vk_.CreateDescriptorSetLayout(vk_.device, &info, nullptr, &layouts_[set]));
   }
   const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(now_.push)};
   VkPipelineLayoutCreateInfo layout = {};
   layout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
   layout.setLayoutCount = 3;
   layout.pSetLayouts = layouts_;
   layout.pushConstantRangeCount = 1;
   layout.pPushConstantRanges = &range;
   NVK_HOST_VK(vk_.CreatePipelineLayout(vk_.device, &layout, nullptr, &layout_));
   const VkDescriptorSetLayout without_pushed[] = {layouts_[0], VK_NULL_HANDLE, layouts_[2]};
   layout.flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
   layout.pSetLayouts = without_pushed;
   NVK_HOST_VK(vk_.CreatePipelineLayout(vk_.device, &layout, nullptr, &partial_layout_));
   layout.flags = 0;
   layout.setLayoutCount = 1;
   layout.pSetLayouts = &layouts_[1];
   NVK_HOST_VK(vk_.CreatePipelineLayout(vk_.device, &layout, nullptr, &pushed_layout_));

   VkCommandBuffer cmd = nvk_host_command_buffer(&vk_, s_->commands);
   nvk_host_begin(&vk_, cmd);
   for (const auto &v : variants) {
      ComputeShader shader = {v.name, v.reads, v.shared, v.invocations,
                              v.reads & CS_SEVERAL ? partial_layout_ :
                              v.reads & CS_PUSHED_FIRST ? pushed_layout_ : layout_, VK_NULL_HANDLE, {}};
      std::ifstream in(std::string(spirv_dir) + "/dispatch_" + shader.name + ".comp.spv", std::ios::binary);
      const std::vector<char> code((std::istreambuf_iterator<char>(in)), {});
      NVK_HOST_CHECK(!code.empty());
      VkShaderModuleCreateInfo module = {};
      module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
      module.codeSize = code.size();
      module.pCode = reinterpret_cast<const uint32_t *>(code.data());
      VkComputePipelineCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
      info.flags = VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR |
                   (shader.reads & CS_GROUP ? VK_PIPELINE_CREATE_DISPATCH_BASE_BIT : 0);
      info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      info.stage.pName = "main";
      info.layout = shader.layout;
      NVK_HOST_VK(vk_.CreateShaderModule(vk_.device, &module, nullptr, &info.stage.module));
      NVK_HOST_VK(vk_.CreateComputePipelines(vk_.device, VK_NULL_HANDLE, 1, &info, nullptr, &shader.pipeline));
      vk_.DestroyShaderModule(vk_.device, info.stage.module, nullptr);
      vk_.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, shader.pipeline);
      shader.probe = nvk_probe_bound_shader(cmd, VK_SHADER_STAGE_COMPUTE_BIT);
      shaders_.push_back(shader);
   }
   NVK_HOST_VK(vk_.EndCommandBuffer(cmd));
   vk_.FreeCommandBuffers(vk_.device, s_->commands, 1, &cmd);

   const VkDescriptorPoolSize sizes[] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, SETS * (1 + CROWD)}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SETS},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, SETS + 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, SETS},
   };
   VkDescriptorPoolCreateInfo pool = {};
   pool.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
   pool.maxSets = SETS + 1;
   pool.poolSizeCount = std::size(sizes);
   pool.pPoolSizes = sizes;
   NVK_HOST_VK(vk_.CreateDescriptorPool(vk_.device, &pool, nullptr, &pool_));
   VkDescriptorSetAllocateInfo allocate = {};
   allocate.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
   allocate.descriptorPool = pool_;
   allocate.descriptorSetCount = 1;
   allocate.pSetLayouts = &layouts_[0];
   for (Set &set : sets_) {
      NVK_HOST_VK(vk_.AllocateDescriptorSets(vk_.device, &allocate, &set.handle));
      write(set, true);
   }
   allocate.pSetLayouts = &layouts_[2];
   NVK_HOST_VK(vk_.AllocateDescriptorSets(vk_.device, &allocate, &several_));
   VkDescriptorBufferInfo infos[2];
   for (unsigned i = 0; i < 2; i++) {
      several_offsets_[i] = i * SCENE_STEP;
      infos[i] = {s_->constants.handle, several_offsets_[i], PART};
   }
   VkWriteDescriptorSet several = {};
   several.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
   several.dstSet = several_;
   several.descriptorCount = 2;
   several.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   several.pBufferInfo = infos;
   vk_.UpdateDescriptorSets(vk_.device, 1, &several, 0, nullptr);

   for (unsigned i = 0; i < 2; i++) {
      VkImageCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
      info.imageType = VK_IMAGE_TYPE_2D;
      info.format = VK_FORMAT_R32_UINT;
      info.extent = {72, 72, 1}; /* up to nine groups of eight in either dimension */
      info.mipLevels = info.arrayLayers = 1;
      info.samples = VK_SAMPLE_COUNT_1_BIT;
      info.usage = VK_IMAGE_USAGE_STORAGE_BIT;
      NVK_HOST_VK(vk_.CreateImage(vk_.device, &info, nullptr, &images_[i]));
      VkMemoryRequirements req;
      vk_.GetImageMemoryRequirements(vk_.device, images_[i], &req);
      VkMemoryAllocateInfo memory = {};
      memory.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
      memory.allocationSize = req.size;
      memory.memoryTypeIndex = __builtin_ctz(req.memoryTypeBits);
      NVK_HOST_VK(vk_.AllocateMemory(vk_.device, &memory, nullptr, &image_memory_[i]));
      NVK_HOST_VK(vk_.BindImageMemory(vk_.device, images_[i], image_memory_[i], 0));
      VkImageViewCreateInfo view = {};
      view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      view.image = images_[i];
      view.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view.format = info.format;
      view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      NVK_HOST_VK(vk_.CreateImageView(vk_.device, &view, nullptr, &views_[i]));
   }
   arguments_ = nvk_host_buffer_create(&vk_, ARGUMENTS * ARGUMENT_BYTES);

   VkQueryPoolCreateInfo queries = {};
   queries.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
   queries.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
   queries.queryCount = QUERIES;
   queries.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
   NVK_HOST_VK(vk_.CreateQueryPool(vk_.device, &queries, nullptr, &query_pool_));
}

Dispatches::~Dispatches()
{
   vk_.DestroyQueryPool(vk_.device, query_pool_, nullptr);
   nvk_host_buffer_finish(&vk_, &arguments_);
   for (unsigned i = 0; i < 2; i++) {
      vk_.DestroyImageView(vk_.device, views_[i], nullptr);
      vk_.DestroyImage(vk_.device, images_[i], nullptr);
      vk_.FreeMemory(vk_.device, image_memory_[i], nullptr);
   }
   vk_.DestroyDescriptorPool(vk_.device, pool_, nullptr);
   for (const ComputeShader &shader : shaders_)
      vk_.DestroyPipeline(vk_.device, shader.pipeline, nullptr);
   vk_.DestroyPipelineLayout(vk_.device, pushed_layout_, nullptr);
   vk_.DestroyPipelineLayout(vk_.device, partial_layout_, nullptr);
   vk_.DestroyPipelineLayout(vk_.device, layout_, nullptr);
   for (VkDescriptorSetLayout layout : layouts_)
      vk_.DestroyDescriptorSetLayout(vk_.device, layout, nullptr);
}

VkDescriptorBufferInfo
Dispatches::uniform(BufferPart &part, unsigned min_bytes)
{
   if (!pick(8)) {
      part = {};
      return {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
   }
   const uint32_t offset = pick(SCENE_SETS) * SCENE_STEP;
   /* Cover all statically accessed vec4s even when the hardware rounds up the range. */
   const uint32_t size = pick(2) ? PART : std::max(min_bytes, 16 + 16 * pick(63));
   part = {s_->constants.address + offset, (size + 255) & ~255u};
   return {s_->constants.handle, offset, size};
}

VkDescriptorBufferInfo
Dispatches::storage(BufferPart &part)
{
   if (!pick(8)) {
      part = {};
      return {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
   }
   const uint32_t offset = pick(32) * PART, size = 256 + 16 * pick(200);
   part = {s_->storage.address + offset, size};
   return {s_->storage.handle, offset, size};
}

void
Dispatches::write(Set &set, bool all)
{
   VkDescriptorBufferInfo infos[4 + CROWD];
   VkWriteDescriptorSet writes[5] = {};
   static const VkDescriptorType types[] = {
      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
   };
   unsigned n = 0;
   for (unsigned b = 0; b < 5; b++) {
      if (!all && pick(2))
         continue;
      writes[n].descriptorCount = 1;
      switch (b) {
      case 0: infos[n] = uniform(set.params); break;
      case 1: infos[n] = storage(set.data); break;
      case 2:
         set.moving = pick(SCENE_SETS) * SCENE_STEP;
         infos[n] = {s_->constants.handle, set.moving, PART};
         break;
      case 3:
         set.moving_null = !pick(6);
         set.moving_data = pick(16) * PART;
         infos[n] = {set.moving_null ? VK_NULL_HANDLE : s_->storage.handle, set.moving_null ? 0 : set.moving_data,
                     set.moving_null ? VK_WHOLE_SIZE : VkDeviceSize(4 * PART)};
         break;
      case 4: { /* the last ones, so that all fit behind the others */
         const unsigned first = all ? 0 : pick(CROWD);
         writes[n].dstArrayElement = first;
         writes[n].descriptorCount = CROWD - first;
         for (unsigned i = first; i < CROWD; i++)
            infos[n + i - first] = uniform(set.crowd[i], 11 * 16); /* through c[10].w */
         break;
      }
      }
      writes[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[n].dstSet = set.handle;
      writes[n].dstBinding = b;
      writes[n].descriptorType = types[b];
      writes[n].pBufferInfo = &infos[n];
      n++;
   }
   vk_.UpdateDescriptorSets(vk_.device, n, writes, 0, nullptr);
}

void
Dispatches::restart()
{
   next_arguments_ = 0;
   invocations_.clear();
   for (Set &set : sets_) {
      if (!pick(3))
         write(set, false);
   }
}

void
Dispatches::begin(VkCommandBuffer cmd)
{
   cmd_ = cmd;
   now_ = {};
   use_layout(layout_);
}

void
Dispatches::bind_shader(const ComputeShader &shader)
{
   vk_.CmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, shader.pipeline);
   now_.shader = &shader;
}

/* What has been bound with another layout is lost.  Push constants aren't,
 * because all have the same. */
void
Dispatches::use_layout(VkPipelineLayout layout)
{
   if (now_.layout == layout)
      return;
   now_.layout = layout;
   std::fill(std::begin(now_.sets), std::end(now_.sets), false);
   now_.descriptors = 0;
}

void
Dispatches::push(unsigned first, unsigned count)
{
   const bool zeros = !pick(4); /* as in the driver's own copy when a command buffer starts */
   for (unsigned i = first; i < first + count; i++) {
      now_.push[i] = !zeros && pick(4) ? 0x1000 * i + pick(3) : 0;
      now_.pushed |= 1u << i;
   }
   vk_.CmdPushConstants(cmd_, layout_, VK_SHADER_STAGE_COMPUTE_BIT, first * 4, count * 4, &now_.push[first]);
}

void
Dispatches::bind_set()
{
   const Set &set = sets_[pick(SETS)];
   uint32_t offsets[2] = {pick(3) * 256, pick(3) * PART};
   if (set.moving_null)
      offsets[1] = 0; /* VK_WHOLE_SIZE cannot be shifted */
   vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, now_.layout, 0, 1, &set.handle, 2, offsets);
   now_.params = set.params;
   now_.data = set.data;
   std::copy(std::begin(set.crowd), std::end(set.crowd), now_.crowd);
   now_.moving = {s_->constants.address + set.moving + offsets[0], PART};
   now_.moving_data = {};
   if (!set.moving_null)
      now_.moving_data = {s_->storage.address + set.moving_data + offsets[1], 4 * PART};
   now_.sets[0] = true;
}

void
Dispatches::bind_several()
{
   uint32_t offsets[2];
   for (unsigned i = 0; i < 2; i++) {
      offsets[i] = pick(4) * SCENE_STEP;
      now_.several[i] = {s_->constants.address + several_offsets_[i] + offsets[i], PART};
   }
   vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, now_.layout, 2, 1, &several_, 2, offsets);
   now_.sets[2] = true;
}

/* A bit for each binding */
void
Dispatches::push_descriptors(unsigned which)
{
   const unsigned view = pick(2);
   VkDescriptorImageInfo image = {VK_NULL_HANDLE, views_[view], VK_IMAGE_LAYOUT_GENERAL};
   VkDescriptorBufferInfo buffers[2];
   VkWriteDescriptorSet writes[3] = {};
   unsigned n = 0;
   for (unsigned b = 0; b < 3; b++) {
      if (!(which >> b & 1))
         continue;
      writes[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[n].dstBinding = b;
      writes[n].descriptorCount = 1;
      switch (b) {
      case 0:
         writes[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
         writes[n].pImageInfo = &image;
         now_.image = nvk_probe_storage_image(views_[view]);
         break;
      case 1:
         buffers[0] = uniform(now_.pushed_params);
         writes[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
         writes[n].pBufferInfo = &buffers[0];
         break;
      case 2:
         buffers[1] = storage(now_.pushed_data);
         writes[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
         writes[n].pBufferInfo = &buffers[1];
         break;
      }
      n++;
   }
   vk_.CmdPushDescriptorSetKHR(cmd_, VK_PIPELINE_BIND_POINT_COMPUTE, now_.layout,
                               now_.layout == pushed_layout_ ? 0 : 1, n, writes);
   now_.descriptors |= which;
}

void
Dispatches::change()
{
   switch (pick(10)) {
   case 0: case 1: bind_shader(shaders_[pick(shaders_.size())]); break;
   case 2: case 3: case 4: {
      const unsigned first = pick(2) ? 0 : pick(32);
      push(first, 1 + pick(std::min(32 - first, 8u)));
      break;
   }
   case 5: case 6:
      if (now_.layout != pushed_layout_)
         bind_set();
      break;
   case 7:
      if (now_.layout != pushed_layout_)
         bind_several();
      break;
   case 8:
      if (now_.layout != partial_layout_)
         push_descriptors(1 + pick(7));
      break;
   case 9: /* the same again */
      if (now_.pushed & 1)
         vk_.CmdPushConstants(cmd_, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, now_.push);
      if (now_.shader)
         bind_shader(*now_.shader);
      break;
   }
}

void
Dispatches::begin_query()
{
   if (invocations_.size() == QUERIES)
      return;
   vk_.CmdResetQueryPool(cmd_, query_pool_, invocations_.size(), 1);
   vk_.CmdBeginQuery(cmd_, query_pool_, invocations_.size(), 0);
   invocations_.push_back(0);
   counting_ = true;
   includes_indirect_ = false;
}

void
Dispatches::end_query()
{
   if (!counting_)
      return;
   vk_.CmdEndQuery(cmd_, query_pool_, invocations_.size() - 1);
   counting_ = false;
   queries++;
   if (includes_indirect_)
      indirect_queries++;
}

std::string
Dispatches::check_queries() const
{
   for (uint32_t i = 0; i < invocations_.size(); i++) {
      uint64_t result[2] = {};
      const VkResult r = vk_.GetQueryPoolResults(vk_.device, query_pool_, i, 1, sizeof(result), result, sizeof(result),
                                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
      if (r != VK_SUCCESS || !result[1])
         return text("query %u is not available", i);
      if (result[0] != invocations_[i])
         return text("query %u counted %llu invocations instead of %llu", i, (unsigned long long)result[0],
                     (unsigned long long)invocations_[i]);
   }
   return "";
}

ExpectedDispatch
Dispatches::dispatch(bool require_nonzero_direct)
{
   if (!now_.shader)
      bind_shader(shaders_[pick(shaders_.size())]);
   const uint32_t reads = now_.shader->reads;
   use_layout(now_.shader->layout);
   if (push_words(reads) & ~now_.pushed)
      push(0, 32);
   if ((reads & (CS_PARAMS | CS_MOVING | CS_DATA | CS_CROWD)) && !now_.sets[0])
      bind_set();
   if ((reads & CS_PUSHED) && now_.descriptors != 7)
      push_descriptors(7);
   if ((reads & CS_SEVERAL) && !now_.sets[2])
      bind_several();

   ExpectedDispatch d;
   d.state = now_;
   for (uint32_t &n : d.groups)
      n = pick(3) ? 1 + pick(9) : 1;
   if (!require_nonzero_direct && !pick(40))
      d.groups[pick(3)] = 0;
   if (counting_)
      invocations_.back() += (uint64_t)now_.shader->invocations * d.groups[0] * d.groups[1] * d.groups[2];
   if (!require_nonzero_direct && next_arguments_ < ARGUMENTS && !pick(4)) {
      d.indirect = true;
      if (counting_)
         includes_indirect_ = true;
      const uint32_t offset = next_arguments_++ * ARGUMENT_BYTES;
      memcpy(static_cast<char *>(arguments_.map) + offset, d.groups, sizeof(d.groups));
      vk_.CmdDispatchIndirect(cmd_, arguments_.handle, offset);
      indirect++;
      return d;
   }
   direct++;
   if ((reads & CS_GROUP) && pick(3)) {
      for (uint32_t &n : d.base)
         n = pick(4);
      vk_.CmdDispatchBase(cmd_, d.base[0], d.base[1], d.base[2], d.groups[0], d.groups[1], d.groups[2]);
   } else {
      vk_.CmdDispatch(cmd_, d.groups[0], d.groups[1], d.groups[2]);
   }
   return d;
}

std::string
Dispatches::check(const ExpectedDispatch &want, const uint32_t *qmd, StreamBindings &bindings) const
{
   const ComputeState &state = want.state;
   const ComputeShader &shader = *state.shader;
   const nvk_probe_shader &probe = shader.probe;
   if (NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, PROGRAM_OFFSET) != probe.program)
      return text("the program is not %s", shader.name);
   const uint32_t groups[3] = {
      uint32_t(NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CTA_RASTER_WIDTH)),
      uint32_t(NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CTA_RASTER_HEIGHT)),
      uint32_t(NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CTA_RASTER_DEPTH)),
   };
   if (memcmp(groups, want.groups, sizeof(groups)))
      return text("%u %u %u groups instead of %u %u %u", groups[0], groups[1], groups[2], want.groups[0],
                  want.groups[1], want.groups[2]);
   if (NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, SHARED_MEMORY_SIZE) != shader.shared)
      return text("%u bytes of shared memory instead of %u",
                  (unsigned)NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, SHARED_MEMORY_SIZE), shader.shared);

   /* What it reads directly from the root table */
   std::string wrong;
   const uint32_t push = nvk_probe_root_push(), base = nvk_probe_root_base_group(),
                  count = nvk_probe_root_group_count();
   uint32_t pushes_read = 0, others_read = 0;
   const bool listed = stream_root_reads(probe, [&](uint32_t offset, uint32_t bytes) {
      for (uint32_t b = offset & ~3u; b < offset + bytes; b += 4) {
         uint32_t expect;
         const char *what;
         if (b >= push && b < push + sizeof(state.push)) {
            pushes_read |= 1u << (b - push) / 4;
            expect = state.push[(b - push) / 4];
            what = "push constant";
         } else if (b >= base && b < base + 12) {
            others_read |= CS_GROUP;
            expect = want.base[(b - base) / 4];
            what = "base group";
         } else if (b >= count && b < count + 12) {
            others_read |= CS_COUNT;
            expect = want.groups[(b - count) / 4];
            what = "number of groups";
         } else {
            continue;
         }
         const uint32_t got = bindings.root_word(probe.group, b);
         if (got != expect && wrong.empty())
            wrong = text("%s at %x is %x instead of %x", what, b, got, expect);
      }
   });
   if (!listed)
      return text("%s has no listing", shader.name);
   if ((push_words(shader.reads) & ~pushes_read) || (shader.reads & (CS_GROUP | CS_COUNT) & ~others_read))
      return text("%s was compiled without some of what it reads", shader.name);

   const unsigned pushed = shader.reads & CS_PUSHED_FIRST ? 0 : 1;
   const auto buffer = [&](unsigned set, unsigned binding, const BufferPart &part, unsigned element = 0,
                           unsigned dynamic_before = 0) {
      const VkDescriptorSetLayout layout = layouts_[shader.reads & CS_PUSHED_FIRST ? 1 : set];
      const StreamUbo u = bindings.ubo(probe, layout, set, binding, element, dynamic_before);
      if (wrong.empty() && !u.read)
         wrong = text("set %u binding %u is not read", set, binding);
      /* A null descriptor may have an offset. */
      if (wrong.empty() && (u.size != part.size || (u.size && u.address != part.address)))
         wrong = text("set %u binding %u[%u] (%s) is %llx size %x instead of %llx size %x", set, binding, element,
                      u.promoted ? "slot" : "memory", (unsigned long long)u.address, u.size,
                      (unsigned long long)part.address, part.size);
   };
   if (shader.reads & CS_PARAMS)
      buffer(0, 0, state.params);
   if (shader.reads & CS_DATA)
      buffer(0, 1, state.data);
   if (shader.reads & CS_MOVING) {
      buffer(0, 2, state.moving);
      buffer(0, 3, state.moving_data);
   }
   for (unsigned i = 0; i < CROWD && (shader.reads & CS_CROWD); i++)
      buffer(0, 4, state.crowd[i], i);
   if (shader.reads & CS_PUSHED) {
      buffer(pushed, 1, state.pushed_params);
      buffer(pushed, 2, state.pushed_data);
      const uint32_t image = bindings.set_word(probe, pushed, nvk_probe_binding_offset(layouts_[1], 0, 0));
      if (wrong.empty() && image != state.image)
         wrong = text("the image is %x instead of %x", image, state.image);
   }
   for (unsigned i = 0; i < 2 && (shader.reads & CS_SEVERAL); i++)
      buffer(2, 0, state.several[i], i, 2);
   bindings.check_data(probe);
   if (!wrong.empty())
      wrong += text(" (%s%s)", shader.name, want.indirect ? ", indirect" : "");
   return wrong;
}
