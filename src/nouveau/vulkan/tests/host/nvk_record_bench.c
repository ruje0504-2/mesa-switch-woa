/* SPDX-License-Identifier: MIT
 *
 * CPU cost of recording and submitting through the production NVK driver.
 *
 * Usage: nvk-record-bench <libvulkan_nouveau.so> <spirv-dir> [case-substring]
 *
 * Each line reports user-mode instructions, cycles and nanoseconds per
 * operation. Instruction counts are stable on a busy machine and are the first
 * number to compare, but they hide what a single instruction can do, like
 * clearing an array. The cycles show that; they are the best of several passes
 * and vary by some percent. The time is only indicative.
 * Unavailable hardware counters are reported as n/a.
 * Nothing is executed by a GPU, so this says nothing about frame rate.
 *
 * With libnvk_stream_shim.so preloaded instead of the usual shim, each line
 * reports the command words per operation and how many constant buffers they
 * bind. The kernel driver for Windows copies and checks every word, and looks
 * up the address of every constant buffer.
 */
#include "nvk_scene.h"
#include "stream_shim.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <linux/perf_event.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int instruction_fd = -1, cycle_fd = -1;

static int
counter_open(uint64_t event)
{
   struct perf_event_attr attr = {
      .type = PERF_TYPE_HARDWARE,
      .size = sizeof(attr),
      .config = event,
      .exclude_kernel = 1,
      .exclude_hv = 1,
   };
   return syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
}

static uint64_t
counter_read(int fd)
{
   uint64_t value;
   return fd >= 0 && read(fd, &value, sizeof(value)) == sizeof(value) ? value : UINT64_MAX;
}

static uint64_t
now_ns(void)
{
   struct timespec t;
   clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
   return t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}

struct stream_counts {
   uint64_t words, buffers;
};

static void
count_words(void *data, uint32_t channel, const struct nvk_stream_push *pushes, uint32_t count)
{
   struct stream_counts *counts = data;
   for (uint32_t i = 0; i < count; i++) {
      const uint32_t *words = pushes[i].words, n = pushes[i].bytes / 4;
      counts->words += n;
      /* Packets: 1 and 5 with incrementing methods, 3 without, 4 with data */
      for (uint32_t w = 0; words && w < n;) {
         const uint32_t header = words[w++], method = (header & 0xfff) * 4, type = header >> 29;
         const uint32_t value = type == 4 ? header >> 16 & 0x1fff : w < n ? words[w] : 0;
         if (!(header >> 13 & 7) && method >= 0x2410 && method < 0x2410 + 5 * 0x20 && !(method & 0xf))
            counts->buffers += value & 1;
         w += type == 4 ? 0 : header >> 16 & 0x1fff;
      }
   }
}

struct bench {
   struct nvk_host *vk;
   struct scene *s;
   VkCommandBuffer cmd;
   enum scene_ubo_mode mode;
   VkDescriptorPool pool; /* reset before each pass */
   VkDescriptorUpdateTemplate texture_template;
   struct nvk_host_image images[2], multisampled; /* to copy */
};

typedef void (*op_fn)(struct bench *b, unsigned i);

static void
draw(struct bench *b)
{
   b->vk->CmdDrawIndexed(b->cmd, 36, 1, 0, 0, 0);
}

static void
op_draw(struct bench *b, unsigned i)
{
   b->vk->CmdDraw(b->cmd, 3, 1, 0, 0);
}

static void
op_draw_indexed(struct bench *b, unsigned i)
{
   draw(b);
}

static void
set_ubo(struct bench *b, unsigned i)
{
   struct scene *s = b->s;
   const VkPipelineLayout layout = s->layouts[b->mode].pipeline;
   switch (b->mode) {
   case SCENE_UBO_SET:
      b->vk->CmdBindDescriptorSets(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1,
                                   &s->ubo_sets[i % SCENE_SETS], 0, NULL);
      break;
   case SCENE_UBO_DYNAMIC:
      b->vk->CmdBindDescriptorSets(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1,
                                   &s->dynamic_set, SCENE_UBOS,
                                   (const uint32_t[]) {0, (i % SCENE_SETS) * SCENE_STEP, SCENE_STEP});
      break;
#ifdef NVK_TGD3D_BINDING_VERSION
   case SCENE_UBO_DIRECT:
      b->vk->binding.set_constant_buffers(b->cmd, 0, 1, &(struct nvk_tgd3d_constant_buffer) {
         .address = s->constants.address + (i % SCENE_SETS) * SCENE_STEP, .size = SCENE_STEP, .slot = 1,
      });
      break;
#endif
   default: {
      const VkDescriptorBufferInfo info = {s->constants.handle, (i % SCENE_SETS) * SCENE_STEP, SCENE_STEP};
      b->vk->CmdPushDescriptorSetKHR(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1,
                                     &(VkWriteDescriptorSet) {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstBinding = 1,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .pBufferInfo = &info,
      });
      break;
   }
   }
}

