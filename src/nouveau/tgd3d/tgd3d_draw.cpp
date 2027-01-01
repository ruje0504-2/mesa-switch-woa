/* SPDX-License-Identifier: MIT
 *
 * Draws and clears. Bound D3D state becomes Vulkan dynamic state; there are
 * no pipeline objects to build, look up or compile at draw time.
 */
#include "tgd3d.h"
#include "gm20b/native.h"
#include "gm20b/tgd3d_gm20b_shader.h"
#include "vulkan/util/vk_internal_exts.h"

#include <algorithm>
#include <cmath>
#include <string.h>
#include <type_traits>

namespace tgd3d {

/* Fills the bindings of SET_TEX and SET_TBUF for direct bindings. */
static void direct_texture_bindings(const Device *dev, std::vector<VkDescriptorSetLayoutBinding> *bindings)
{
   for (uint32_t stage = 0; stage < GRAPHICS_STAGE_COUNT; stage++) {
      const VkShaderStageFlags flags = graphics_stage_flag(stage);
      if (direct_srv_binding(dev, stage, dev->directSrvs) > NVK_TGD3D_MAX_HANDLES)
         break;
      /* Handles are found by position, so no stage may leave a gap. */
      for (uint32_t i = D3D_SAMPLER_SLOTS; i-- > 0;)
         bindings[SET_TEX].push_back({direct_sampler_binding(dev, stage, i), VK_DESCRIPTOR_TYPE_SAMPLER,
                                      1, flags, nullptr});
      for (uint32_t i = 0; i < dev->directSrvs; i++)
         bindings[SET_TEX].push_back({direct_srv_binding(dev, stage, i), VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                      1, flags, nullptr});
      if (!dev->caps->graphicsStageSupported(stage))
         continue;
      for (const bool buffer : {true, false})
         for (uint32_t i = dev->directSrvs; i < D3D_SRV_SLOTS; i++)
            bindings[SET_TBUF].push_back({indirect_srv_binding(stage, i, buffer),
                                          buffer ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER :
                                                   VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                          1, flags, nullptr});
   }
}

HRESULT device_layouts_create(Device *dev)
{
   const VulkanCaps &caps = *dev->caps;
   /* Five stages with 16 samplers and 32 SRVs fit, or, without domain shaders,
    * all 16 textures of three kinds which a Direct3D 9 shader may name. The
    * application has to use more than 32 SRVs in a stage to leave this path. */
   if (dev->vk.Binding.owner)
      dev->directSrvs = dev->interfaceVersion == D3D9_RUNTIME_INTERFACE ? D3D9_SRV_SLOTS : 32;
   std::vector<VkDescriptorSetLayoutBinding> bindings[SET_GRAPHICS_UAV + 1];
   try {
      bindings[SET_CB].reserve(GRAPHICS_STAGE_COUNT * caps.cbSlots);
      bindings[SET_TEX].reserve(GRAPHICS_STAGE_COUNT * SET1_STRIDE);
      bindings[SET_TBUF].reserve(2 * GRAPHICS_STAGE_COUNT * D3D_SRV_SLOTS);
      bindings[SET_GRAPHICS_UAV].reserve((2 + __builtin_popcount(caps.graphicsUavStages)) * caps.graphicsUavSlots);
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
   for (uint32_t slot = 0; slot < caps.graphicsUavSlots; ++slot) {
      for (auto type : {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER})
         bindings[SET_GRAPHICS_UAV].push_back({graphics_uav_binding(0, slot, type), type, 1, caps.graphicsUavStages, nullptr});
   }
   for (uint32_t stage = 0; stage < GRAPHICS_STAGE_COUNT; stage++) {
      if (!caps.graphicsStageSupported(stage))
         continue;
      const VkShaderStageFlags flags = graphics_stage_flag(stage);
      if (flags & caps.graphicsUavStages) {
         for (uint32_t slot = 0; slot < caps.graphicsUavSlots; ++slot) {
            const auto type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            bindings[SET_GRAPHICS_UAV].push_back({graphics_uav_binding(stage, slot, type), type, 1, flags, nullptr});
         }
      }
      for (uint32_t i = 0; i < caps.cbSlots; i++)
         bindings[SET_CB].push_back({stage * caps.cbSlots + i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                     1, flags, nullptr});
      if (dev->directSrvs)
         continue;
      for (uint32_t i = 0; i < D3D_SAMPLER_SLOTS; i++)
         bindings[SET_TEX].push_back({stage * SET1_STRIDE + i, VK_DESCRIPTOR_TYPE_SAMPLER, 1, flags,
                                      nullptr});
      for (uint32_t i = 0; i < D3D_SRV_SLOTS; i++) {
         bindings[SET_TEX].push_back({stage * SET1_STRIDE + D3D_SAMPLER_SLOTS + i,
                                      VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, flags, nullptr});
         bindings[SET_TBUF].push_back({stage * D3D_SRV_SLOTS + i,
                                       VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1, flags, nullptr});
      }
   }
   if (dev->directSrvs)
      direct_texture_bindings(dev, bindings);
   const nvk_tgd3d_handle_set_info handles = {VK_STRUCTURE_TYPE_NVK_TGD3D_HANDLE_SET_INFO_MESA};
   for (uint32_t set = 0; set < caps.graphicsSetCount(); set++) {
      VkDescriptorSetLayoutCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      /* An immutable set snapshot fits all 3 x 14 D3D10 constant buffers.
       * NVK's push descriptor limit is 32, below that DDI requirement, but
       * its private interface takes all of them. */
      if (set == SET_CB && dev->vk.Binding.owner)
         info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
      if (set == SET_TEX && dev->directSrvs)
         info.pNext = &handles;
      info.bindingCount = (uint32_t)bindings[set].size();
      info.pBindings = bindings[set].data();
      const VkResult result = dev->vk.CreateDescriptorSetLayout(dev->vkdev, &info, nullptr, &dev->setLayouts[set]);
      if (result != VK_SUCCESS) return resource_result(result);
   }
   VkPipelineLayoutCreateInfo info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   info.setLayoutCount = caps.graphicsSetCount();
   info.pSetLayouts = dev->setLayouts;
   VkResult result = dev->vk.CreatePipelineLayout(dev->vkdev, &info, nullptr, &dev->pipelineLayout);
   if (result != VK_SUCCESS) return resource_result(result);

   /* Direct3D 10 default sampler for a slot the application left empty. */
   VkSamplerCreateInfo sampler = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
   sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
   sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
   sampler.addressModeU = sampler.addressModeV = sampler.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   sampler.maxAnisotropy = 1.0f;
   sampler.maxLod = VK_LOD_CLAMP_NONE;
   sampler.compareOp = VK_COMPARE_OP_NEVER;
   result = dev->vk.CreateSampler(dev->vkdev, &sampler, nullptr, &dev->defaultSampler);
   if (result != VK_SUCCESS) return resource_result(result);
   if (dev->directSrvs)
      dev->defaultSamplerHandle = dev->vk.Binding.get_sampler_handle(dev->defaultSampler);
   dev->native.enabled = dev->directSrvs && dev->vk.Native.owner == dev->vkdev && caps.cbSlots == D3D_CB_SLOTS;
   dev->native.batch = dev->vk.NativeBatch;
   /* Without memory for the commands they go into that of NVK. */
   if (dev->native.enabled && dev->vk.NativeCommands)
      dev->native.copies = dev->commands.create() && dev->vk.NativeCopies;
   dev->ownMemory = runtime_memory_usable(dev);
   /* The queue has a context which has been created here, and fences of the
    * runtime's say when anything on it is over. */
   nvk_tgd3d_native_queue queue = {};
   if (dev->commands.usable() && dev->vk.NativeSubmit && dev->runtimeQueueAccepted &&
       dev->runtimeFenceOwners[0].token && (dev->runtimeIngress || dev->oneContext) &&
       dev->vk.Native.get_queue(dev->queue, &queue) && queue.context && queue.address && queue.work)
      dev->nativeQueue = queue;
   return S_OK;
}

void device_layouts_destroy(Device *dev)
{
   dev->commands.destroy();
   if (dev->defaultSampler)
      dev->vk.DestroySampler(dev->vkdev, dev->defaultSampler, nullptr);
   if (dev->pipelineLayout)
      dev->vk.DestroyPipelineLayout(dev->vkdev, dev->pipelineLayout, nullptr);
   for (auto &layout : dev->setLayouts)
      if (layout)
         dev->vk.DestroyDescriptorSetLayout(dev->vkdev, layout, nullptr);
}

/* ------------------------------------------------------------------ */

VkDescriptorSet descriptor_set_alloc(Device *dev, uint32_t set)
{
   return alloc_descriptor_snapshot(dev, dev->setLayouts[set]);
}

VkDescriptorSet alloc_descriptor_snapshot(Device *dev, VkDescriptorSetLayout layout)
{
   if (FAILED(dev->lost))
      return VK_NULL_HANDLE;
   for (int attempt = 0; attempt < 2; attempt++) {
      if (!dev->framePools.empty()) {
         VkDescriptorSetAllocateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
         info.descriptorPool = dev->framePools.back();
         info.descriptorSetCount = 1;
         info.pSetLayouts = &layout;
         VkDescriptorSet handle = VK_NULL_HANDLE;
         const VkResult result = dev->vk.AllocateDescriptorSets(dev->vkdev, &info, &handle);
         if (result == VK_SUCCESS)
            return handle;
         if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) {
            TG_ERROR(dev, resource_result(result));
            return VK_NULL_HANDLE;
         }
         if (attempt == 1)
            break;
      }
      VkDescriptorPool pool = VK_NULL_HANDLE;
      if (!dev->freePools.empty()) {
         pool = dev->freePools.back();
         dev->freePools.pop_back();
      } else {
         enum { SETS = 64 };
         const VkDescriptorPoolSize sizes[] = {
            {VK_DESCRIPTOR_TYPE_SAMPLER, SETS * GRAPHICS_STAGE_COUNT * D3D_SAMPLER_SLOTS},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SETS * GRAPHICS_STAGE_COUNT * D3D_SRV_SLOTS},
            {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 8 * GRAPHICS_STAGE_COUNT * D3D_SRV_SLOTS},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, SETS * GRAPHICS_STAGE_COUNT * D3D_CB_SLOTS},
            {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 8 * D3D_UAV_SLOTS},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8 * D3D_UAV_SLOTS},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8 * D3D_UAV_SLOTS},
         };
         VkDescriptorPoolCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
         info.maxSets = 2 * SETS + 8;
         info.poolSizeCount = dev->caps && (dev->caps->compute || dev->caps->graphicsUavSlots) ? std::size(sizes) : 4;
         info.pPoolSizes = sizes;
         const VkResult result = dev->vk.CreateDescriptorPool(dev->vkdev, &info, nullptr, &pool);
         if (result != VK_SUCCESS) {
            TG_ERROR(dev, resource_result(result));
            return VK_NULL_HANDLE;
         }
      }
      dev->framePools.push_back(pool);
   }
   TG_ERROR(dev, E_OUTOFMEMORY);
   return VK_NULL_HANDLE;
}

bool srv_matches(uint8_t kind, const View *view)
{
   /* dxbc_spv::ir::ResourceKind: 0-2 buffers, 3/4 1D, 5/6 2D,
    * 7/8 multisampled 2D, 9/10 cube, 11 3D. */
   const bool buffer = view->res->kind == ResKind::Buffer;
   if (kind <= 2)
      return buffer;
   if (buffer || view->res->kind != ResKind::Image)
      return false;
   switch (view->info.viewType) {
   case VK_IMAGE_VIEW_TYPE_1D: return kind == 3 || kind == 4;
   case VK_IMAGE_VIEW_TYPE_2D:
      return view->res->samples == VK_SAMPLE_COUNT_1_BIT ? kind == 5 || kind == 6 :
                                                         kind == 7 || kind == 8;
   case VK_IMAGE_VIEW_TYPE_CUBE: return kind == 9;
   case VK_IMAGE_VIEW_TYPE_3D: return kind == 11;
   default: return false;
   }
}

/* Makes what a shader reads in these slots of a word usable: initial layout of
 * images, unless a draw of this command buffer has read them before, and
 * ordering after an earlier write. May end the current render pass. Returns
 * whether one of them is the depth target. */
[[gnu::noinline]]
static bool read_slots(Device *dev, const StageBindings &stage, uint32_t word, uint32_t slots, uint32_t fresh)
{
   const Resource *depth = dev->dsv ? dev->dsv->res : nullptr;
   bool sampled = false;
   for (; slots; slots &= slots - 1) {
      const uint32_t bit = __builtin_ctz(slots);
      View *view = stage.srv[word * 32 + bit];
      if (!view)
         continue;
      Resource *res = view->res;
      if (res->kind == ResKind::Image) {
         if (fresh >> bit & 1)
            image_read(dev, res->storage);
         if (res->storage.writeSerial > dev->barrierSerial)
            command_barrier(dev);
         sampled |= res == depth;
      } else if (res->kind == ResKind::Buffer) {
         buffer_use(dev, res);
      }
   }
   return sampled;
}

