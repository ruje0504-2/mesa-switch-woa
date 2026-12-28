/* SPDX-License-Identifier: MIT
 *
 * Usage: nvk-qmd-check [shaders]
 *
 * Most of a QMD is prepared when a compute shader gets its place in memory
 * (nvk_shader_init_qmd()), and nvk_fill_qmd() only adds what a dispatch
 * contributes.  The result has to be the same, bit for bit, as when NAK writes
 * all of it each time.  This compares both for random shaders, descriptors and
 * sizes, often with fields at their limits.
 */
#include "host_arguments.h"

#include "nvk_cmd_buffer.h"
#include "nvk_descriptor_set.h"
#include "nvk_device.h"
#include "nvk_entrypoints.h"
#include "nvk_physical_device.h"
#include "nvk_shader.h"
#include "nvkmd/nvkmd.h"
#include "nvkmd/windows/submit_abi.h"

#include "vk_alloc.h"
#include "vk_meta.h"

#include "cl90c0.h"
#include "clb197.h"
#include "clb1c0.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SETS = 4, BUFFERS = 8, DISPATCHES = 16, WORDS = TG_GPU_QMD_WORDS };

static uint64_t random_state = 88172645463325252ull;

static uint32_t
pick(uint32_t n)
{
   random_state ^= random_state << 13;
   random_state ^= random_state >> 7;
   random_state ^= random_state << 17;
   return (random_state >> 32) % n;
}

/* Up to max, which comes up often */
static uint32_t
up_to(uint32_t max)
{
   return !pick(4) ? max : pick(4) ? pick(max) + 1 : 0;
}

/* The hardware has 40 bits of addresses, constant buffers start at 256 bytes. */
static uint64_t
address(void)
{
   const uint64_t a = ((uint64_t)pick(1u << 16) << 32 | pick(UINT32_MAX)) << 8;
   return !pick(8) ? 0xffffffff00ull : a & 0xffffffff00ull;
}

static struct nvk_buffer_address
buffer(void)
{
   return pick(6) ? (struct nvk_buffer_address) { .base_addr = address(), .size = up_to(NVK_MAX_CBUF_SIZE + 512) } :
                    (struct nvk_buffer_address) { 0 };
}

static void
random_shader(struct nvk_shader *shader)
{
   memset(shader, 0, sizeof(*shader));
   shader->hdr_addr = pick(1u << 25) * 128ull;
   shader->data_addr = address();
   shader->data_size = up_to(NVK_MAX_CBUF_SIZE + 512);

   struct nak_shader_info *info = &shader->info;
   info->stage = MESA_SHADER_COMPUTE;
   info->num_gprs = up_to(255);
   info->num_control_barriers = up_to(16);
   info->slm_size = up_to(1u << 19);
   info->crs_size = up_to(1u << 20);
   info->cs.smem_size = up_to(48 << 10);
   for (unsigned i = 0; i < 3; i++)
      info->cs.local_size[i] = 1 + up_to(i == 2 ? 63 : 1023);

   struct nvk_cbuf_map *map = &shader->cbuf_map;
   map->cbuf_count = 1 + pick(8);
   map->cbufs[0].type = NVK_CBUF_TYPE_ROOT_DESC;
   for (uint32_t c = 1; c < map->cbuf_count; c++) {
      struct nvk_cbuf *cbuf = &map->cbufs[c];
      cbuf->desc_set = pick(SETS);
      switch (pick(6)) {
      case 0: cbuf->type = NVK_CBUF_TYPE_INVALID; break;
      case 1: cbuf->type = NVK_CBUF_TYPE_SHADER_DATA; break;
      case 2: cbuf->type = NVK_CBUF_TYPE_DESC_SET; break;
      case 3:
         cbuf->type = NVK_CBUF_TYPE_DYNAMIC_UBO;
         cbuf->dynamic_idx = pick(BUFFERS);
         break;
      default:
         cbuf->type = NVK_CBUF_TYPE_UBO_DESC;
         cbuf->dynamic_idx = (pick(3) ? NVK_SET_BUFFERS_START : NVK_PUSH_BUFFERS_START) + pick(BUFFERS + 1);
         cbuf->desc_offset = pick(BUFFERS) * sizeof(union nvk_buffer_descriptor);
      }
   }
}