static void
op_ubo(struct bench *b, unsigned i)
{
   set_ubo(b, i);
   draw(b);
}

static void
write_ubo_set(struct bench *b, VkDescriptorSet set, unsigned i)
{
   struct scene *s = b->s;
   VkDescriptorBufferInfo infos[SCENE_UBOS];
   VkWriteDescriptorSet writes[SCENE_UBOS];
   for (unsigned k = 0; k < SCENE_UBOS; k++) {
      infos[k] = (VkDescriptorBufferInfo) {s->constants.handle, ((i + k) % SCENE_SETS) * SCENE_STEP, SCENE_STEP};
      writes[k] = (VkWriteDescriptorSet) {
         .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = set,
         .dstBinding = k,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
         .pBufferInfo = &infos[k],
      };
   }
   b->vk->UpdateDescriptorSets(b->vk->device, SCENE_UBOS, writes, 0, NULL);
}

static void
op_ubo_update(struct bench *b, unsigned i)
{
   write_ubo_set(b, b->s->ubo_sets[i % SCENE_SETS], i);
   set_ubo(b, i);
   draw(b);
}

/* A new set per draw from a pool which is reset as a whole: how DXVK works,
 * and tgd3d without the private interface. */
static void
op_ubo_alloc(struct bench *b, unsigned i)
{
   VkDescriptorSet set;
   NVK_HOST_VK(b->vk->AllocateDescriptorSets(b->vk->device, &(VkDescriptorSetAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = b->pool,
      .descriptorSetCount = 1,
      .pSetLayouts = &b->s->layouts[SCENE_UBO_SET].ubo,
   }, &set));
   write_ubo_set(b, set, i);
   b->vk->CmdBindDescriptorSets(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, b->s->layouts[SCENE_UBO_SET].pipeline,
                                0, 1, &set, 0, NULL);
   draw(b);
}

/* A draw of another object like it comes from DXVK: new sets with constants
 * and textures, written with templates, and other buffers. */
static void
op_dxvk(struct bench *b, unsigned i)
{
   struct nvk_host *vk = b->vk;
   struct scene *s = b->s;
   const struct scene_layout *layout = &s->layouts[SCENE_UBO_SET];
   VkDescriptorSet sets[2];
   NVK_HOST_VK(vk->AllocateDescriptorSets(vk->device, &(VkDescriptorSetAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = b->pool,
      .descriptorSetCount = 2,
      .pSetLayouts = (const VkDescriptorSetLayout[2]) {layout->ubo, layout->texture},
   }, sets));
   VkDescriptorBufferInfo buffers[SCENE_UBOS];
   for (unsigned k = 0; k < SCENE_UBOS; k++)
      buffers[k] = (VkDescriptorBufferInfo) {s->constants.handle, ((i + k) % SCENE_SETS) * SCENE_STEP, SCENE_STEP};
   vk->UpdateDescriptorSetWithTemplate(vk->device, sets[0], s->ubo_template, buffers);
   VkDescriptorImageInfo images[2];
   for (unsigned k = 0; k < 2; k++) {
      images[k] = (VkDescriptorImageInfo) {
         s->samplers[k], s->textures[(i + k) % SCENE_TEXTURES].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
      };
   }
   vk->UpdateDescriptorSetWithTemplate(vk->device, sets[1], b->texture_template, images);
   vk->CmdBindDescriptorSets(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout->pipeline, 0, 2, sets, 0, NULL);
   vk->CmdBindVertexBuffers2(b->cmd, 0, 1, &s->geometry.handle, &(VkDeviceSize) {(i % 16) * 1024},
                             &(VkDeviceSize) {4096}, &(VkDeviceSize) {32});
   vk->CmdBindIndexBuffer2KHR(b->cmd, s->geometry.handle, 65536 + (i % 16) * 1024, 1024, VK_INDEX_TYPE_UINT16);
   draw(b);
}