/* For everything the bound shaders read, before a pass begins or in one where
 * every draw has to look at it. */
[[nodiscard]] static bool prepare_reads(Device *dev)
{
   bool sampled = false;
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
      StageBindings &stage = dev->stage[s];
      memset(stage.srvChecked, 0, sizeof(stage.srvChecked));
      for (uint32_t word = 0; stage.shader && word < stage.shader->srvWords; word++) {
         stage.srvChecked[word] = stage.shader->srvMask[word];
         sampled |= read_slots(dev, stage, word, stage.srvChecked[word], ~0u);
      }
   }
   return sampled;
}

/* The same if the pass is ready. Then nothing but its targets gets written,
 * and a draw of this command buffer has used the slots which are not dirty,
 * see bind_textures_direct(). So only new textures are left to look at, and
 * whether one is a target in the slots which no draw of the pass has read.
 * If that ends the pass, enter_pass() looks at everything for the next one. */
static inline void prepare_new_reads(Device *dev)
{
   bool sampled = !dev->directSrvs && prepare_reads(dev);
   uint32_t stages = dev->directSrvs ? dev->dirty >> DIRTY_SHADERS_SHIFT | dev->dirty >> DIRTY_TEXTURES_SHIFT : 0;
   stages &= (1u << GRAPHICS_STAGE_COUNT) - 1;
   for (; stages; stages &= stages - 1) {
      StageBindings &stage = dev->stage[__builtin_ctz(stages)];
      const Shader *shader = stage.shader;
      for (uint32_t word = 0; shader && word < shader->srvWords; word++) {
         const uint32_t reads = shader->srvMask[word], fresh = stage.srvDirty[word];
         const uint32_t slots = reads & (fresh | ~stage.srvChecked[word]);
         if (!slots)
            continue;
         stage.srvChecked[word] |= reads;
         sampled |= read_slots(dev, stage, word, slots, fresh);
      }
   }
   if (dev->rendering)
      dev->depthSampled |= sampled;
}

/* The SRV slots beyond the reach of handles, in an ordinary set. */
static bool bind_indirect_srvs(Device *dev, VkCommandBuffer cmd)
{
   constexpr uint32_t max = GRAPHICS_STAGE_COUNT * D3D_SRV_SLOTS;
   auto &writes = dev->descriptorWrites;
   auto &images = dev->descriptorImages;
   auto &buffers = dev->descriptorBuffers;
   writes.clear(); images.clear(); buffers.clear();
   try {
      writes.reserve(max); images.reserve(max); buffers.reserve(max); /* never reallocated below */
   } catch (const std::bad_alloc &) {
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
      return false;
   }
   VkDescriptorSet set = descriptor_set_alloc(dev, SET_TBUF);
   if (!set)
      return false;
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
      const StageBindings &stage = dev->stage[s];
      const Shader *shader = stage.shader;
      for (uint32_t slot = dev->directSrvs; shader && slot < D3D_SRV_SLOTS; slot++) {
         if (!shader->reads_srv(slot))
            continue;
         const uint8_t kind = shader->srvKind[slot];
         const bool buffer = shader->srvBufferMask[slot / 32] >> (slot % 32) & 1;
         View *view = stage.srv[slot];
         if (view && !srv_matches(kind, view))
            view = nullptr;
         VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
         write.dstSet = set;
         write.dstBinding = indirect_srv_binding(s, slot, buffer);
         write.descriptorCount = 1;
         if (buffer) {
            buffers.push_back(view ? view_get_buffer(view) : VK_NULL_HANDLE);
            write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            write.pTexelBufferView = &buffers.back();
            if (view && !buffers.back())
               return false;
         } else {
            images.push_back({VK_NULL_HANDLE, view ? view_get(view, srv_arrayed(kind)) : VK_NULL_HANDLE,
                              VK_IMAGE_LAYOUT_GENERAL});
            write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            write.pImageInfo = &images.back();
            if (view && !images.back().imageView)
               return false;
         }
         writes.push_back(write);
      }
   }
   dev->vk.UpdateDescriptorSets(dev->vkdev, (uint32_t)writes.size(), writes.data(), 0, nullptr);
   dev->vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->pipelineLayout,
                                 SET_TBUF, 1, &set, 0, nullptr);
   dev->texelBufferSet = set;
   return true;
}

/* A handle stays in the command buffer until another one takes its place, so
 * a draw only has to look at the slots which changed since the last draw that
 * read them. */
static bool bind_textures_direct(Device *dev, VkCommandBuffer cmd)
{
   const uint32_t direct = dev->directSrvs;
   bool indirect = false;
   {
      HandleWriter out(dev, cmd);
      for (uint32_t dirty = dev->dirty & DIRTY_TEXTURES; dirty; dirty &= dirty - 1) {
         const uint32_t s = __builtin_ctz(dirty) - DIRTY_TEXTURES_SHIFT;
         StageBindings &stage = dev->stage[s];
         const Shader *shader = stage.shader;
         if (!shader)
            continue;
         for (uint32_t mask = stage.samplerDirty & shader->samplerMask; mask;) {
            const uint32_t slot = 31 - __builtin_clz(mask); /* in ascending order of bindings */
            const Sampler *sampler = stage.sampler[slot];
            mask &= ~(1u << slot);
            out.set(direct_sampler_binding(dev, s, slot), sampler ? sampler->handle : dev->defaultSamplerHandle);
         }
         stage.samplerDirty &= ~shader->samplerMask;
         for (uint32_t word = 0; word < shader->srvWords; word++) {
            const uint32_t slots = stage.srvDirty[word] & shader->srvMask[word];
            if (!slots)
               continue;
            uint32_t mask = slots;
            for (; mask; mask &= mask - 1) {
               const uint32_t slot = word * 32 + __builtin_ctz(mask);
               if (slot >= direct) {
                  indirect = true;
                  break;
               }
               const uint8_t kind = stage.srvKind[slot] = shader->srvKind[slot];
               uint32_t handle;
               if (!view_get_handle(stage.srv[slot], kind, &handle))
                  return false;
               out.set(direct_srv_binding(dev, s, slot), handle);
            }
            const uint32_t done = slots ^ mask;
            stage.srvFlat[word] = (stage.srvFlat[word] & ~done) | (shader->srvFlat[word] & done);
            stage.srvDirty[word] ^= done;
         }
      }
   }
   if (indirect) {
      if (!bind_indirect_srvs(dev, cmd))
         return false;
      for (auto &stage : dev->stage)
         for (uint32_t word = 0; stage.shader && word < stage.shader->srvWords; word++)
            stage.srvDirty[word] &= ~stage.shader->srvMask[word];
   }
   return true;
}

/* Binds a texture and a sampler that the shader of the next draw reads. When
 * Direct3D 9 gets here, that shader is bound already, and nothing but the draw
 * follows. So in a pass that is ready this does what bind_changed_slots() would
 * find to do for them, unless that is more than to write two handles. */
void texture_replace(Device *dev, uint32_t s, uint32_t slot, View *view, uint32_t samplerSlot, Sampler *sampler)
{
   StageBindings &stage = dev->stage[s];
   const Shader *shader = stage.shader;
   const uint32_t word = slot / 32, bit = 1u << (slot % 32);
   const bool ready = dev->passReady && slot < dev->directSrvs && SUCCEEDED(dev->lost) && shader;
   auto set = [dev](uint32_t n, uint32_t handle) {
      if (dev->handles[n] == handle)
         return;
      dev->handles[n] = handle;
      if (dev->native.next)
         native_handles(dev, n, 1, &handle);
      else
         dev->vk.Binding.set_handles(dev->cmd, n, 1, &handle);
   };
   if (stage.srv[slot] != view || (stage.srvDirty[word] & bit)) {
      stage.srv[slot] = view;
      Resource *res = view ? view->res : nullptr;
      if (ready && (shader->srvMask[word] & bit) &&
          (!view || (view->handle && view->handleKind == shader->srvKind[slot] && view->handleImage == res->storage.image &&
                     res->storage.layoutReady && !res->storage.externalShared && !dev->residencyChanged &&
                     res->storage.writeSerial <= dev->barrierSerial && !(dev->dsv && dev->dsv->res == res)))) {
         if (view)
            image_read(dev, res->storage);
         stage.srvKind[slot] = shader->srvKind[slot];
         stage.srvFlat[word] = (stage.srvFlat[word] & ~bit) | (shader->srvFlat[word] & bit);
         stage.srvDirty[word] &= ~bit;
         stage.srvChecked[word] |= bit;
         set(direct_srv_binding(dev, s, slot), view ? view->handle : 0);
      } else {
         stage.srvDirty[word] |= bit;
         if (shader && (shader->srvMask[word] & bit))
            dev->dirty |= dirty_textures(s) | DIRTY_TEXEL_BUFFERS;
      }
   }
   const uint32_t samplerBit = 1u << samplerSlot;
   if (stage.sampler[samplerSlot] != sampler || (stage.samplerDirty & samplerBit)) {
      stage.sampler[samplerSlot] = sampler;
      if (ready && (shader->samplerMask & samplerBit)) {
         stage.samplerDirty &= ~samplerBit;
         set(direct_sampler_binding(dev, s, samplerSlot), sampler ? sampler->handle : dev->defaultSamplerHandle);
      } else {
         stage.samplerDirty |= samplerBit;
         if (shader && (shader->samplerMask & samplerBit))
            dev->dirty |= dirty_textures(s);
      }
   }
}

/* The two ways below through descriptor sets are for other Vulkan drivers.
 * They stay out of prepare_draw() with their large arrays: with more than a
 * page on its stack every call of it on Windows first touches these pages. */
[[gnu::noinline]]
static bool bind_texture_sets(Device *dev, VkCommandBuffer cmd)
{
   bool any = false, any_buffers = false;
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; ++s) {
      const Shader *shader = dev->stage[s].shader;
      if (!shader)
         continue;
      any |= shader->samplerMask != 0;
      for (uint32_t word = 0; word < 4; word++)
         any |= (shader->srvMask[word] & ~shader->srvBufferMask[word]) != 0;
      any_buffers |= shader->usesTexelBuffers;
   }
   const bool textures_dirty = any && (dev->dirty & DIRTY_TEXTURES);
   const bool buffers_dirty = any_buffers && (dev->dirty & DIRTY_TEXEL_BUFFERS);
   if (!textures_dirty && !buffers_dirty)
      return true;

   auto &writes = dev->descriptorWrites;
   auto &images = dev->descriptorImages;
   auto &buffers = dev->descriptorBuffers;
   writes.clear(); images.clear(); buffers.clear();
   /* Reserve the bounded D3D slot maximum before publishing any pointers
    * into these arrays. Reuse only host update arguments, never an in-flight
    * descriptor set. Vulkan consumes them during UpdateDescriptorSets. */
   try {
      writes.reserve(GRAPHICS_STAGE_COUNT * (D3D_SAMPLER_SLOTS + D3D_SRV_SLOTS));
      if (textures_dirty)
         images.reserve(GRAPHICS_STAGE_COUNT * (D3D_SAMPLER_SLOTS + D3D_SRV_SLOTS));
      if (buffers_dirty)
         buffers.reserve(GRAPHICS_STAGE_COUNT * D3D_SRV_SLOTS);
   } catch (const std::bad_alloc &) {
      TG_ERROR(dev, DXGI_ERROR_DEVICE_REMOVED);
      return false;
   }

   if (textures_dirty) {
      VkDescriptorSet set = descriptor_set_alloc(dev, SET_TEX);
      if (!set)
         return false;
      for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
         const StageBindings &stage = dev->stage[s];
         const Shader *shader = stage.shader;
         if (!shader)
            continue;
         for (uint32_t mask = shader->samplerMask; mask; mask &= mask - 1) {
            const uint32_t slot = __builtin_ctz(mask);
            const Sampler *sampler = stage.sampler[slot];
            images.push_back({sampler && sampler->sampler ? sampler->sampler : dev->defaultSampler,
                              VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED});
            VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = set;
            write.dstBinding = s * SET1_STRIDE + slot;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            write.pImageInfo = &images.back();
            writes.push_back(write);
         }
         for (uint32_t word = 0; word < 4; word++) {
            for (uint32_t mask = shader->srvMask[word] & ~shader->srvBufferMask[word]; mask;
                 mask &= mask - 1) {
               const uint32_t slot = word * 32 + __builtin_ctz(mask);
               View *view = stage.srv[slot];
               const uint8_t kind = shader->srvKind[slot];
               VkImageView handle = VK_NULL_HANDLE;
               /* An empty or mismatched slot reads zero, as Direct3D defines. */
               if (view && srv_matches(kind, view)) {
                  handle = view_get(view, srv_arrayed(kind));
                  if (!handle)
                     return false;
               }
               images.push_back({VK_NULL_HANDLE, handle, VK_IMAGE_LAYOUT_GENERAL});
               VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
               write.dstSet = set;
               write.dstBinding = s * SET1_STRIDE + D3D_SAMPLER_SLOTS + slot;
               write.descriptorCount = 1;
               write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
               write.pImageInfo = &images.back();
               writes.push_back(write);
            }
         }
      }
      dev->vk.UpdateDescriptorSets(dev->vkdev, (uint32_t)writes.size(), writes.data(), 0, nullptr);
      dev->vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->pipelineLayout,
                                    SET_TEX, 1, &set, 0, nullptr);
      dev->textureSet = set;
   }

   if (buffers_dirty) {
      VkDescriptorSet set = descriptor_set_alloc(dev, SET_TBUF);
      if (!set)
         return false;
      writes.clear();
      for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
         const StageBindings &stage = dev->stage[s];
         const Shader *shader = stage.shader;
         if (!shader)
            continue;
         for (uint32_t word = 0; word < 4; word++) {
            for (uint32_t mask = shader->srvBufferMask[word]; mask; mask &= mask - 1) {
               const uint32_t slot = word * 32 + __builtin_ctz(mask);
               View *view = stage.srv[slot];
               VkBufferView handle = VK_NULL_HANDLE;
               if (view && srv_matches(shader->srvKind[slot], view)) {
                  handle = view_get_buffer(view);
                  if (!handle)
                     return false;
               }
               buffers.push_back(handle);
               VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
               write.dstSet = set;
               write.dstBinding = s * D3D_SRV_SLOTS + slot;
               write.descriptorCount = 1;
               write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
               write.pTexelBufferView = &buffers.back();
               writes.push_back(write);
            }
         }
      }
      dev->vk.UpdateDescriptorSets(dev->vkdev, (uint32_t)writes.size(), writes.data(), 0, nullptr);
      dev->vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->pipelineLayout,
                                    SET_TBUF, 1, &set, 0, nullptr);
      dev->texelBufferSet = set;
   }
   return true;
}