static void
random_descriptors(struct nvk_descriptor_state *desc, struct nvk_descriptor_set *const *sets,
                   struct nvk_push_descriptor_set *push)
{
   struct nvk_root_descriptor_table *root = (struct nvk_root_descriptor_table *)desc->root;
   for (unsigned s = 0; s < SETS; s++) {
      root->sets[s] = buffer();
      root->sets[s].size = MIN2(root->sets[s].size, NVK_MAX_CBUF_SIZE);
      root->set_dynamic_buffer_start[s] = pick(NVK_MAX_DYNAMIC_BUFFERS - BUFFERS);
      desc->sets[s] = (struct nvk_descriptor_set_binding) { 0 };
      switch (pick(4)) {
      case 0:
         desc->sets[s].type = NVK_DESCRIPTOR_SET_TYPE_NONE;
         break;
      case 1:
         desc->sets[s].type = NVK_DESCRIPTOR_SET_TYPE_PUSH;
         desc->sets[s].push = push;
         desc->sets[s].buffers_start = NVK_PUSH_BUFFERS_START;
         desc->sets[s].buffer_count = ARRAY_SIZE(push->buffers);
         desc->sets[s].buffers = push->buffers;
         break;
      default:
         desc->sets[s].type = NVK_DESCRIPTOR_SET_TYPE_SET;
         desc->sets[s].set = sets[s];
         desc->sets[s].buffers_start = NVK_SET_BUFFERS_START;
         desc->sets[s].buffer_count = sets[s]->buffer_count;
         desc->sets[s].buffers = sets[s]->dynamic_buffers;
      }
      for (unsigned b = 0; b < BUFFERS; b++)
         sets[s]->dynamic_buffers[b].addr = buffer();
   }
   for (unsigned b = 0; b < BUFFERS; b++) {
      const union nvk_buffer_descriptor d = { .addr = buffer() };
      memcpy(&push->data[b * sizeof(d)], &d, sizeof(d));
   }
   for (unsigned b = 0; b < NVK_MAX_DYNAMIC_BUFFERS; b++) {
      const union nvk_buffer_descriptor d = { .addr = buffer() };
      for (unsigned i = 0; i < 4; i++)
         root->dynamic_buffers[i][b] = d.values[i];
   }
}

/* Change only the starting index of a set, without touching any dynamic
 * buffer. A second dispatch with the old layout must keep seeing its table
 * even if a later one uses the same slots with a different starting index.
 * Record into private storage so no kernel or hardware is needed.
 */