static void
set_texture(struct bench *b, unsigned i)
{
#ifdef NVK_TGD3D_BINDING_VERSION
   if (b->mode == SCENE_UBO_DIRECT) {
      /* One sampler and one image, like PSSetShaderResources */
      uint32_t handles[SCENE_HANDLES];
      scene_handles(b->s, i % SCENE_TEXTURES, handles);
      b->vk->binding.set_handles(b->cmd, 2, 1, &handles[2]);
      return;
   }
#endif
   b->vk->CmdBindDescriptorSets(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, b->s->layouts[b->mode].pipeline,
                                1, 1, &b->s->texture_sets[i % SCENE_TEXTURES], 0, NULL);
}

static void
op_texture(struct bench *b, unsigned i)
{
   set_texture(b, i);
   draw(b);
}

static void
op_vertex_index(struct bench *b, unsigned i)
{
   const VkDeviceSize offset = (i & 63) * 256, size = 32768, stride = 32;
   b->vk->CmdBindVertexBuffers2(b->cmd, 0, 1, &b->s->geometry.handle, &offset, &size, &stride);
   b->vk->CmdBindIndexBuffer2KHR(b->cmd, b->s->geometry.handle, 65536 + offset, 32768, VK_INDEX_TYPE_UINT16);
   draw(b);
}

static void
op_vertex_index_same(struct bench *b, unsigned i)
{
   const VkDeviceSize offset = 0, size = 65536, stride = 32;
   b->vk->CmdBindVertexBuffers2(b->cmd, 0, 1, &b->s->geometry.handle, &offset, &size, &stride);
   b->vk->CmdBindIndexBuffer2KHR(b->cmd, b->s->geometry.handle, 65536, 65536, VK_INDEX_TYPE_UINT16);
   draw(b);
}

static void
op_cull(struct bench *b, unsigned i)
{
   b->vk->CmdSetCullMode(b->cmd, i & 1 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT);
   draw(b);
}

static void
op_blend(struct bench *b, unsigned i)
{
   b->vk->CmdSetColorBlendEnableEXT(b->cmd, 0, 1, &(VkBool32) {i & 1});
   b->vk->CmdSetDepthWriteEnable(b->cmd, !(i & 1));
   draw(b);
}

static void
op_viewport(struct bench *b, unsigned i)
{
   b->vk->CmdSetViewportWithCount(b->cmd, 1, &(VkViewport) {i & 7, 720, 1280, -720, 0, 1});
   b->vk->CmdSetScissorWithCount(b->cmd, 1, &(VkRect2D) {{i & 7, 0}, {1200, 720}});
   draw(b);
}

static void
op_vertex_input(struct bench *b, unsigned i)
{
   b->vk->CmdSetVertexInputEXT(b->cmd, 1, &(VkVertexInputBindingDescription2EXT) {
      .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
      .binding = 0, .stride = 32, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX, .divisor = 1,
   }, 2, (const VkVertexInputAttributeDescription2EXT[]) {
      {
         .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
         .location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = i & 1 ? 0 : 4,
      }, {
         .sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
         .location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 16,
      },
   });
   draw(b);
}

static void
op_push_constants(struct bench *b, unsigned i)
{
   const float data[16] = {i, 1, 2, 3};
   b->vk->CmdPushConstants(b->cmd, b->s->layouts[b->mode].pipeline, VK_SHADER_STAGE_VERTEX_BIT, 0, 64, data);
   draw(b);
}

static void
bind_pipeline(struct bench *b, enum scene_pipeline pipeline)
{
   b->vk->CmdBindPipeline(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, b->s->layouts[b->mode].pipelines[pipeline]);
   draw(b);
}

static void
op_pipeline(struct bench *b, unsigned i)
{
   bind_pipeline(b, i & 1 ? SCENE_PIPELINE_BLENDED : SCENE_PIPELINE_BASIC);
}

static void
op_pipeline_shaders(struct bench *b, unsigned i)
{
   bind_pipeline(b, i & 1 ? SCENE_PIPELINE_MATERIAL : SCENE_PIPELINE_BASIC);
}

static void
op_pipeline_fragment(struct bench *b, unsigned i)
{
   bind_pipeline(b, i & 1 ? SCENE_PIPELINE_FRAGMENT : SCENE_PIPELINE_BASIC);
}

static void
op_pipeline_same(struct bench *b, unsigned i)
{
   bind_pipeline(b, SCENE_PIPELINE_BASIC);
}