static inline bool bind_textures(Device *dev, VkCommandBuffer cmd)
{
   if (!(dev->dirty & (DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS)))
      return true;
   return dev->directSrvs ? bind_textures_direct(dev, cmd) : bind_texture_sets(dev, cmd);
}

/* A slot keeps its buffer until the end of the command buffer, whichever
 * shaders get bound, and all slots are dirty in a new one. So the first draw
 * which reads a slot is the only one that has to set it and to extend the
 * lifetime of the buffer. */
[[gnu::noinline]]
static void set_constant_buffers_nvk(Device *dev, VkCommandBuffer cmd)
{
   nvk_tgd3d_constant_buffer buffers[GRAPHICS_STAGE_COUNT * D3D_CB_SLOTS];
   uint32_t count = 0;
   static_assert(GRAPHICS_STAGE_COUNT * (D3D_SAMPLER_SLOTS + 32) <= TGD3D_GM20B_VS_LENGTHS);
   static_assert(TGD3D_GM20B_VS_LENGTHS + D3D_CB_SLOTS <= NVK_TGD3D_MAX_HANDLES);
   HandleWriter lengths(dev, cmd);
   for (uint32_t dirty = dev->dirty & DIRTY_CONSTANTS; dirty; dirty &= dirty - 1) {
      const uint32_t s = __builtin_ctz(dirty) - DIRTY_CONSTANTS_SHIFT;
      StageBindings &stage = dev->stage[s];
      if (!stage.shader)
         continue;
      uint32_t mask = stage.cbDirty & stage.shader->cbMask;
      stage.cbDirty &= ~mask;
      for (; mask; mask &= mask - 1) {
         const uint32_t slot = __builtin_ctz(mask);
         Resource *res = stage.cb[slot];
         const VkDeviceSize offset = stage.cbOffset[slot], bytes = stage.cbBytes[slot];
         auto &buffer = buffers[count++];
         buffer = {0, 0, s * dev->caps->cbSlots + slot}; /* reads zero */
         if (res && res->slice && offset < res->size && bytes) {
            buffer.address = res->slice.address() + offset;
            buffer.size = uint32_t(std::min(bytes, res->size - offset));
            buffer_use(dev, res);
         }
         // Track these even for a regular VS. A native shader can reuse
         // the same binding without setting cbDirty. Emit changed lengths
         // only, and use the real range before hardware alignment.
         if (s == STAGE_VS && dev->vk.GmShader.upload && dev->directSrvs == 32)
            lengths.set(TGD3D_GM20B_VS_LENGTHS + slot, buffer.size / 16);
      }
   }
   if (count)
      dev->vk.Binding.set_constant_buffers(cmd, SET_CB, count, buffers);
}

static inline void set_constant_buffers_direct(Device *dev, VkCommandBuffer cmd)
{
   if (dev->native.next)
      native_constant_buffers(dev);
   else
      set_constant_buffers_nvk(dev, cmd);
}

/* Registers have 16 bytes. The call of memcpy() alone takes as long as copying
 * a matrix or two, and an emulated program leaves the emulation for it. */
static inline void copy_registers(uint8_t *dst, const void *data, uint32_t bytes)
{
   const auto *src = static_cast<const uint8_t *>(data);
   for (; bytes >= 64; bytes -= 64, dst += 64, src += 64) std::memcpy(dst, src, 64);
   for (; bytes >= 16; bytes -= 16, dst += 16, src += 16) std::memcpy(dst, src, 16);
   // Match the ordinary copy even for a reflected byte count ending mid-register.
   if (bytes) std::memcpy(dst, src, bytes);
}

[[gnu::noinline]]
static HRESULT constants_move(Device *dev, Resource *res, const void *data, uint32_t bytes, uint32_t room)
{
   Slice fresh;
   const HRESULT hr = slice_alloc(dev, room, 256, &fresh);
   if (FAILED(hr)) { TG_ERROR(dev, hr); return hr; }
   std::memcpy(fresh.cpu(), data, bytes);
   slice_release(dev, res->slice, res->sliceLastUse);
   res->slice = fresh;
   res->size = room;
   res->sliceLastUse = 0;
   return S_OK;
}

/* The contents from now on of a constant buffer of ours which no other slot
 * may have, and which is no longer than them. They go where the transient
 * uploads go, one behind the other: the registers of a Direct3D 9 shader
 * change with nearly every draw, often just a few of them, so that a slot of
 * a slab for all of them each time costs much more memory than is written.
 * An open command buffer takes them at once, since they are for its next
 * draw. Without memory for them nothing changes. */
HRESULT constants_replace(Device *dev, uint32_t s, uint32_t slot, Resource *res, const void *data, uint32_t bytes)
{
   const uint32_t room = (bytes + 255) & ~255u, bit = 1u << slot;
   Chunk *chunk = res->slice.chunk;
   /* No chunk is anywhere near 4 GiB; 32-bit programs notice the difference. */
   const uint32_t offset = chunk ? (uint32_t(chunk->used) + 255) & ~255u : 0;
   if (chunk && chunk == dev->currentChunk && offset + room <= uint32_t(chunk->size) && SUCCEEDED(dev->lost)) {
      /* Mostly the chunk just gives one slice for another. The last use of the
       * old one stays noted here until the chunk gets one back for good. */
      chunk->used = offset + room;
      ++dev->frame.sliceAlloc;
      copy_registers(chunk->cpu + offset, data, bytes);
      res->slice.offset = offset;
      res->slice.size = res->size = room;
   } else {
      const HRESULT hr = constants_move(dev, res, data, bytes, room);
      if (FAILED(hr)) return hr;
   }
   ++dev->renames;

   StageBindings &stage = dev->stage[s];
   if (!(res->cbSlots[s] & bit)) return S_OK; /* It has yet to be bound. */
   /* Between passes it is not known who records the next one. */
   const bool open = dev->native.enabled ? dev->native.next != nullptr : dev->cmd && dev->vk.Binding.owner;
   if (!open || !stage.shader || !(stage.shader->cbMask & bit)) {
      constants_changed(dev, s, bit);
      return S_OK;
   }
   stage.cbDirty &= ~bit;
   buffer_use(dev, res);
   if (dev->native.next) {
      uint32_t *p = native_room(dev, NATIVE_CONSTANT_BUFFER_WORDS);
      dev->native.next = native_constant_buffer(dev->hardware, p, native_group[s], native_slot(slot),
                                                res->slice.address(), room);
      return S_OK;
   }
   const nvk_tgd3d_constant_buffer buffer = {res->slice.address(), room, s * dev->caps->cbSlots + slot};
   dev->vk.Binding.set_constant_buffers(dev->cmd, SET_CB, 1, &buffer);
   return S_OK;
}

[[gnu::noinline]]
static bool bind_constant_buffer_set(Device *dev, VkCommandBuffer cmd)
{
   bool dirty = false;
   for (UINT s = 0; s < GRAPHICS_STAGE_COUNT; ++s) {
      auto &stage = dev->stage[s];
      if (!stage.shader)
         continue;
      dirty |= (stage.cbDirty & stage.shader->cbMask) != 0;
      /* Every draw extends lifetime, even when its descriptor is reused. */
      for (uint32_t mask = stage.shader->cbMask; mask; mask &= mask - 1)
         if (Resource *res = stage.cb[__builtin_ctz(mask)])
            buffer_use(dev, res);
   }
   if (!dirty)
      return true;
   VkDescriptorSet set = descriptor_set_alloc(dev, SET_CB);
   if (!set)
      return false;
   VkWriteDescriptorSet writes[GRAPHICS_STAGE_COUNT * D3D_CB_SLOTS];
   VkDescriptorBufferInfo infos[GRAPHICS_STAGE_COUNT * D3D_CB_SLOTS];
   uint32_t count = 0;
   const uint32_t slots = dev->caps->cbSlots;
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
      StageBindings &stage = dev->stage[s];
      const Shader *shader = stage.shader;
      if (!shader)
         continue;
      for (uint32_t mask = shader->cbMask; mask; mask &= mask - 1) {
         const uint32_t slot = __builtin_ctz(mask);
         if (slot >= slots)
            continue;
         Resource *res = stage.cb[slot];
         VkDescriptorBufferInfo &info = infos[count];
         const VkDeviceSize offset = stage.cbOffset[slot];
         const VkDeviceSize bytes = stage.cbBytes[slot];
         if (res && res->slice && offset < res->size && bytes) {
            info = {slice_buffer(dev, res->slice), res->slice.offset + offset,
                    std::min(bytes, res->size - offset)};
            if (!info.buffer)
               return false;
         } else {
            info = {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};   /* reads zero */
         }
         VkWriteDescriptorSet &write = writes[count++];
         write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
         write.dstSet = set;
         write.dstBinding = s * slots + slot;
         write.descriptorCount = 1;
         write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
         write.pBufferInfo = &info;
      }
      stage.cbDirty &= ~shader->cbMask;
   }
   dev->vk.UpdateDescriptorSets(dev->vkdev, count, writes, 0, nullptr);
   dev->vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->pipelineLayout,
                                 SET_CB, 1, &set, 0, nullptr);
   return true;
}

static inline bool bind_constant_buffers(Device *dev, VkCommandBuffer cmd)
{
   if (!dev->vk.Binding.owner)
      return bind_constant_buffer_set(dev, cmd);
   set_constant_buffers_direct(dev, cmd);
   return true;
}

/* ------------------------------------------------------------------ */

/* The depth and stencil state for the bound target, in `local` unless the
 * state object has it. */
static const nvk_tgd3d_depth_stencil_state &depth_stencil_state(const Device *dev, nvk_tgd3d_depth_stencil_state &local)
{
   static constexpr auto defaults = [] {
      D3D10_DDI_DEPTH_STENCIL_DESC d{};
      d.DepthEnable = TRUE;
      d.DepthWriteMask = D3D10_DDI_DEPTH_WRITE_MASK_ALL;
      d.DepthFunc = D3D10_DDI_COMPARISON_LESS;
      return DepthStencilState::encode(d);
   }();
   const auto *packet = &defaults;
   if (dev->depthStencil) {
      if (dev->depthStencil->encoded.version) {
         packet = &dev->depthStencil->encoded;
      } else {
         local = DepthStencilState::encode(dev->depthStencil->desc);
         packet = &local;
      }
   }
   const UINT readOnly = dev->dsv ? dev->dsv->dsvFlags : 0;
   if (dev->stencilRef || (readOnly & (D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH |
                                     D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL))) {
      if (packet != &local) local = *packet;
      if (readOnly & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH) local.depth_write = 0;
      if (readOnly & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL) local.write_mask = 0;
      local.reference = dev->stencilRef;
      packet = &local;
   }
   return *packet;
}