static bool
check_dynamic_starts(struct nvk_device *dev)
{
   static struct nvk_cmd_buffer cmd;
   static alignas(256) uint8_t upload[NVK_CMD_MEM_SIZE];
   struct nvkmd_va va = { .addr = 0x100000, .size_B = sizeof(upload) };
   struct nvkmd_mem mem = { .va = &va, .size_B = sizeof(upload) };
   struct nvk_cmd_mem block = { .mem = &mem, .map = upload };
   uint32_t words[1024];
   vk_object_base_init(&dev->vk, &cmd.vk.base, VK_OBJECT_TYPE_COMMAND_BUFFER);
   cmd.upload_mem = &block;
   cmd.push_mem_limit = words + ARRAY_SIZE(words);
   nv_push_init(&cmd.push, words, ARRAY_SIZE(words), UINT8_MAX);
   memset(upload, 0xa5, sizeof(upload));
   dev->printf.bo = &mem;

   struct nvk_shader shader = {
      .info = { .stage = MESA_SHADER_COMPUTE, .num_gprs = 8, .cs.local_size = {1, 1, 1} },
      .cbuf_map = {
         .cbuf_count = 1,
         .cbufs = { { .type = NVK_CBUF_TYPE_ROOT_DESC } },
         .root_reads = { .dynamic_starts = true, .dynamic_buffers = true },
      },
   };
   /* Use the driver's normal compute read mask, including the dynamic
    * starts needed when a root table is reused on a later dispatch.
    */
   const VkCommandBufferBeginInfo begin = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
   };
   nvk_cmd_buffer_begin_compute(&cmd, &begin);
   nvk_cmd_bind_compute_shader(&cmd, &shader);
   struct nvk_descriptor_state *desc = &cmd.state.cs.descriptors;
   struct nvk_root_descriptor_table *cpu = (void *)desc->root;
   cpu->dynamic_buffers[0][0] = 0x40000;
   cpu->dynamic_buffers[0][2] = 0x80000;
   cpu->dynamic_buffers[2][0] = cpu->dynamic_buffers[2][2] = 256;

   const uint8_t first[] = { 2, 2, 0, 0, 2 };
   const struct nvk_root_descriptor_table *tables[ARRAY_SIZE(first)];
   bool ok = true;
   for (unsigned i = 0; i < ARRAY_SIZE(first) && ok; i++) {
      const uint8_t starts[NVK_MAX_SETS] = { [2] = first[i] };
      nvk_descriptor_state_set_dynamic_starts(desc, starts);
      nvk_CmdDispatch(nvk_cmd_buffer_to_handle(&cmd), 1, 1, 1);
      tables[i] = cmd.state.cs.root.map;
      ok = cmd.vk.record_result == VK_SUCCESS && tables[i] != NULL;
      if (i && first[i] == first[i - 1])
         ok &= tables[i] == tables[i - 1];
      for (unsigned j = 0; j <= i && ok; j++) {
         const uint8_t start = tables[j]->set_dynamic_buffer_start[2];
         ok = start == first[j] &&
              tables[j]->dynamic_buffers[0][start] == cpu->dynamic_buffers[0][first[j]];
      }
   }

   dev->printf.bo = NULL;
   vk_object_base_finish(&cmd.vk.base);
   return ok;
}

/* Exercise the 64-bit transfer arithmetic without allocating large buffers.
 * The high address bits must not hide a size or address alignment constraint.
 */
static bool
check_transfer_sizes(void)
{
   const uint64_t high = UINT64_C(1) << 32;
   for (unsigned a = 0; a < 16; a++) {
      for (unsigned b = 0; b < 16; b++) {
         for (unsigned n = 0; n < 16; n++) {
            unsigned chunk = 16;
            while ((a % chunk) || (b % chunk) || (n % chunk))
               chunk /= 2;
            if (1u << vk_meta_copy_buffer_chunk_size_id(high + a, 2 * high + b,
                                                        high + n) != chunk)
               return false;
         }
      }
   }

   for (unsigned chunk = 1; chunk <= 16; chunk *= 2) {
      const uint32_t wg = 128 * chunk;
      const uint32_t max = vk_meta_buffer_max_dispatch_size(INT32_MAX, wg);
      if (max != high - wg ||
          vk_meta_buffer_max_dispatch_size(high / wg, wg) != max ||
          vk_meta_buffer_max_dispatch_size(65535, wg) != 65535 * wg)
         return false;

      for (int i = -1; i <= 1; i++) {
         const uint64_t total = high + (int64_t)i * chunk;
         const uint32_t tail = total - max;
         if ((uint64_t)max + tail != total || !tail || tail > max ||
             DIV_ROUND_UP(max, wg) != max / wg ||
             DIV_ROUND_UP(tail, wg) != (i > 0 ? 2 : 1))
            return false;
      }
   }
   return true;
}