static void
bind_shaders(struct bench *b, enum scene_program program)
{
   const VkShaderStageFlagBits stages[2] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   b->vk->CmdBindShadersEXT(b->cmd, 2, stages, b->s->layouts[b->mode].shaders[program]);
   draw(b);
}

static void
op_shader_object(struct bench *b, unsigned i)
{
   bind_shaders(b, i & 1 ? SCENE_CONSTANTS : SCENE_BASIC);
}

static void
op_shader_object_material(struct bench *b, unsigned i)
{
   bind_shaders(b, i & 1 ? SCENE_MATERIAL : SCENE_BASIC);
}

static void
op_shader_object_same(struct bench *b, unsigned i)
{
   bind_shaders(b, SCENE_BASIC);
}

static void
op_render_pass(struct bench *b, unsigned i)
{
   b->vk->CmdEndRendering(b->cmd);
   scene_begin_rendering(b->s, b->cmd, i & 1);
   draw(b);
}

static void
op_barrier(struct bench *b, unsigned i)
{
   b->vk->CmdPipelineBarrier2(b->cmd, &(VkDependencyInfo) {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &(VkMemoryBarrier2) {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
         .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
         .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
      },
   });
   draw(b);
}

static void
op_dispatch(struct bench *b, unsigned i)
{
   b->vk->CmdDispatch(b->cmd, 8, 8, 1);
}

static void
op_dispatch_set(struct bench *b, unsigned i)
{
   b->vk->CmdBindDescriptorSets(b->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->s->compute_layout, 0, 1,
                                &b->s->compute_sets[i & 1], 0, NULL);
   b->vk->CmdDispatch(b->cmd, 8, 8, 1);
}

/* The usual way to tell apart what several dispatches of a shader work on */
static void
op_dispatch_push(struct bench *b, unsigned i)
{
   const float offset[4] = {i, 0, 0, 0};
   b->vk->CmdPushConstants(b->cmd, b->s->compute_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(offset), offset);
   b->vk->CmdDispatch(b->cmd, 8, 8, 1);
}

static void
op_dispatch_pipeline(struct bench *b, unsigned i)
{
   b->vk->CmdBindPipeline(b->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->s->compute[i & 1]);
   b->vk->CmdDispatch(b->cmd, 8, 8, 1);
}

/* The first two 8 KiB slots are bound as shader outputs. */
enum { INDIRECT_BASE = 2 * 8192, INDIRECT_STRIDE = 16, INDIRECT_COUNT = 256 };

static void
op_dispatch_indirect(struct bench *b, unsigned i)
{
   b->vk->CmdDispatchIndirect(b->cmd, b->s->storage.handle,
                              INDIRECT_BASE + (i % INDIRECT_COUNT) * INDIRECT_STRIDE);
}

/* Transfers.  All of them are small, as the GPU does the work for each byte. */

static void
op_copy_buffer(struct bench *b, unsigned i)
{
   b->vk->CmdCopyBuffer(b->cmd, b->s->constants.handle, b->s->storage.handle, 1,
                        &(VkBufferCopy) {(i & 15) * 256, (i & 7) * 4096, 256});
}

static void
op_update_buffer(struct bench *b, unsigned i)
{
   const float data[64] = {i};
   b->vk->CmdUpdateBuffer(b->cmd, b->s->storage.handle, (i & 15) * 256, sizeof(data), data);
}

static void
op_fill_buffer(struct bench *b, unsigned i)
{
   b->vk->CmdFillBuffer(b->cmd, b->s->storage.handle, (i & 15) * 256, 256, i);
}

static const VkImageSubresourceLayers color_layer = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};

static void
op_copy_buffer_image(struct bench *b, unsigned i)
{
   b->vk->CmdCopyBufferToImage(b->cmd, b->s->constants.handle, b->images[i & 1].handle, VK_IMAGE_LAYOUT_GENERAL, 1,
                               &(VkBufferImageCopy) {
      .bufferOffset = (i & 7) * 4096, .imageSubresource = color_layer, .imageExtent = {32, 32, 1},
   });
}

static void
op_copy_image_buffer(struct bench *b, unsigned i)
{
   b->vk->CmdCopyImageToBuffer(b->cmd, b->images[i & 1].handle, VK_IMAGE_LAYOUT_GENERAL, b->s->storage.handle, 1,
                               &(VkBufferImageCopy) {
      .bufferOffset = (i & 7) * 4096, .imageSubresource = color_layer, .imageExtent = {32, 32, 1},
   });
}

