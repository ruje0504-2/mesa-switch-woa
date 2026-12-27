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
 * Nothing is executed by a GPU, so this says nothing about frame rate.
 */
#include "nvk_scene.h"

#include <linux/perf_event.h>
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
   uint64_t value = 0;
   if (fd >= 0 && read(fd, &value, sizeof(value)) != sizeof(value))
      value = 0;
   return value;
}

static uint64_t
now_ns(void)
{
   struct timespec t;
   clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
   return t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}

struct bench {
   struct nvk_host *vk;
   struct scene *s;
   VkCommandBuffer cmd;
   enum scene_ubo_mode mode;
   VkDescriptorPool pool; /* reset before each pass */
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
op_pipeline(struct bench *b, unsigned i)
{
   b->vk->CmdBindPipeline(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, b->s->layouts[b->mode].pipelines[i & 1]);
   draw(b);
}

static void
op_shader_object(struct bench *b, unsigned i)
{
   const VkShaderStageFlagBits stages[2] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   b->vk->CmdBindShadersEXT(b->cmd, 2, stages, b->s->layouts[b->mode].shaders[i & 1]);
   draw(b);
}

static void
op_shader_object_same(struct bench *b, unsigned i)
{
   const VkShaderStageFlagBits stages[2] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   b->vk->CmdBindShadersEXT(b->cmd, 2, stages, b->s->layouts[b->mode].shaders[0]);
   draw(b);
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
   enum { RECORD, COMPUTE, SUBMIT, PIPELINE } kind;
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
   {"shader_object", op_shader_object, SCENE_UBO_SET, RECORD},
   {"shader_object_same", op_shader_object_same, SCENE_UBO_SET, RECORD},
   {"render_pass", op_render_pass, SCENE_UBO_SET, RECORD},
   {"barrier", op_barrier, SCENE_UBO_SET, RECORD},
   {"mix_set", op_mix, SCENE_UBO_SET, RECORD},
   {"mix_dynamic", op_mix, SCENE_UBO_DYNAMIC, RECORD},
   {"mix_push", op_mix, SCENE_UBO_PUSH, RECORD},
   {"tgd3d_ubo", op_ubo, SCENE_UBO_DIRECT, RECORD},
   {"tgd3d_texture", op_texture, SCENE_UBO_DIRECT, RECORD},
   {"tgd3d_mix", op_mix, SCENE_UBO_DIRECT, RECORD},
   {"dispatch", op_dispatch, SCENE_UBO_SET, COMPUTE},
   {"dispatch_set", op_dispatch_set, SCENE_UBO_SET, COMPUTE},
   {"submit_draw", op_draw_indexed, SCENE_UBO_SET, SUBMIT},
};

static void
begin_case(struct bench *b, const struct bench_case *c)
{
   nvk_host_begin(b->vk, b->cmd);
   if (c->kind == COMPUTE) {
      b->vk->CmdBindPipeline(b->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->s->compute);
      b->vk->CmdBindDescriptorSets(b->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, b->s->compute_layout, 0, 1,
                                   &b->s->compute_sets[0], 0, NULL);
      return;
   }
   scene_begin_rendering(b->s, b->cmd, 0);
   scene_default_state(b->s, b->cmd);
   scene_bind(b->s, b->cmd, c->mode);
   if (c->kind == PIPELINE)
      b->vk->CmdBindPipeline(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, b->s->layouts[c->mode].pipelines[0]);
   draw(b);
}

static void
end_case(struct bench *b, const struct bench_case *c)
{
   if (c->kind != COMPUTE)
      b->vk->CmdEndRendering(b->cmd);
   NVK_HOST_VK(b->vk->EndCommandBuffer(b->cmd));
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
   const unsigned passes = repeat ? atoi(repeat) : 9;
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
      .maxSets = 4096,
      .poolSizeCount = 1,
      .pPoolSizes = &(VkDescriptorPoolSize) {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4096 * SCENE_UBOS},
   }, NULL, &b.pool));

   for (unsigned n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
      const struct bench_case *c = &cases[n];
      if ((filter && !strstr(c->name, filter)) || c->mode >= scene.modes)
         continue;
      b.mode = c->mode;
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
         if (c1 - c0 < best_cycles)
            best_cycles = c1 - c0;
         if (i1 - i0 < best_instructions)
            best_instructions = i1 - i0;
      }
      printf("%-20s instructions/op %9.1f   cycles/op %9.1f   ns/op %8.1f\n", c->name,
             (double)best_instructions / ops, (double)best_cycles / ops, (double)best_ns / ops);
      fflush(stdout);
   }

   host.FreeCommandBuffers(host.device, scene.commands, 1, &b.cmd);
   host.DestroyDescriptorPool(host.device, b.pool, NULL);
   scene_destroy(&scene);
   nvk_host_close(&host);
   return 0;
}