int
main(int argc, char **argv)
{
   const unsigned shaders = host_count(argc, argv, 1, 20000);

   if (!check_transfer_sizes()) {
      printf("FAIL: copy alignment or transfer size limit\n");
      return 1;
   }
   printf("PASS: transfer alignment and dispatch sizes near 4 GiB\n");

   static struct nvk_physical_device pdev;
   pdev.info.cls_eng3d = MAXWELL_B;
   pdev.info.cls_compute = MAXWELL_COMPUTE_B;
   pdev.info.max_smem_per_wg_kB = 48;
   static struct nvk_device dev;
   dev.vk.physical = &pdev.vk;
   dev.vk.alloc = *vk_default_allocator();
   if (!check_dynamic_starts(&dev)) {
      printf("FAIL: dynamic buffer start or shared root table changed incorrectly\n");
      return 1;
   }
   printf("PASS: dynamic buffer starts and root table reuse\n");

   struct nvk_descriptor_set *sets[SETS];
   for (unsigned s = 0; s < SETS; s++) {
      sets[s] = calloc(1, sizeof(*sets[s]) + BUFFERS * sizeof(sets[s]->dynamic_buffers[0]));
      if (!sets[s]) {
         fprintf(stderr, "FAIL: allocating set %u\n", s);
         for (unsigned i = 0; i < s; i++)
            free(sets[i]);
         return 1;
      }
      sets[s]->buffer_count = BUFFERS;
   }
   static struct nvk_push_descriptor_set push;
   static struct nvk_descriptor_state desc;

   unsigned buffers = 0;
   for (unsigned n = 0; n < shaders; n++) {
      struct nvk_shader shader;
      random_shader(&shader);
      if (nvk_shader_init_qmd(&dev, &shader, NULL) != VK_SUCCESS || !shader.qmd) {
         printf("FAIL: shader %u has no QMD\n", n);
         return 1;
      }
      struct nvk_shader slow = shader;
      slow.qmd = NULL;

      for (unsigned d = 0; d < DISPATCHES; d++) {
         random_descriptors(&desc, sets, &push);
         const struct nvk_buffer_address root = { .base_addr = address(), .size = sizeof(desc.root) };
         const uint32_t size[3] = { up_to(INT32_MAX), up_to(UINT16_MAX), up_to(UINT16_MAX) };

         /* Whatever was there before must not show up. */
         uint32_t fast_qmd[WORDS + 1], slow_qmd[WORDS + 1];
         memset(fast_qmd, 0xa5, sizeof(fast_qmd));
         memset(slow_qmd, 0x5a, sizeof(slow_qmd));
         nvk_fill_qmd(&pdev, &shader, &desc, &root, size, fast_qmd, WORDS * 4);
         nvk_fill_qmd(&pdev, &slow, &desc, &root, size, slow_qmd, WORDS * 4);
         if (memcmp(fast_qmd, slow_qmd, WORDS * 4) || fast_qmd[WORDS] != 0xa5a5a5a5 ||
             slow_qmd[WORDS] != 0x5a5a5a5a) {
            if (fast_qmd[WORDS] != 0xa5a5a5a5 || slow_qmd[WORDS] != 0x5a5a5a5a)
               printf("FAIL: shader %u dispatch %u wrote beyond the QMD\n", n, d);
            for (unsigned i = 0; i < WORDS; i++) {
               if (fast_qmd[i] != slow_qmd[i])
                  printf("FAIL: shader %u dispatch %u: word %u is %08x instead of %08x\n", n, d, i, fast_qmd[i],
                         slow_qmd[i]);
            }
            return 1;
         }
         buffers += util_bitcount(fast_qmd[20] & 0xff);
      }
      vk_free(&dev.vk.alloc, shader.qmd);
   }

   /* Later classes have QMDs of another layout. */
   struct nvk_shader shader;
   random_shader(&shader);
   pdev.info.cls_compute = 0xc0c0;
   if (nvk_shader_init_qmd(&dev, &shader, NULL) != VK_SUCCESS || shader.qmd) {
      printf("FAIL: a prepared QMD for a class it does not fit\n");
      return 1;
   }

   for (unsigned s = 0; s < SETS; s++)
      free(sets[s]);
   printf("PASS: %u dispatches with %u constant buffers\n", shaders * DISPATCHES, buffers);
   return 0;
}