static void
op_copy_image(struct bench *b, unsigned i)
{
   b->vk->CmdCopyImage(b->cmd, b->images[i & 1].handle, VK_IMAGE_LAYOUT_GENERAL,
                       b->images[~i & 1].handle, VK_IMAGE_LAYOUT_GENERAL, 1, &(VkImageCopy) {
      .srcSubresource = color_layer, .dstSubresource = color_layer, .extent = {32, 32, 1},
   });
}

static void
op_blit_image(struct bench *b, unsigned i)
{
   b->vk->CmdBlitImage(b->cmd, b->images[i & 1].handle, VK_IMAGE_LAYOUT_GENERAL,
                       b->images[~i & 1].handle, VK_IMAGE_LAYOUT_GENERAL, 1, &(VkImageBlit) {
      .srcSubresource = color_layer, .srcOffsets = {{0, 0, 0}, {64, 64, 1}},
      .dstSubresource = color_layer, .dstOffsets = {{0, 0, 0}, {32, 32, 1}},
   }, VK_FILTER_LINEAR);
}

static void
op_resolve_image(struct bench *b, unsigned i)
{
   b->vk->CmdResolveImage(b->cmd, b->multisampled.handle, VK_IMAGE_LAYOUT_GENERAL,
                          b->images[i & 1].handle, VK_IMAGE_LAYOUT_GENERAL, 1, &(VkImageResolve) {
      .srcSubresource = color_layer, .dstSubresource = color_layer, .extent = {64, 64, 1},
   });
}