/* Can a draw with this state change the depth or stencil target? */
static bool writes_depth(const Device *dev)
{
   if (!dev->dsv)
      return false;
   nvk_tgd3d_depth_stencil_state local;
   const auto &state = depth_stencil_state(dev, local);
   static_assert(VK_STENCIL_OP_KEEP == 0);
   auto changes = [](const uint32_t (&face)[4]) { return face[0] || face[1] || face[2]; };
   return state.depth_write || /* never set without the depth test */
          (state.stencil_test && state.write_mask && (dev->dsv->formatFlags & FMT_STENCIL) &&
           (changes(state.front) || changes(state.back)));
}

/* Before something in the open pass changes the depth or stencil target. Ends
 * the pass, and returns false, if that has to wait for draws in it which read
 * the target as a texture. */
static bool depth_written(Device *dev)
{
   if (dev->depthSampled) {
      end_rendering(dev);
      return false;
   }
   if (!dev->depthWritten)
      image_use(dev, dev->dsv->res->storage, true);
   dev->depthWritten = true;
   return true;
}

static bool begin_rendering(Device *dev, bool hasStorageOutput)
{
   uint32_t width = ~0u, height = ~0u, layers = ~0u, colors = 0;
   VkSampleCountFlagBits storageSamples = VK_SAMPLE_COUNT_1_BIT;
   bool haveSamples = false, centered = false;
   auto sample_state = [&](const View *view) {
      const auto *res = view->res;
      if (haveSamples && (storageSamples != res->samples || centered != res->centeredSamples))
         return false;
      storageSamples = res->samples;
      centered = res->centeredSamples;
      haveSamples = true;
      return true;
   };
   for (uint32_t i = 0; i < D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
      if (View *view = dev->rtv[i]) {
         if (!sample_state(view)) { TG_ERROR(dev, E_INVALIDARG); return false; }
         colors = i + 1;
         width = view->width < width ? view->width : width;
         height = view->height < height ? view->height : height;
         layers = view->layers < layers ? view->layers : layers;
      }
   }
   if (View *view = dev->dsv) {
      if (!sample_state(view)) { TG_ERROR(dev, E_INVALIDARG); return false; }
      width = view->width < width ? view->width : width;
      height = view->height < height ? view->height : height;
      layers = view->layers < layers ? view->layers : layers;
   }
   if (width == ~0u) {
      if (!hasStorageOutput) return false;
      // Attachmentless rasterization is bounded by the viewport, independent
      // of the size and dimensionality of the resources a shader accesses.
      double right = 1, bottom = 1;
      for (UINT i = 0; i < dev->viewportCount; ++i) {
         const auto &vp = dev->viewports[i];
         right = std::max(right, double(vp.TopLeftX) + vp.Width);
         bottom = std::max(bottom, double(vp.TopLeftY) + vp.Height);
      }
      width = uint32_t(std::min(std::ceil(right), double(dev->caps->maxFramebufferWidth)));
      height = uint32_t(std::min(std::ceil(bottom), double(dev->caps->maxFramebufferHeight)));
      layers = 1;
   }

   if (dev->rasterizer && dev->rasterizer->forceSampleCount && haveSamples) {
      const auto forced = dev->rasterizer->samples;
      if (dev->dsv || (forced > 1 && storageSamples != VK_SAMPLE_COUNT_1_BIT) ||
          (forced == 1 && storageSamples > 1 && !(dev->caps->tirMsrtSamples & storageSamples))) {
         TG_ERROR(dev, DXGI_ERROR_UNSUPPORTED); return false;
      }
   }
   if (dev->renderSamples != storageSamples || dev->renderCenteredSamples != centered)
      dev->dirty |= DIRTY_RASTERIZER | DIRTY_SHADERS;
   dev->renderSamples = storageSamples;
   dev->renderCenteredSamples = centered;

   command_barrier(dev);
   for (uint32_t i = 0; i < colors; i++)
      if (dev->rtv[i])
         image_use(dev, dev->rtv[i]->res->storage, true);
   if (dev->dsv) {
      dev->depthWritten = writes_depth(dev);
      for (const PendingClear &clear : dev->pendingClears)
         dev->depthWritten |= clear.view == dev->dsv;
      image_use(dev, dev->dsv->res->storage, dev->depthWritten);
   }

   VkRenderingAttachmentInfo color[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
   VkRenderingAttachmentInfo depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
   VkRenderingAttachmentInfo stencil = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
   auto take_clear = [dev](View *view, VkImageAspectFlags aspect, VkRenderingAttachmentInfo *info) {
      info->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      for (size_t c = 0; c < dev->pendingClears.size(); c++) {
         PendingClear &clear = dev->pendingClears[c];
         if (clear.view != view || !(clear.aspects & aspect))
            continue;
         info->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
         info->clearValue = clear.value;
         clear.aspects &= ~aspect;
         if (!clear.aspects)
            dev->pendingClears.erase(dev->pendingClears.begin() + c);
         return;
      }
   };
   for (uint32_t i = 0; i < colors; i++) {
      color[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      color[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      color[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      if (View *view = dev->rtv[i]) {
         color[i].imageView = view_get(view);
         if (!color[i].imageView)
            return false;
         take_clear(view, VK_IMAGE_ASPECT_COLOR_BIT, &color[i]);
      }
   }
   VkRenderingInfo info = {VK_STRUCTURE_TYPE_RENDERING_INFO};
   nvk_tir_rendering_info tir = {VK_STRUCTURE_TYPE_NVK_TIR_RENDERING_INFO_MESA};
   const auto tir_samples = colors ? dev->caps->tirColorSamples : dev->caps->tirSamples;
   if (dev->rasterizer && (tir_samples & dev->rasterizer->samples)) {
      tir.rasterSamples = dev->rasterizer->samples;
      info.pNext = &tir;
   }
   if (dev->rasterizer && dev->rasterizer->forceSampleCount &&
       dev->rasterizer->samples == VK_SAMPLE_COUNT_1_BIT && storageSamples > 1) {
      tir.rasterSamples = VK_SAMPLE_COUNT_1_BIT;
      info.pNext = &tir;
   }
   info.renderArea = {{0, 0}, {width, height}};
   info.layerCount = layers;
   info.colorAttachmentCount = colors;
   info.pColorAttachments = color;
   if (View *view = dev->dsv) {
      depth.imageView = stencil.imageView = view_get(view);
      if (!depth.imageView)
         return false;
      depth.imageLayout = stencil.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      /* Shaders may read what the view does not let draws change. */
      depth.storeOp = view->dsvFlags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH ? VK_ATTACHMENT_STORE_OP_NONE :
                                                                              VK_ATTACHMENT_STORE_OP_STORE;
      stencil.storeOp = view->dsvFlags & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL ? VK_ATTACHMENT_STORE_OP_NONE :
                                                                                  VK_ATTACHMENT_STORE_OP_STORE;
      take_clear(view, VK_IMAGE_ASPECT_DEPTH_BIT, &depth);
      info.pDepthAttachment = &depth;
      if (view->formatFlags & FMT_STENCIL) {
         take_clear(view, VK_IMAGE_ASPECT_STENCIL_BIT, &stencil);
         info.pStencilAttachment = &stencil;
      }
   }
   if (!cmd_mark(dev))
      return false;
   if (!native_fits(dev) || !native_begin(dev, info, dev->dsv ? dev->dsv->info.format : VK_FORMAT_UNDEFINED)) {
      const VkCommandBuffer cmd = cmd_nvk(dev);
      if (!cmd)
         return false;
      native_leave(dev);
      dev->vk.CmdBeginRendering(cmd, &info);
   }
   dev->rendering = true;
   ++dev->stats.renderPasses;
   if (dev->renderWidth != width || dev->renderHeight != height || dev->boundColorCount != colors)
      dev->dirty |= DIRTY_SCISSORS | DIRTY_BLEND;
   dev->renderWidth = width;
   dev->renderHeight = height;
   dev->boundColorCount = colors;
   return true;
}

static UINT patch_points(D3D10_DDI_PRIMITIVE_TOPOLOGY topology)
{
   const UINT value = UINT(topology);
   if (value < D3D11_DDI_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST ||
       value > D3D11_DDI_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) return 0;
   return value - D3D11_DDI_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1;
}

/* Is there anything to read? */
static inline bool has_vertices(const VertexBinding &vb)
{
   return vb.buffer && vb.buffer->slice && vb.offset < vb.buffer->size;
}

/* Streams which the layout does not read keep what they have. This also sets
 * the stride, so another one needs no new input layout. False if one of the
 * buffers cannot have a name: nothing is bound then, and nobody may draw. */
static inline bool bind_vertex_buffers(Device *dev)
{
   if (dev->native.next) {
      native_vertex_buffers(dev);
      return true;
   }
   for (uint32_t mask = dev->vertexSlots; mask; mask &= mask - 1) {
      const VertexBinding &vb = dev->vb[__builtin_ctz(mask)];
      if (has_vertices(vb) && !slice_buffer(dev, vb.buffer->slice))
         return false;
   }
   VertexBufferBindings &bound = dev->emittedVB;
   uint32_t changed = 0;
   for (uint32_t mask = dev->vertexSlots; mask; mask &= mask - 1) {
      const uint32_t i = __builtin_ctz(mask);
      const VertexBinding &vb = dev->vb[i];
      Resource *res = vb.buffer;
      VkBuffer buffer = VK_NULL_HANDLE;     /* an unbound stream reads zero */
      VkDeviceSize offset = 0, size = VK_WHOLE_SIZE;
      if (has_vertices(vb)) {
         buffer = res->slice.chunk->buffer;
         offset = res->slice.offset + vb.offset;
         size = res->size - vb.offset;
         buffer_use(dev, res);
      }
      if (bound.buffers[i] == buffer && bound.offsets[i] == offset && bound.sizes[i] == size &&
          bound.strides[i] == vb.stride)
         continue;
      bound.buffers[i] = buffer;
      bound.offsets[i] = offset;
      bound.sizes[i] = size;
      bound.strides[i] = vb.stride;
      changed |= 1u << i;
   }
   if (changed) {
      const uint32_t first = __builtin_ctz(changed), end = 32 - __builtin_clz(changed);
      dev->vk.CmdBindVertexBuffers2(dev->cmd, first, end - first, bound.buffers + first, bound.offsets + first,
                                    bound.sizes + first, bound.strides + first);
      ++dev->frame.vertexBinds;
   }
   return true;
}

/* False as above. */
static inline bool bind_index_buffer(Device *dev)
{
   if (dev->native.next) {
      native_index_buffer(dev);
      return true;
   }
   Resource *res = dev->indexBuffer;
   const VkBuffer buffer = slice_buffer(dev, res->slice);
   if (!buffer)
      return false;
   const VkDeviceSize offset = res->slice.offset + dev->indexOffset;
   const auto type = dev->indexFormat == DXGI_FORMAT_R32_UINT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
   if (buffer != dev->emittedIB || offset != dev->emittedIBOffset || type != dev->emittedIBType) {
      dev->vk.CmdBindIndexBuffer(dev->cmd, buffer, offset, type);
      dev->emittedIB = buffer;
      dev->emittedIBOffset = offset;
      dev->emittedIBType = type;
      ++dev->frame.indexBinds;
   }
   buffer_use(dev, res);
   return true;
}

constexpr uint32_t DIRTY_CLIP_RECTS = DIRTY_VIEWPORTS | DIRTY_SCISSORS;

/* Keep these arrays out of the common draw stack frame. The short path
 * and full state transition must use the same Y flip and clipping. */
[[gnu::noinline]]
static void emit_clip_rects(Device *dev, VkCommandBuffer cmd, uint32_t dirty)
{
   const VulkanCaps &caps = *dev->caps;
   const auto &vk = dev->vk;
   const uint32_t viewport_count = std::max(1u, std::min(dev->viewportCount, caps.maxViewports));
   if (dirty & DIRTY_VIEWPORTS) {
      VkViewport viewports[16];
      for (uint32_t i = 0; i < viewport_count; i++) {
         if (!dev->viewportCount) { viewports[i] = {0, 0, 1, 1, 0, 1}; continue; }
         const D3D10_DDI_VIEWPORT &v = dev->viewports[i];
         /* Negative height: Direct3D clip space has +Y up. */
         viewports[i] = {(float)v.TopLeftX, (float)v.TopLeftY + (float)v.Height, (float)v.Width,
                         -(float)v.Height, v.MinDepth, v.MaxDepth};
      }
      if (dev->native.next)
         native_viewports(dev, viewport_count, viewports);
      else
         vk.CmdSetViewportWithCount(cmd, viewport_count, viewports);
   }
   if (dirty & DIRTY_SCISSORS) {
      VkRect2D rects[16];
      const bool enabled = dev->rasterizer && dev->rasterizer->desc.ScissorEnable;
      for (uint32_t i = 0; i < viewport_count; i++) {
         rects[i] = {{0, 0}, {dev->renderWidth, dev->renderHeight}};
         if (!dev->viewportCount) { rects[i].extent = {0, 0}; continue; }
         if (!enabled)
            continue;
         if (i >= dev->scissorCount) {
            rects[i].extent = {0, 0};
            continue;
         }
         const D3D10_DDI_RECT &r = dev->scissors[i];
         const LONG left = r.left < 0 ? 0 : r.left, top = r.top < 0 ? 0 : r.top;
         const LONG right = r.right > (LONG)dev->renderWidth ? (LONG)dev->renderWidth : r.right;
         const LONG bottom = r.bottom > (LONG)dev->renderHeight ? (LONG)dev->renderHeight : r.bottom;
         rects[i].offset = {left, top};
         rects[i].extent = {right > left ? (uint32_t)(right - left) : 0,
                            bottom > top ? (uint32_t)(bottom - top) : 0};
         if (right <= left || bottom <= top)
            rects[i].offset = {0, 0};
      }
      if (dev->native.next)
         native_scissors(dev, viewport_count, rects);
      else
         vk.CmdSetScissorWithCount(cmd, viewport_count, rects);
   }
}

/* False if bind_vertex_buffers() says so. */
static bool emit_state(Device *dev, VkCommandBuffer cmd)
{
   const VulkanCaps &caps = *dev->caps;
   const uint32_t dirty = dev->dirty;
   const auto &vk = dev->vk;
   const bool native = dev->native.next != nullptr;

   if (native && (dirty & DIRTY_STATIC)) {
      native_static(dev);
   } else if (dirty & DIRTY_STATIC) {
      if (caps.tessellationShader)
         vk.CmdSetTessellationDomainOriginEXT(cmd, VK_TESSELLATION_DOMAIN_ORIGIN_UPPER_LEFT);
      if (caps.transformFeedback) vk.CmdSetRasterizationStreamEXT(cmd, 0);
      vk.CmdSetLineWidth(cmd, 1.0f);
      if (caps.bresenhamLines) vk.CmdSetLineStippleEnableEXT(cmd, VK_FALSE);
      vk.CmdSetDepthBoundsTestEnable(cmd, VK_FALSE);
      vk.CmdSetAlphaToOneEnableEXT(cmd, VK_FALSE);
   }

   if (!native && (dirty & (DIRTY_STATIC | dirty_shader(STAGE_GS) | DIRTY_VIEWPORTS))) {
      const Shader *gs = dev->stage[STAGE_GS].shader;
      vk.CmdSetRasterizerDiscardEnable(cmd, gs && gs->so && (gs->so->discardRaster || (gs->so->stride && !dev->viewportCount)));
   }
   if (dirty & (DIRTY_RASTERIZER | DIRTY_BLEND | DIRTY_STATIC)) {
      const auto samples = dev->rasterizer ? dev->rasterizer->samples : VK_SAMPLE_COUNT_1_BIT;
      const auto tir_samples = dev->boundColorCount ? dev->caps->tirColorSamples : dev->caps->tirSamples;
      const bool targets = dev->boundColorCount || dev->dsv;
      SampleState state;
      state.samples = targets ? dev->renderSamples : (tir_samples & samples ? VK_SAMPLE_COUNT_1_BIT : samples);
      state.centered = dev->renderCenteredSamples ||
         (state.samples > VK_SAMPLE_COUNT_1_BIT && dev->rasterizer && dev->rasterizer->legacyCenterSamples);
      // D3D11 ignores the output-merger sample mask for UAV-only rasterization.
      state.mask = targets ? dev->sampleMask : ~0u;
      if (native) {
         native_sample_mask(dev, state.mask);
      } else if ((dirty & DIRTY_STATIC) || !(state == dev->emittedSamples)) {
         vk.CmdSetRasterizationSamplesEXT(cmd, state.samples);
         if (caps.sampleLocations) {
            vk.CmdSetSampleLocationsEnableEXT(cmd, state.centered);
            if (state.centered) {
               VkSampleLocationEXT locations[8];
               for (auto &location : locations) location = {0.5f, 0.5f};
               VkSampleLocationsInfoEXT info = {VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT};
               info.sampleLocationsPerPixel = state.samples;
               info.sampleLocationGridSize = {1, 1};
               info.sampleLocationsCount = state.samples;
               info.pSampleLocations = locations;
               vk.CmdSetSampleLocationsEXT(cmd, &info);
            }
         }
         vk.CmdSetSampleMaskEXT(cmd, state.samples, &state.mask);
         dev->emittedSamples = state;
      }
   }
   if (dirty & DIRTY_TOPOLOGY) {
      VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      const uint32_t points = patch_points(dev->topology);
      bool strip = false;
      switch (dev->topology) {
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_POINTLIST: topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP:
         topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; strip = true; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
         topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; strip = true; break;
      case legacy_triangle_fan: topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
      case legacy_line_list: topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
      case legacy_line_strip: topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
         topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
         topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY; strip = true; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
         topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY; break;
      case D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
         topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY; strip = true; break;
      default:
         if (points)
            topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
         break;
      }
      if (native) {
         native_topology(dev, topology, strip, points);
      } else {
         if (points)
            vk.CmdSetPatchControlPointsEXT(cmd, points);
         vk.CmdSetPrimitiveTopology(cmd, topology);
         vk.CmdSetPrimitiveRestartEnable(cmd, strip);   /* strip-cut index, always on in D3D10 */
      }
   }
   if (caps.bresenhamLines && (dirty & (DIRTY_TOPOLOGY | DIRTY_RASTERIZER))) {
      const bool legacy = dev->topology == legacy_line_list || dev->topology == legacy_line_strip;
      const bool smooth = legacy && dev->rasterizer && dev->rasterizer->legacySmoothLine;
      const auto mode = smooth ? VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT :
         legacy ? VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT : VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT;
      if (native)
         native_lines(dev, mode);
      else
         vk.CmdSetLineRasterizationModeEXT(cmd, mode);
   }

   if (dirty & DIRTY_RASTERIZER) {
      static constexpr D3D10_DDI_RASTERIZER_DESC defaults = {
         D3D10_DDI_FILL_SOLID, D3D10_DDI_CULL_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, FALSE};
      static constexpr auto defaultState = RasterizerState::encode(defaults);
      nvk_tgd3d_raster_state scratch;
      const auto *packet = &defaultState;
      if (dev->rasterizer) {
         if (dev->rasterizer->encoded.version) {
            packet = &dev->rasterizer->encoded;
            // Reuse the packet directly on the normal capable device. The
            // capability decision stays here; never modify the owned template.
            if (!caps.depthClamp && packet->depth_clamp_enable) {
               scratch = *packet;
               scratch.depth_clamp_enable = VK_FALSE;
               packet = &scratch;
            }
         } else {
            scratch = RasterizerState::encode(dev->rasterizer->desc);
            scratch.depth_clamp_enable &= caps.depthClamp;
            if (dev->rasterizer->exactUnormBias) {
               scratch.depth_bias = dev->rasterizer->depthBiasUnorm;
               scratch.depth_bias_enable = scratch.depth_bias != 0.0f || scratch.slope_bias != 0.0f;
            }
            packet = &scratch;
         }
      }
      const auto &state = *packet;
      const bool exactBias = dev->rasterizer && dev->rasterizer->exactUnormBias;
      if (native)
         native_raster(dev, state, exactBias);
      const bool packed = !native && vk.SetRasterState &&
         vk.SetRasterState(dev->vkdev, cmd, sizeof(state), &state);
      if (!native && !packed) {
         vk.CmdSetCullMode(cmd, state.cull_mode);
         vk.CmdSetFrontFace(cmd, VkFrontFace(state.front_face));
         vk.CmdSetPolygonModeEXT(cmd, VkPolygonMode(state.polygon_mode));
         vk.CmdSetDepthBiasEnable(cmd, state.depth_bias_enable);
         vk.CmdSetDepthBias(cmd, state.depth_bias, state.depth_bias_clamp, state.slope_bias);
         vk.CmdSetDepthClampEnableEXT(cmd, state.depth_clamp_enable);
         vk.CmdSetDepthClipEnableEXT(cmd, state.depth_clip_enable);
      }
      if (!native && exactBias) {
         // Keep the existing packet ABI and fast emission of the other states.
         // Both packet and ordinary vkCmdSetDepthBias reset representation, so
         // changing back to D3D10/11 (or zero bias) cannot inherit this override.
         const VkDepthBiasRepresentationInfoEXT representation = {
            VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT, nullptr,
            VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT, VK_TRUE};
         const VkDepthBiasInfoEXT bias = {VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, &representation,
            state.depth_bias, state.depth_bias_clamp, state.slope_bias};
         vk.CmdSetDepthBias2EXT(cmd, &bias);
      }
      trace(TGD3D_TRACE_PACKED_STATE, S_OK, NVK_TGD3D_STATE_RASTER_BIT, native ? 0 : (packed ? 1 : 7) + exactBias);
   }

   if (dirty & DIRTY_DEPTH_STENCIL) {
      nvk_tgd3d_depth_stencil_state local;
      const auto &state = depth_stencil_state(dev, local);
      bool packed = false;
      if (native)
         native_depth_stencil(dev, state);
      else if (vk.SetDepthStencilState)
         packed = vk.SetDepthStencilState(dev->vkdev, cmd, sizeof(state), &state);
      if (!native && !packed) {
         vk.CmdSetDepthTestEnable(cmd, state.depth_test);
         vk.CmdSetDepthWriteEnable(cmd, state.depth_write);
         vk.CmdSetDepthCompareOp(cmd, (VkCompareOp)state.depth_compare);
         vk.CmdSetStencilTestEnable(cmd, state.stencil_test);
         vk.CmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT, (VkStencilOp)state.front[0],
                            (VkStencilOp)state.front[1], (VkStencilOp)state.front[2], (VkCompareOp)state.front[3]);
         vk.CmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT, (VkStencilOp)state.back[0],
                            (VkStencilOp)state.back[1], (VkStencilOp)state.back[2], (VkCompareOp)state.back[3]);
         vk.CmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, state.read_mask);
         vk.CmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, state.write_mask);
         vk.CmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, state.reference);
      }
      trace(TGD3D_TRACE_PACKED_STATE, S_OK, NVK_TGD3D_STATE_DEPTH_STENCIL_BIT, native ? 0 : packed ? 1 : 9);
   }

   if (dirty & DIRTY_BLEND) {
      const BlendState *state = dev->blend;
      const bool logic = state && state->logicOpEnabled;
      const uint32_t count = dev->boundColorCount;
      VkBool32 enables[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
      VkColorBlendEquationEXT equations[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
      VkColorComponentFlags masks[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
      const VkColorBlendEquationEXT replace = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO,
         VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
      for (uint32_t i = 0; i < count; i++) {
         const View *view = dev->rtv[i];
         const uint16_t flags = view ? view->formatFlags : 0;
         /* Integer targets cannot blend; X8 targets never store alpha. */
         enables[i] = state && state->desc.BlendEnable[i] && !(flags & (FMT_UINT | FMT_SINT));
         equations[i] = state ? state->equations[i] : replace;
         masks[i] = state ? state->desc.RenderTargetWriteMask[i] : 0xf;
         if (flags & FMT_ALPHA_ONE)
            masks[i] &= ~VK_COLOR_COMPONENT_A_BIT;
      }
      const bool coverage = count && state && state->desc.AlphaToCoverageEnable;
      bool packed = false;
      if (native) {
         native_blend(dev, {logic, coverage, logic ? state->logicOp : VK_LOGIC_OP_COPY, count, enables, equations,
                            masks, dev->blendFactor});
      } else if (count == 1 && vk.SetSingleBlendState) {
         const auto &eq = equations[0];
         nvk_tgd3d_single_blend_state packet = {
            NVK_TGD3D_STATE_VERSION, sizeof(packet), NVK_TGD3D_STATE_SINGLE_BLEND_BIT,
            logic, logic ? (uint32_t)state->logicOp : (uint32_t)VK_LOGIC_OP_COPY, coverage,
            {}, enables[0],
            {(uint32_t)eq.srcColorBlendFactor, (uint32_t)eq.dstColorBlendFactor, (uint32_t)eq.colorBlendOp,
             (uint32_t)eq.srcAlphaBlendFactor, (uint32_t)eq.dstAlphaBlendFactor, (uint32_t)eq.alphaBlendOp},
            masks[0],
         };
         memcpy(packet.constants, dev->blendFactor, sizeof(packet.constants));
         packed = vk.SetSingleBlendState(dev->vkdev, cmd, sizeof(packet), &packet);
      }
      if (!native && !packed) {
         vk.CmdSetLogicOpEnableEXT(cmd, logic);
         if (logic)
            vk.CmdSetLogicOpEXT(cmd, state->logicOp);
         if (count) {
            vk.CmdSetColorBlendEnableEXT(cmd, 0, count, enables);
            vk.CmdSetColorBlendEquationEXT(cmd, 0, count, equations);
            vk.CmdSetColorWriteMaskEXT(cmd, 0, count, masks);
         }
         vk.CmdSetBlendConstants(cmd, dev->blendFactor);
         vk.CmdSetAlphaToCoverageEnableEXT(cmd, coverage);
      }
      trace(TGD3D_TRACE_PACKED_STATE, S_OK, NVK_TGD3D_STATE_SINGLE_BLEND_BIT,
            native ? 0 : packed ? 1 : 3 + (logic ? 1 : 0) + (count ? 3 : 0));
   }

   if (dirty & DIRTY_CLIP_RECTS)
      emit_clip_rects(dev, cmd, dirty);

   if (dirty & DIRTY_VERTEX_INPUT) {
      const ElementLayout *layout = dev->inputLayout;
      VkVertexInputBindingDescription2EXT bindings[16];
      VkVertexInputAttributeDescription2EXT attributes[32];
      uint32_t binding_count = 0, attribute_count = 0;
      uint32_t seen_bindings = 0;
      for (UINT i = 0; layout && i < layout->count; i++) {
         const auto &e = layout->elements[i];
         VkVertexInputAttributeDescription2EXT &a = attributes[attribute_count++];
         a = {VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT};
         a.location = e.InputRegister;
         a.binding = e.InputSlot;
         a.format = layout->vkFormat(i);
         a.offset = e.AlignedByteOffset;
         const uint32_t slot = 1u << e.InputSlot;
         if (seen_bindings & slot)
            continue;
         seen_bindings |= slot;
         VkVertexInputBindingDescription2EXT &b = bindings[binding_count++];
         b = {VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT};
         b.binding = e.InputSlot;
         b.stride = dev->vb[e.InputSlot].stride;
         b.divisor = 1;
         if (e.InputSlotClass == D3D10_DDI_INPUT_PER_INSTANCE_DATA) {
            b.inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
            if (e.InstanceDataStepRate != 1 && caps.instanceDivisor &&
                (e.InstanceDataStepRate || caps.instanceZeroDivisor))
               b.divisor = e.InstanceDataStepRate;
         } else {
            b.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
         }
      }
      if (native)
         native_vertex_input(dev, binding_count, bindings, attribute_count, attributes);
      else
         vk.CmdSetVertexInputEXT(cmd, binding_count, bindings, attribute_count, attributes);
      dev->vertexSlots = seen_bindings;
   }
   return !(dirty & (DIRTY_VERTEX_INPUT | DIRTY_VERTEX_BUFFERS)) || bind_vertex_buffers(dev);
}

/* Those of dev->stage[].bound which are in `mask`. */
static bool bind_shader_objects(Device *dev, VkCommandBuffer cmd, uint32_t mask)
{
   if (!mask)
      return true;
   if (dev->native.next)
      return native_shaders(dev, mask);
   VkShaderStageFlagBits stages[GRAPHICS_STAGE_COUNT];
   VkShaderEXT shaders[GRAPHICS_STAGE_COUNT];
   uint32_t count = 0;
   for (; mask; mask &= mask - 1) {
      const uint32_t s = __builtin_ctz(mask);
      stages[count] = VkShaderStageFlagBits(graphics_stage_flag(s));
      shaders[count++] = dev->stage[s].bound;
   }
   dev->vk.CmdBindShadersEXT(cmd, count, stages, shaders);
   return true;
}

static bool bind_shaders(Device *dev, VkCommandBuffer cmd)
{
   Shader *vs = dev->stage[STAGE_VS].shader;
   Shader *gs = dev->stage[STAGE_GS].shader;
   Shader *ps = dev->stage[STAGE_PS].shader;
   Shader *hs = dev->stage[STAGE_HS].shader;
   Shader *ds = dev->stage[STAGE_DS].shader;
   if (!vs)
      return false;
   /* The classes of the inputs, see ElementLayout::numericClasses. Mostly all
    * of them are zero, for floating-point numbers. */
   const uint32_t classes = dev->inputLayout ? dev->inputLayout->numericClasses : 0;
   const uint32_t vs_key = classes ? classes & register_pairs(vs->inputRegisters) : 0;
   // Low16 encode output numeric classes, bit31 encodes dual-source. The
   // high bits distinguish the actual storage sample count, for the shaders
   // which can tell.
   uint64_t ps_key = 0;
   if (ps) {
      for (uint32_t mask = ps->outputRegisters; mask; mask &= mask - 1) {
         const uint32_t reg = __builtin_ctz(mask);
         const View *view = dev->rtv[reg];
         /* What nobody takes may as well be what the shader declares. */
         ps_key |= view ? ((view->formatFlags & FMT_UINT) ? 1u : (view->formatFlags & FMT_SINT) ? 2u : 0u) << (2 * reg)
                        : ps->outputClasses & (3u << (2 * reg));
      }
      if (ps->sampleKey && dev->renderSamples > VK_SAMPLE_COUNT_1_BIT) {
         uint64_t samples = uint64_t(dev->renderSamples - 1) << 32;
         if (dev->rasterizer && dev->rasterizer->forceSampleCount && dev->rasterizer->samples == VK_SAMPLE_COUNT_1_BIT)
            samples |= PS_FORCED_SINGLE_COVERAGE_BIT;
         ps_key |= samples & ps->sampleKey;
      }
      if (blend_uses_dual_source(dev->blend))
         ps_key |= 1u << 31;
   }
   constexpr uint32_t VS = 1 << STAGE_VS, PS = 1 << STAGE_PS;
   const uint32_t changed = (dev->dirty & DIRTY_SHADERS) >> DIRTY_SHADERS_SHIFT |
                            (vs_key != dev->vsKey ? VS : 0) | (ps_key != dev->psKey ? PS : 0);
   if (!changed && !(dev->dirty & DIRTY_STATIC))
      return true;
   auto note_shaders = [&](VkShaderEXT vertex, VkShaderEXT pixel) {
      if (dev->vk.GmShader.upload)
         dev->stats.gm20bBound(vertex && vertex == vs->gm20bBase,
                               ps && pixel && pixel == ps->gm20bBase);
   };
   const bool passthrough = gs && gs->soPassthrough;
   if (!(changed & ~(VS | PS)) && !(dev->dirty & DIRTY_STATIC) && !passthrough) {
      /* The usual case. What the two are does not depend on each other, nor
       * on the other stages, unless the vertex shader captures its outputs. */
      VkShaderEXT &vertex = dev->stage[STAGE_VS].bound, &pixel = dev->stage[STAGE_PS].bound;
      const VkShaderEXT v = changed & VS ? first_shader_variant(vs, vs_key) : vertex;
      const VkShaderEXT p = !(changed & PS) ? pixel : ps ? first_shader_variant(ps, ps_key) : VK_NULL_HANDLE;
      if (!v || (ps && !p))
         return false;
      const uint32_t others = (vertex != v ? VS : 0) | (pixel != p ? PS : 0);
      vertex = v;
      pixel = p;
      if (!bind_shader_objects(dev, cmd, others))
         return false;
      note_shaders(v, p);
      dev->vsKey = vs_key;
      dev->psKey = ps_key;
      return true;
   }
   VkShaderEXT handles[GRAPHICS_STAGE_COUNT]{};
   if (passthrough && !ds) handles[STAGE_VS] = shader_variant(vs, vs_key, gs->so);
   else handles[STAGE_VS] = shader_variant(vs, vs_key);
   if (gs && !passthrough) handles[STAGE_GS] = shader_variant(gs, 0);
   if (ps) handles[STAGE_PS] = shader_variant(ps, ps_key);
   if (hs && ds) {
      handles[STAGE_HS] = shader_variant(hs, 0);
      handles[STAGE_DS] = passthrough ? shader_variant(ds, hs->tessIoMask, gs->so) : shader_variant(ds, hs->tessIoMask);
   }
   if (!handles[STAGE_VS] || (gs && !passthrough && !handles[STAGE_GS]) || (ps && !handles[STAGE_PS]) ||
       (hs && (!handles[STAGE_HS] || !handles[STAGE_DS])))
      return false;
   uint32_t others = 0;
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
      if (!dev->caps->graphicsStageSupported(s))
         continue;
      if (dev->stage[s].bound == handles[s] && !(dev->dirty & DIRTY_STATIC))
         continue;
      others |= 1u << s;
      dev->stage[s].bound = handles[s];
   }
   if (!bind_shader_objects(dev, cmd, others))
      return false;
   note_shaders(handles[STAGE_VS], handles[STAGE_PS]);
   dev->vsKey = vs_key;
   dev->psKey = ps_key;
   return true;
}

/* What constants, textures and samplers change. Nothing else in a draw
 * depends on that. */
constexpr uint32_t DIRTY_SLOTS = DIRTY_CONSTANTS | DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS;
constexpr uint32_t DIRTY_INPUT_BUFFERS = DIRTY_VERTEX_BUFFERS | DIRTY_INDEX_BUFFER;

/* What a draw writes besides the targets. */
struct DrawOutput {
   uint64_t uavs = 0;
   bool capturing = false;
   explicit operator bool() const { return uavs || capturing; }
};

/* State which draw_valid() depends on. */
constexpr uint32_t DIRTY_VALIDITY = DIRTY_SHADERS | DIRTY_TOPOLOGY | DIRTY_VIEWPORTS | DIRTY_RASTERIZER;

/* False when Direct3D defines the draw as a no-op, or it is not supported. */
static bool draw_valid(const Device *dev, DrawOutput *output)
{
   if (!dev->stage[STAGE_VS].shader)
      return false;
   const Shader *hs = dev->stage[STAGE_HS].shader, *ds = dev->stage[STAGE_DS].shader;
   const UINT points = patch_points(dev->topology);
   if (points || hs || ds) {
      if (!points || !hs || !ds || points != hs->inputControlPoints || hs->tessDomain != ds->tessDomain)
         return false;
   }
   for (UINT s = 0; s < GRAPHICS_STAGE_COUNT; ++s)
      if (const Shader *sh = dev->stage[s].shader) output->uavs |= sh->uavMask;
   const Shader *gs = dev->stage[STAGE_GS].shader;
   output->capturing = gs && gs->so && gs->so->stride && dev->soTargets[0];
   if (!dev->viewportCount && !*output) return false;
   if (dev->rasterizer && dev->rasterizer->samples > VK_SAMPLE_COUNT_1_BIT &&
       (dev->dsv || !(dev->caps->tirColorSamples & dev->rasterizer->samples))) {
      bool attachments = dev->dsv != nullptr;
      for (const View *rtv : dev->rtv) attachments |= rtv != nullptr;
      if (attachments) {
         // Older NVK and other Vulkan implementations retain the original
         // rejection. The separate private query proves the color-TIR contract.
         trace_message("Forced multisampling with an attachment is unsupported");
         return false;
      }
   }
   return true;
}

/* Orders the draw after everything it depends on and leaves a render pass
 * open for it. */
static bool enter_pass(Device *dev, const DrawOutput &output)
{
   ImageStorage *writes[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT + 1 + D3D_UAV_SLOTS];
   UINT count = 0;
   for (UINT i = 0; i < D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
      if (dev->rtv[i]) writes[count++] = &dev->rtv[i]->res->storage;
   if (dev->dsv) writes[count++] = &dev->dsv->res->storage;
   const UINT attachments = count;
   /* With nothing to draw into nothing is recorded. No resource may be noted
    * as used then: that would be until a submission which might never come. */
   if (!attachments && !output && !dev->rendering)
      return false;
   flush_pending_clears(dev, dev->dsv ? dev->dsv : dev->rtv[0]);
   for (uint64_t mask = output.uavs; mask; mask &= mask - 1) {
      const View *v = dev->graphicsUav[__builtin_ctzll(mask)];
      if (v && v->res->kind == ResKind::Image) writes[count++] = &v->res->storage;
   }
   if (!prepare_image_writes(dev, writes, count))
      return false;
   const bool samplesDepth = prepare_reads(dev);
   /* A draw does not wait for the clears its pass begins with. */
   if (samplesDepth)
      flush_pending_clears(dev, nullptr);
   // SO targets may have been read as vertex/indirect data in the preceding
   // draw. Order those reads as well as earlier SO writes before capturing.
   if (output.capturing) end_rendering(dev);
   if (output.uavs) {
      // UAVs can read and write in the same draw, including after an SRV or
      // indirect read in the previous draw. Complete these uses before the pass.
      end_rendering(dev);
      for (UINT i = attachments; i < count; ++i)
         image_use(dev, *writes[i], false);
   } else if (!output.capturing) {
      barrier_for_read(dev, dev->bufferWriteSerial);
   }
   if (FAILED(dev->lost) || (!dev->rendering && !begin_rendering(dev, bool(output))))
      return false;
   // The buffer barrier, stream output or a UAV can close the old pass
   // after prepare_reads(). Record the read in the pass that gets the draw.
   dev->depthSampled |= samplesDepth;
   return cmd_mark(dev);
}

/* Does a shader read an image which the open pass writes? Every draw then
 * has to wait for the one before. */
static bool reads_targets(const Device *dev)
{
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; s++) {
      const Shader *shader = dev->stage[s].shader;
      for (uint32_t word = 0; shader && word < shader->srvWords; word++) {
         for (uint32_t mask = shader->srvMask[word]; mask; mask &= mask - 1) {
            const View *view = dev->stage[s].srv[word * 32 + __builtin_ctz(mask)];
            if (view && view->res->kind == ResKind::Image && view->res->storage.writeSerial > dev->barrierSerial)
               return true;
         }
      }
   }
   return false;
}

static bool prepare_draw_once(Device *dev, bool indexed)
{
   if (FAILED(dev->lost) || (indexed && (!dev->indexBuffer || !dev->indexBuffer->slice)))
      return false;
   DrawOutput output;
   if (!dev->passReady || (dev->dirty & DIRTY_VALIDITY)) {
      if (!draw_valid(dev, &output))
         return false;
      if (output)
         dev->passReady = false;
   }
   /* Another number of samples has ended the pass already. */
   if (dev->native.next && (dev->dirty & DIRTY_SHADERS) && !native_fits(dev))
      end_rendering(dev);
   /* Only a draw which reads one aspect and writes the other leaves both set. */
   if (dev->rendering && (dev->depthWritten ? dev->depthSampled : (dev->dirty & DIRTY_DEPTH_STENCIL) != 0) &&
       writes_depth(dev))
      depth_written(dev);
   /* This ends the pass if a new resource has to be waited for. */
   if (dev->passReady && (dev->dirty & (DIRTY_SHADERS | DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS)))
      prepare_new_reads(dev);
   if (!dev->passReady && !enter_pass(dev, output))
      return false;
   const VkCommandBuffer cmd = dev->cmd; /* NVK's, for a pass of NVK's */
   constexpr uint32_t shaderState = DIRTY_SHADERS | DIRTY_RASTERIZER | DIRTY_BLEND | DIRTY_VERTEX_INPUT | DIRTY_STATIC;
   if ((dev->dirty & shaderState) && !bind_shaders(dev, cmd))
      return false;
   constexpr uint32_t bindings = DIRTY_SLOTS | DIRTY_GRAPHICS_UAVS | DIRTY_INDEX_BUFFER | DIRTY_QUERIES |
                                 (DIRTY_SHADERS & ~dirty_shader(STAGE_GS));
   if ((dev->dirty & ~bindings) && !emit_state(dev, cmd))
      return false;
   if ((dev->dirty & DIRTY_CONSTANTS) && !bind_constant_buffers(dev, cmd))
      return false;
   if (!bind_textures(dev, cmd))
      return false;
   if (output.uavs && (dev->dirty & DIRTY_GRAPHICS_UAVS) && !bind_graphics_uavs(dev, cmd))
      return false;
   if (indexed && (dev->dirty & DIRTY_INDEX_BUFFER)) {
      if (!bind_index_buffer(dev))
         return false;
      dev->dirty &= ~DIRTY_INDEX_BUFFER;
   }
   for (uint64_t mask = output.uavs; mask; mask &= mask - 1) {
      View *v = dev->graphicsUav[__builtin_ctzll(mask)];
      if (!v) continue;
      if (v->res->kind == ResKind::Image) {
         image_use(dev, v->res->storage, true);
      } else {
         buffer_use(dev, v->res, true);
         buffer_written(dev);
      }
   }
   if (dev->dirty & DIRTY_QUERIES)
      queries_update(dev);
   if (FAILED(dev->lost)) return false;
   dev->dirty &= DIRTY_INDEX_BUFFER;
   if (!dev->passReady)
      dev->passReady = !output && !reads_targets(dev);
   return true;
}

/* Opens a render pass with all bound state applied. It is one from here, or
 * one of NVK's in Device::cmd. False when Direct3D defines the draw as a no-op. */
static bool prepare_draw(Device *dev, bool indexed)
{
   const bool ready = prepare_draw_once(dev, indexed);
   if (!dev->native.again)
      return ready;
   /* Now it is known that NVK has to record the pass. */
   dev->native.again = false;
   return prepare_draw_once(dev, indexed);
}

static bool bind_changed_textures(Device *dev)
{
   RemovalOnlyErrorScope errors(dev);
   prepare_new_reads(dev);
   return dev->passReady && SUCCEEDED(dev->lost) && bind_textures_direct(dev, dev->cmd);
}

/* Nearly every mesh has buffers of its own. */
[[gnu::noinline]]
static bool bind_changed_buffers(Device *dev, uint32_t dirty)
{
   return (!(dirty & DIRTY_INDEX_BUFFER) || bind_index_buffer(dev)) &&
          (!(dirty & DIRTY_VERTEX_BUFFERS) || bind_vertex_buffers(dev));
}

/* A ready pass has already passed draw_valid() and has no UAV or stream
 * output work. For a color draw without a GS, changing nonempty viewports
 * cannot change validity or rasterizer discard. Revalidate empty viewports
 * and depth/stencil draws in prepare_draw(). */
static inline bool bind_changed_slots(Device *dev, uint32_t dirty)
{
   if ((dirty & ~(DIRTY_SLOTS | DIRTY_INPUT_BUFFERS | DIRTY_QUERIES | DIRTY_CLIP_RECTS)) ||
       !dev->directSrvs ||
       ((dirty & DIRTY_CLIP_RECTS) && ((!dev->native.next && !dev->gmWriter.cursor) || !dev->viewportCount ||
                                       dev->stage[STAGE_GS].shader || dev->dsv)) ||
       ((dirty & DIRTY_INDEX_BUFFER) && (!dev->indexBuffer || !dev->indexBuffer->slice)) ||
       ((dirty & DIRTY_TEXTURES) && !bind_changed_textures(dev)))
      return false;
   // A new read can end the old pass. Update rectangles only after the
   // texture path has established that it remains open.
   if (dirty & DIRTY_CLIP_RECTS)
      emit_clip_rects(dev, dev->cmd, dirty);
   if ((dirty & DIRTY_INPUT_BUFFERS) && !bind_changed_buffers(dev, dirty))
      return false;
   if (dirty & DIRTY_CONSTANTS)
      set_constant_buffers_direct(dev, dev->cmd);
   if (dirty & DIRTY_QUERIES) {
      queries_update(dev);
      if (FAILED(dev->lost)) return false;
   }
   dev->dirty &= ~dirty;
   return true;
}

/* Most draws have the state of the one before or just other slots. */
static inline bool pass_is_ready(Device *dev, bool indexed)
{
   if (!dev->passReady || FAILED(dev->lost))
      return false;
   const uint32_t dirty = dev->dirty & ~(indexed ? 0u : uint32_t(DIRTY_INDEX_BUFFER));
   return !dirty || bind_changed_slots(dev, dirty);
}

/* Scope feedback to one draw. A pass split, failed state bind or internal
 * blit cannot leave feedback active. The next draw resumes the GPU cursor. */
template<typename DrawCommand>
[[gnu::always_inline]] static inline void capture_draw(Device *dev, VkCommandBuffer cmd, DrawCommand draw)
{
   Shader *gs = dev->stage[STAGE_GS].shader;
   Resource *target = dev->soTargets[0];
   if (!gs || !gs->so || !gs->so->stride || !target) {
      draw(cmd);
      return;
   }
   const VkBuffer buffer = slice_buffer(dev, target->slice), counter = slice_buffer(dev, target->soCounter);
   if (!buffer || !counter)
      return;
   dev->vk.CmdBindTransformFeedbackBuffersEXT(cmd, 0, 1, &buffer, &target->slice.offset, &target->size);
   dev->vk.CmdBeginTransformFeedbackEXT(cmd, 0, 1, &counter, &target->soCounter.offset);
   draw(cmd);
   dev->vk.CmdEndTransformFeedbackEXT(cmd, 0, 1, &counter, &target->soCounter.offset);
   target->soVertexStride = gs->so->stride;
   target->soCounterLastUse = dev->recordingSeq();
   buffer_use(dev, target, true);
   buffer_written(dev);
}

template<typename DrawCommand>
[[gnu::always_inline]] static inline void record_draw(Device *dev, bool indexed, DrawCommand draw)
{
   if (pass_is_ready(dev, indexed)) {
      ++dev->stats.draws;
      draw(dev->cmd);
      return;
   }
   RemovalOnlyErrorScope errors(dev);
   if (!prepare_draw(dev, indexed)) return;
   ++dev->stats.draws;
   capture_draw(dev, dev->cmd, draw);
}

/* Flush through the NVK recorder only if shader, descriptor or dynamic
 * state changed. State emission can roll the push buffer. Never retain
 * the previous allocation's cursor, bounds or header across it. */
static inline uint32_t pending_state(const nvk_tgd3d_gm20b_writer &w)
{
   uint32_t bits = *w.shaders | *w.descriptors;
   for (unsigned i = 0; i < NVK_TGD3D_GM20B_DYNAMIC_WORDS; ++i)
      bits |= w.dynamic[i];
   return bits;
}

/* One complete GM20B MME call in a pass of NVK's. False if NVK has to record
 * the draw itself. */
template<bool indexed>
static bool macro_draw(Device *dev, UINT count, UINT instances, UINT start, INT base, UINT firstInstance)
{
   const auto &api = dev->vk.Gm20bDraw;
   const auto &w = dev->gmWriter;
   if (!w.cursor || !count || !instances || *w.result != VK_SUCCESS)
      return false;
   const bool prepare = pending_state(w) != 0;
   if (prepare) {
      api.prepare(dev->cmd);
      if (*w.result != VK_SUCCESS || pending_state(w))
         return false;
   }

   constexpr int words = indexed ? 7 : 6;
   uint32_t *dst = *w.cursor;
   if (!dst || !*w.bound || *w.bound - dst < words)
      return false;

   /* firstIndex is in elements. Preserve the two's-complement bits of a
    * negative base vertex. */
   dst[0] = indexed ? api.draw_indexed : api.draw;
   dst[1] = 0; /* draw index */
   dst[2] = count;
   dst[3] = instances;
   dst[4] = start;
   if constexpr (indexed)
      dst[5] = uint32_t(base);
   dst[indexed ? 6 : 5] = firstInstance;
   /* As in nvk_cmd_buffer_push_commit, no continuation may amend
    * a completed packet. NVK alone rolls or allocates push memory. */
   *w.limit = dst + words;
   *w.cursor = dst + words;
   *w.last = nullptr;
   ++dev->stats.gm20bDraws;
   dev->stats.gm20bPrepared += prepare;
   return true;
}

template<bool indexed>
[[gnu::noinline]] static void
changed_draw(Device *dev, UINT count, UINT instances, UINT start,
             INT base, UINT firstInstance)
{
   auto ordinary = [=](VkCommandBuffer cmd) {
      if (count && instances)
         ++dev->stats.gm20bFallbacks;
      if constexpr (indexed)
         dev->vk.CmdDrawIndexed(cmd, count, instances, start, base, firstInstance);
      else
         dev->vk.CmdDraw(cmd, count, instances, start, firstInstance);
   };
   if (pass_is_ready(dev, indexed)) {
      ++dev->stats.draws;
      if (dev->native.next)
         native_draw<indexed>(dev, count, instances, start, base, firstInstance);
      else if (!macro_draw<indexed>(dev, count, instances, start, base, firstInstance))
         ordinary(dev->cmd);
      return;
   }
   RemovalOnlyErrorScope errors(dev);
   if (!prepare_draw(dev, indexed)) return;
   ++dev->stats.draws;
   if (dev->native.next)
      native_draw<indexed>(dev, count, instances, start, base, firstInstance);
   else if (!dev->passReady || !macro_draw<indexed>(dev, count, instances, start, base, firstInstance))
      capture_draw(dev, dev->cmd, ordinary);
}

template<bool indexed>
[[gnu::always_inline]] static inline void
direct_draw(Device *dev, UINT count, UINT instances, UINT start,
            INT base, UINT firstInstance)
{
   /* The state of the draw before, in a pass which is recorded here. */
   if (dev->native.next && !(dev->dirty & ~(indexed ? 0u : uint32_t(DIRTY_INDEX_BUFFER))) &&
       dev->passReady && SUCCEEDED(dev->lost)) {
      ++dev->stats.draws;
      native_draw<indexed>(dev, count, instances, start, base, firstInstance);
      return;
   }
   changed_draw<indexed>(dev, count, instances, start, base, firstInstance);
}

static void APIENTRY Draw(D3D10DDI_HDEVICE hDevice, UINT count, UINT start)
{
   Device *dev = D(hDevice);
   record_draw(dev, false, [&](VkCommandBuffer cmd) { dev->vk.CmdDraw(cmd, count, 1, start, 0); });
}

static void APIENTRY DrawIndexed(D3D10DDI_HDEVICE hDevice, UINT count, UINT start, INT base)
{
   Device *dev = D(hDevice);
   record_draw(dev, true, [&](VkCommandBuffer cmd) { dev->vk.CmdDrawIndexed(cmd, count, 1, start, base, 0); });
}

static void APIENTRY DrawInstanced(D3D10DDI_HDEVICE hDevice, UINT count, UINT instances, UINT start,
                                   UINT start_instance)
{
   Device *dev = D(hDevice);
   record_draw(dev, false, [&](VkCommandBuffer cmd) { dev->vk.CmdDraw(cmd, count, instances, start, start_instance); });
}

static void APIENTRY DrawIndexedInstanced(D3D10DDI_HDEVICE hDevice, UINT count, UINT instances,
                                          UINT start, INT base, UINT start_instance)
{
   Device *dev = D(hDevice);
   record_draw(dev, true, [&](VkCommandBuffer cmd) { dev->vk.CmdDrawIndexed(cmd, count, instances, start, base, start_instance); });
}

static void APIENTRY GmDraw(D3D10DDI_HDEVICE hDevice, UINT count, UINT start)
{
   Device *dev = D(hDevice);
   direct_draw<false>(dev, count, 1, start, 0, 0);
}

static void APIENTRY GmDrawIndexed(D3D10DDI_HDEVICE hDevice, UINT count, UINT start, INT base)
{
   Device *dev = D(hDevice);
   direct_draw<true>(dev, count, 1, start, base, 0);
}

static void APIENTRY GmDrawInstanced(D3D10DDI_HDEVICE hDevice, UINT count, UINT instances, UINT start,
                                   UINT start_instance)
{
   Device *dev = D(hDevice);
   direct_draw<false>(dev, count, instances, start, 0, start_instance);
}

static void APIENTRY GmDrawIndexedInstanced(D3D10DDI_HDEVICE hDevice, UINT count, UINT instances,
                                          UINT start, INT base, UINT start_instance)
{
   Device *dev = D(hDevice);
   direct_draw<true>(dev, count, instances, start, base, start_instance);
}

bool gm_draw_entries(const Device *dev, D3D10DDI_DEVICEFUNCS *t, CommonDdi mode)
{
   const auto &api = dev->vk.Gm20bDraw;
   if (!api.bind || !api.prepare || api.owner != dev->vkdev)
      return false;
   TGD3D_COMMON_ENTRY(t, pfnDraw, GmDraw, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawIndexed, GmDrawIndexed, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawInstanced, GmDrawInstanced, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawIndexedInstanced, GmDrawIndexedInstanced, mode);
   return true;
}

/* For draws which only NVK records so far, in a pass of its own. */
struct NativeRefusal {
   Device *dev;
   explicit NativeRefusal(Device *device) : dev(device)
   {
      if (dev->native.next)
         end_rendering(dev);
      dev->native.refused = true;
   }
   ~NativeRefusal() { dev->native.refused = false; }
   NativeRefusal(const NativeRefusal &) = delete;
   NativeRefusal &operator=(const NativeRefusal &) = delete;
};

static void draw_indirect(Device *dev, Resource *args, UINT offset, bool indexed)
{
   RemovalOnlyErrorScope errors(dev);
   if (FAILED(dev->lost))
      return;
   const VkDeviceSize bytes = indexed ? sizeof(VkDrawIndexedIndirectCommand) : sizeof(VkDrawIndirectCommand);
   if (!args || args->dev != dev || args->kind != ResKind::Buffer || !args->slice ||
       !(args->misc & D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS) ||
       (offset & 3) || offset > args->size || bytes > args->size - offset ||
       offset > args->slice.size || bytes > args->slice.size - offset ||
       resource_is_offered(args)) {
      TG_ERROR(dev, E_INVALIDARG);
      return;
   }
   if (!dev->caps->drawIndirectFirstInstance) {
      TG_ERROR(dev, DXGI_ERROR_UNSUPPORTED);
      return;
   }
   NativeRefusal refusal(dev);
   /* The argument buffer stays on the GPU. prepare_draw orders preceding
    * buffer writes before indirect reads; retirement follows the same real
    * completion sequence as vertex/index buffers, including after renaming. */
   record_draw(dev, indexed, [&](VkCommandBuffer cmd) {
      const VkBuffer buffer = slice_buffer(dev, args->slice);
      if (!buffer)
         return;
      buffer_use(dev, args);
      if (indexed)
         dev->vk.CmdDrawIndexedIndirect(cmd, buffer, args->slice.offset + offset, 1, bytes);
      else
         dev->vk.CmdDrawIndirect(cmd, buffer, args->slice.offset + offset, 1, bytes);
   });
}

void APIENTRY DrawIndirect11(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE args, UINT offset)
{
   draw_indirect(D(device), static_cast<Resource *>(args.pDrvPrivate), offset, false);
}

void APIENTRY DrawIndexedIndirect11(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE args, UINT offset)
{
   draw_indirect(D(device), static_cast<Resource *>(args.pDrvPrivate), offset, true);
}

static void APIENTRY DrawAuto(D3D10DDI_HDEVICE hDevice)
{
   Device *dev = D(hDevice);
   if (FAILED(dev->lost))
      return;
   RemovalOnlyErrorScope errors(dev);
   if (!dev->caps || !dev->caps->transformFeedback) { TG_ERROR(dev, E_NOTIMPL); return; }
   const VertexBinding &vb = dev->vb[0];
   Resource *source = vb.buffer;
   if (!source || !source->soCounter || !source->soVertexStride) return;
   NativeRefusal refusal(dev);
   record_draw(dev, false, [&](VkCommandBuffer cmd) {
      const VkBuffer counter = slice_buffer(dev, source->soCounter);
      if (!counter)
         return;
      source->soCounterLastUse = dev->recordingSeq();
      buffer_use(dev, source);
      dev->vk.CmdDrawIndirectByteCountEXT(cmd, 1, 0, counter, source->soCounter.offset, vb.offset, source->soVertexStride);
   });
}

/* ------------------------------------------------------------------ */

/* Can two views reach the same texels? */
static bool overlap(const View &a, const View &b)
{
   const ImageStorage &x = a.res->storage, &y = b.res->storage;
   if (x.image != y.image) /* An allocation which is made to be opened can have two images here. */
      return (x.preinitialized || x.externalShared) && (y.preinitialized || y.externalShared);
   const VkImageSubresourceRange &p = a.info.subresourceRange, &q = b.info.subresourceRange;
   return p.baseMipLevel == q.baseMipLevel && p.baseArrayLayer < q.baseArrayLayer + q.layerCount &&
          q.baseArrayLayer < p.baseArrayLayer + p.layerCount;
}

static void clear_view(Device *dev, View *view, VkImageAspectFlags aspects, const VkClearValue &value)
{
   if (!view || view->res->kind != ResKind::Image)
      return;
   if (dev->rendering) {
      /* Clear inside the open pass when the view is one of its attachments. */
      VkClearAttachment attachment = {};
      attachment.aspectMask = aspects;
      attachment.clearValue = value;
      bool bound = view == dev->dsv;
      for (uint32_t i = 0; i < dev->boundColorCount && !bound; i++) {
         if (dev->rtv[i] == view) {
            attachment.colorAttachment = i;
            bound = true;
         }
      }
      if (bound && view->width == dev->renderWidth && view->height == dev->renderHeight &&
          (view != dev->dsv || depth_written(dev))) {
         if (dev->native.next) {
            NativeClear clear;
            clear.area = {dev->renderWidth, dev->renderHeight};
            clear.layers = view->layers;
            clear.value = value.depthStencil;
            clear.depth = aspects & VK_IMAGE_ASPECT_DEPTH_BIT;
            clear.stencil = aspects & VK_IMAGE_ASPECT_STENCIL_BIT;
            if (aspects & VK_IMAGE_ASPECT_COLOR_BIT) {
               clear.colors = 1u << attachment.colorAttachment;
               clear.color[attachment.colorAttachment] = &value.color;
            }
            native_clear(dev, clear);
            return;
         }
         const VkClearRect rect = {{{0, 0}, {dev->renderWidth, dev->renderHeight}}, 0, view->layers};
         dev->vk.CmdClearAttachments(dev->cmd, 1, &attachment, 1, &rect);
         return;
      }
      end_rendering(dev);
   }
   for (auto &clear : dev->pendingClears) {
      if (clear.view == view) {
         if (aspects & VK_IMAGE_ASPECT_COLOR_BIT)
            clear.value = value;
         if (aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
            clear.value.depthStencil.depth = value.depthStencil.depth;
         if (aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
            clear.value.depthStencil.stencil = value.depthStencil.stencil;
         clear.aspects |= aspects;
         return;
      }
   }
   /* Those which wait can happen in any order: each has its own texels. */
   for (const auto &clear : dev->pendingClears) {
      if (overlap(*clear.view, *view)) {
         flush_pending_clears(dev, nullptr);
         break;
      }
   }
   dev->pendingClears.push_back({view, value, aspects});
}

static void APIENTRY ClearRenderTargetView(D3D10DDI_HDEVICE hDevice, D3D10DDI_HRENDERTARGETVIEW hView,
                                           FLOAT color[4])
{
   Device *dev = D(hDevice);
   View *view = static_cast<View *>(hView.pDrvPrivate);
   VkClearValue value = {};
   if (view->formatFlags & FMT_UINT) {
      for (int i = 0; i < 4; i++)
         value.color.uint32[i] = color[i] <= 0.0f ? 0u : (uint32_t)color[i];
   } else if (view->formatFlags & FMT_SINT) {
      for (int i = 0; i < 4; i++)
         value.color.int32[i] = (int32_t)color[i];
   } else {
      memcpy(value.color.float32, color, sizeof(float) * 4);
      if (view->formatFlags & FMT_ALPHA_ONE)
         value.color.float32[3] = 1.0f;
   }
   clear_view(dev, view, VK_IMAGE_ASPECT_COLOR_BIT, value);
}

static void APIENTRY ClearDepthStencilView(D3D10DDI_HDEVICE hDevice, D3D10DDI_HDEPTHSTENCILVIEW hView,
                                           UINT flags, FLOAT depth, UINT8 stencil)
{
   Device *dev = D(hDevice);
   View *view = static_cast<View *>(hView.pDrvPrivate);
   VkImageAspectFlags aspects = 0;
   if ((flags & D3D10_DDI_CLEAR_DEPTH) && !(view->dsvFlags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH))
      aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
   if ((flags & D3D10_DDI_CLEAR_STENCIL) && (view->formatFlags & FMT_STENCIL) &&
       !(view->dsvFlags & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL))
      aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
   if (!aspects)
      return;
   VkClearValue value = {};
   value.depthStencil = {depth, stencil};
   clear_view(dev, view, aspects, value);
}

void draw_fill_table(D3D10DDI_DEVICEFUNCS *t, CommonDdi mode)
{
   TGD3D_COMMON_ENTRY(t, pfnDraw, Draw, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawIndexed, DrawIndexed, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawInstanced, DrawInstanced, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawIndexedInstanced, DrawIndexedInstanced, mode);
   TGD3D_COMMON_ENTRY(t, pfnDrawAuto, DrawAuto, mode);
   TGD3D_COMMON_ENTRY(t, pfnClearRenderTargetView, ClearRenderTargetView, mode);
   TGD3D_COMMON_ENTRY(t, pfnClearDepthStencilView, ClearDepthStencilView, mode);
}

}