static void
op_clear_image(struct bench *b, unsigned i)
{
   b->vk->CmdClearColorImage(b->cmd, b->images[i & 1].handle, VK_IMAGE_LAYOUT_GENERAL,
                             &(VkClearColorValue) {.float32 = {i & 1}}, 1,
                             &(VkImageSubresourceRange) {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
}

/* With what the driver has to do for the next draw.  Compare with
 * render_pass. */
static void
op_copy_image_pass(struct bench *b, unsigned i)
{
   b->vk->CmdEndRendering(b->cmd);
   op_copy_image(b, i);
   scene_begin_rendering(b->s, b->cmd, i & 1);
   draw(b);
}

static void
op_copy_buffer_pass(struct bench *b, unsigned i)
{
   b->vk->CmdEndRendering(b->cmd);
   op_copy_buffer(b, i);
   scene_begin_rendering(b->s, b->cmd, i & 1);
   draw(b);
}

/* A plausible game mix: constants every draw, textures every fourth, vertex
 * and index buffers every second, shaders every sixteenth. */
static void
op_mix(struct bench *b, unsigned i)
{
   if (!(i & 15)) {
      const VkShaderStageFlagBits stages[2] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
      b->vk->CmdBindShadersEXT(b->cmd, 2, stages, b->s->layouts[b->mode].shaders[(i >> 4) & 1]);
      b->vk->CmdSetCullMode(b->cmd, i & 16 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT);
      b->vk->CmdSetColorBlendEnableEXT(b->cmd, 0, 1, &(VkBool32) {(i >> 4) & 1});
   }
   if (!(i & 3))
      set_texture(b, i >> 2);
   if (!(i & 1)) {
      const VkDeviceSize offset = (i & 63) * 256, size = 32768, stride = 32;
      b->vk->CmdBindVertexBuffers2(b->cmd, 0, 1, &b->s->geometry.handle, &offset, &size, &stride);
      b->vk->CmdBindIndexBuffer2KHR(b->cmd, b->s->geometry.handle, 65536 + offset, 32768, VK_INDEX_TYPE_UINT16);
   }
   set_ubo(b, i);
   draw(b);
}

struct bench_case {
   const char *name;
   op_fn op;
   enum scene_ubo_mode mode;
   enum { RECORD, COMPUTE, TRANSFER, SUBMIT, PIPELINE } kind;
};

static const struct bench_case cases[] = {
   {"draw", op_draw, SCENE_UBO_SET, RECORD},
   {"draw_indexed", op_draw_indexed, SCENE_UBO_SET, RECORD},
   {"ubo_set", op_ubo, SCENE_UBO_SET, RECORD},
   {"ubo_set_update", op_ubo_update, SCENE_UBO_SET, RECORD},
   {"ubo_set_alloc", op_ubo_alloc, SCENE_UBO_SET, RECORD},
   {"ubo_dynamic", op_ubo, SCENE_UBO_DYNAMIC, RECORD},
   {"ubo_push", op_ubo, SCENE_UBO_PUSH, RECORD},
   {"texture_set", op_texture, SCENE_UBO_SET, RECORD},
   {"vertex_index", op_vertex_index, SCENE_UBO_SET, RECORD},
   {"vertex_index_same", op_vertex_index_same, SCENE_UBO_SET, RECORD},
   {"cull", op_cull, SCENE_UBO_SET, RECORD},
   {"blend_depth", op_blend, SCENE_UBO_SET, RECORD},
   {"viewport", op_viewport, SCENE_UBO_SET, RECORD},
   {"vertex_input", op_vertex_input, SCENE_UBO_SET, RECORD},
   {"push_constants", op_push_constants, SCENE_UBO_SET, RECORD},
   {"pipeline", op_pipeline, SCENE_UBO_SET, PIPELINE},
   {"pipeline_shaders", op_pipeline_shaders, SCENE_UBO_SET, PIPELINE},
   {"pipeline_fragment", op_pipeline_fragment, SCENE_UBO_SET, PIPELINE},
   {"pipeline_same", op_pipeline_same, SCENE_UBO_SET, PIPELINE},
   {"shader_object", op_shader_object, SCENE_UBO_SET, RECORD},
   {"shader_object_material", op_shader_object_material, SCENE_UBO_SET, RECORD},
   {"shader_object_same", op_shader_object_same, SCENE_UBO_SET, RECORD},
   {"render_pass", op_render_pass, SCENE_UBO_SET, RECORD},
   {"barrier", op_barrier, SCENE_UBO_SET, RECORD},
   {"dxvk_draw", op_dxvk, SCENE_UBO_SET, RECORD},
   {"mix_set", op_mix, SCENE_UBO_SET, RECORD},
   {"mix_dynamic", op_mix, SCENE_UBO_DYNAMIC, RECORD},
   {"mix_push", op_mix, SCENE_UBO_PUSH, RECORD},
   {"tgd3d_ubo", op_ubo, SCENE_UBO_DIRECT, RECORD},
   {"tgd3d_texture", op_texture, SCENE_UBO_DIRECT, RECORD},
   {"tgd3d_mix", op_mix, SCENE_UBO_DIRECT, RECORD},
   {"tgd3d_material", op_shader_object_material, SCENE_UBO_DIRECT, RECORD},
   {"dispatch", op_dispatch, SCENE_UBO_SET, COMPUTE},
   {"dispatch_set", op_dispatch_set, SCENE_UBO_SET, COMPUTE},
   {"dispatch_push", op_dispatch_push, SCENE_UBO_SET, COMPUTE},
   {"dispatch_pipeline", op_dispatch_pipeline, SCENE_UBO_SET, COMPUTE},
   {"dispatch_indirect", op_dispatch_indirect, SCENE_UBO_SET, COMPUTE},
   {"copy_buffer", op_copy_buffer, SCENE_UBO_SET, TRANSFER},
   {"update_buffer", op_update_buffer, SCENE_UBO_SET, TRANSFER},
   {"fill_buffer", op_fill_buffer, SCENE_UBO_SET, TRANSFER},
   {"copy_buffer_image", op_copy_buffer_image, SCENE_UBO_SET, TRANSFER},
   {"copy_image_buffer", op_copy_image_buffer, SCENE_UBO_SET, TRANSFER},
   {"copy_image", op_copy_image, SCENE_UBO_SET, TRANSFER},
   {"blit_image", op_blit_image, SCENE_UBO_SET, TRANSFER},
   {"resolve_image", op_resolve_image, SCENE_UBO_SET, TRANSFER},
   {"clear_image", op_clear_image, SCENE_UBO_SET, TRANSFER},
   {"copy_buffer_pass", op_copy_buffer_pass, SCENE_UBO_SET, RECORD},
   {"copy_image_pass", op_copy_image_pass, SCENE_UBO_SET, RECORD},
   {"submit_draw", op_draw_indexed, SCENE_UBO_SET, SUBMIT},
};

static void
begin_case(struct bench *b, const struct bench_case *c)
{
   nvk_host_begin(b->vk, b->cmd);
   if (c->kind == TRANSFER)
      return;
   if (c->kind == COMPUTE) {
      /* Set up inputs outside both the timed and the counted loop. */
      if (c->op == op_dispatch_pipeline) {
         const float zero[4] = {0};
         b->vk->CmdPushConstants(b->cmd, b->s->compute_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(zero), zero);
      } else if (c->op == op_dispatch_indirect) {
         const VkDispatchIndirectCommand groups = {8, 8, 1};
         NVK_HOST_CHECK(INDIRECT_BASE + INDIRECT_COUNT * INDIRECT_STRIDE <= b->s->storage.size);
         for (unsigned i = 0; i < INDIRECT_COUNT; i++)
            memcpy((uint8_t *)b->s->storage.map + INDIRECT_BASE + i * INDIRECT_STRIDE, &groups, sizeof(groups));
      }
      b->vk->CmdBindPipeline(b->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->s->compute[c->op == op_dispatch_push]);
      b->vk->CmdBindDescriptorSets(b->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->s->compute_layout, 0, 1,
                                   &b->s->compute_sets[0], 0, NULL);
      return;
   }
   scene_begin_rendering(b->s, b->cmd, 0);
   scene_default_state(b->s, b->cmd);
   scene_bind(b->s, b->cmd, c->mode);
   if (c->kind == PIPELINE)
      bind_pipeline(b, SCENE_PIPELINE_BASIC);
   draw(b);
}

static void
end_case(struct bench *b, const struct bench_case *c)
{
   if (c->kind != COMPUTE && c->kind != TRANSFER)
      b->vk->CmdEndRendering(b->cmd);
   NVK_HOST_VK(b->vk->EndCommandBuffer(b->cmd));
}

typedef void (*set_exec_fn)(nvk_stream_exec_fn exec, void *data);

static struct stream_counts
count_case(struct bench *b, const struct bench_case *c, unsigned ops, set_exec_fn set_exec)
{
   struct stream_counts counts = {};
   NVK_HOST_VK(b->vk->ResetDescriptorPool(b->vk->device, b->pool, 0));
   begin_case(b, c);
   for (unsigned i = 0; i < ops; i++)
      c->op(b, i);
   end_case(b, c);
   set_exec(count_words, &counts);
   nvk_host_submit(b->vk, b->cmd);
   set_exec(NULL, NULL);
   return counts;
}

int
main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: %s <driver> <spirv-dir> [case]\n", argv[0]);
      return 2;
   }
   const char *filter = argc > 3 ? argv[3] : NULL;
   const char *repeat = getenv("NVK_BENCH_PASSES");
   unsigned passes = 9;
   if (repeat) {
      char *end;
      errno = 0;
      const unsigned long n = strtoul(repeat, &end, 10);
      /* The loop also runs a warm-up pass. */
      if (repeat[0] < '0' || repeat[0] > '9' || *end || errno || !n || n >= UINT_MAX) {
         fprintf(stderr, "NVK_BENCH_PASSES must be an integer from 1 to %u\n", UINT_MAX - 1);
         return 2;
      }
      passes = n;
   }
   const set_exec_fn set_exec = (set_exec_fn)dlsym(RTLD_DEFAULT, "nvk_stream_set_exec");
   struct nvk_host host;
   struct scene scene;
   nvk_host_open(&host, argv[1], NULL);
   scene_create(&scene, &host, argv[2]);
   instruction_fd = counter_open(PERF_COUNT_HW_INSTRUCTIONS);
   cycle_fd = counter_open(PERF_COUNT_HW_CPU_CYCLES);
   struct bench b = {.vk = &host, .s = &scene};
   b.cmd = nvk_host_command_buffer(&host, scene.commands);
   NVK_HOST_VK(host.CreateDescriptorPool(host.device, &(VkDescriptorPoolCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 8192,
      .poolSizeCount = 2,
      .pPoolSizes = (const VkDescriptorPoolSize[2]) {
         {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4096 * SCENE_UBOS},
         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4096 * 2},
      },
   }, NULL, &b.pool));
   VkDescriptorUpdateTemplateEntry entries[2];
   for (unsigned i = 0; i < 2; i++) {
      entries[i] = (VkDescriptorUpdateTemplateEntry) {
         .dstBinding = i,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
         .offset = i * sizeof(VkDescriptorImageInfo),
         .stride = sizeof(VkDescriptorImageInfo),
      };
   }
   NVK_HOST_VK(host.CreateDescriptorUpdateTemplate(host.device, &(VkDescriptorUpdateTemplateCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
      .descriptorUpdateEntryCount = 2,
      .pDescriptorUpdateEntries = entries,
      .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
      .descriptorSetLayout = scene.layouts[SCENE_UBO_SET].texture,
   }, NULL, &b.texture_template));
   for (unsigned i = 0; i < 2; i++) {
      b.images[i] = nvk_host_image_create(&host, VK_FORMAT_R8G8B8A8_UNORM, 64, 64, VK_SAMPLE_COUNT_1_BIT,
                                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                          VK_IMAGE_USAGE_SAMPLED_BIT);
   }
   b.multisampled = nvk_host_image_create(&host, VK_FORMAT_R8G8B8A8_UNORM, 64, 64, VK_SAMPLE_COUNT_4_BIT,
                                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);

   bool matched = false;
   for (unsigned n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
      const struct bench_case *c = &cases[n];
      if ((filter && !strstr(c->name, filter)) || c->mode >= scene.modes)
         continue;
      matched = true;
      b.mode = c->mode;
      if (set_exec) {
         /* What the second half of the operations adds, or a whole submission */
         const unsigned ops = c->kind == SUBMIT ? 0 : 256;
         const struct stream_counts half = count_case(&b, c, ops, set_exec);
         const struct stream_counts all = ops ? count_case(&b, c, 2 * ops, set_exec) : half;
         printf("%-22s words/op %7.2f   constant buffers/op %5.2f\n", c->name,
                ops ? (double)(all.words - half.words) / ops : all.words,
                ops ? (double)(all.buffers - half.buffers) / ops : all.buffers);
         fflush(stdout);
         continue;
      }
      const unsigned ops = c->kind == SUBMIT ? 64 : 2048;
      uint64_t best_ns = UINT64_MAX, best_cycles = UINT64_MAX, best_instructions = UINT64_MAX;
      for (unsigned pass = 0; pass < passes + 1; pass++) {
         uint64_t t0, t1, c0, c1, i0, i1;
         NVK_HOST_VK(host.ResetDescriptorPool(host.device, b.pool, 0));
         if (c->kind == SUBMIT) {
            t0 = now_ns();
            c0 = counter_read(cycle_fd);
            i0 = counter_read(instruction_fd);
            for (unsigned i = 0; i < ops; i++) {
               begin_case(&b, c);
               end_case(&b, c);
               nvk_host_submit(&host, b.cmd);
            }
            i1 = counter_read(instruction_fd);
            c1 = counter_read(cycle_fd);
            t1 = now_ns();
         } else {
            begin_case(&b, c);
            for (unsigned i = 0; i < 64; i++)
               c->op(&b, i);
            t0 = now_ns();
            c0 = counter_read(cycle_fd);
            i0 = counter_read(instruction_fd);
            for (unsigned i = 0; i < ops; i++)
               c->op(&b, i);
            i1 = counter_read(instruction_fd);
            c1 = counter_read(cycle_fd);
            t1 = now_ns();
            end_case(&b, c);
         }
         if (!pass)
            continue; /* first pass warms allocations */
         if (t1 - t0 < best_ns)
            best_ns = t1 - t0;
         if (c1 != UINT64_MAX && c1 > c0 && c1 - c0 < best_cycles)
            best_cycles = c1 - c0;
         if (i1 != UINT64_MAX && i1 > i0 && i1 - i0 < best_instructions)
            best_instructions = i1 - i0;
      }
      char inst[32] = "n/a", cyc[32] = "n/a";
      if (best_instructions != UINT64_MAX)
         snprintf(inst, sizeof(inst), "%.1f", (double)best_instructions / ops);
      if (best_cycles != UINT64_MAX)
         snprintf(cyc, sizeof(cyc), "%.1f", (double)best_cycles / ops);
      printf("%-22s instructions/op %9s   cycles/op %9s   ns/op %8.1f\n", c->name,
             inst, cyc, (double)best_ns / ops);
      fflush(stdout);
   }

   host.FreeCommandBuffers(host.device, scene.commands, 1, &b.cmd);
   host.DestroyDescriptorPool(host.device, b.pool, NULL);
   host.DestroyDescriptorUpdateTemplate(host.device, b.texture_template, NULL);
   for (unsigned i = 0; i < 2; i++)
      nvk_host_image_finish(&host, &b.images[i]);
   nvk_host_image_finish(&host, &b.multisampled);
   scene_destroy(&scene);
   nvk_host_close(&host);
   if (!matched) {
      fprintf(stderr, "no supported benchmark matched %s\n", filter ? filter : "(all)");
      return 2;
   }
   return 0;
}
