/* SPDX-License-Identifier: MIT
 *
 * Usage: nvk-native-check
 *
 * The tgd3d frontend records render passes itself with what it gets through
 * struct nvk_tgd3d_native_api.  Its own stream checks compare what comes out.
 * This is about who gets the interface, what the driver keeps to itself, the
 * moments at which it takes the 3D engine back, and copies and memory of the
 * frontend's, see native_copies.c.
 *
 * The driver is linked statically.  On Linux it takes the DRM shim, where
 * NOUVEAU_CHIPSET selects a chip which should not have the interface.
 */
#include "nvk_cmd_buffer.h"
#include "nvk_device.h"
#include "nvk_image_view.h"
#include "nvk_mme.h"
#include "nvk_shader.h"
#include "nvk_tgd3d_binding.h"

#include "nvk_host.h"
#include "tgd3d_copies.h"

#include "nv_push_cl9097.h"

#include <string.h>

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);

#define CHECK NVK_HOST_CHECK

static struct nvk_host host;
static struct nvk_tgd3d_native_api api;

/* A new device which gets this question. The answer has to be all or nothing. */
static bool
create_device(const struct nvk_tgd3d_native_api *question, bool interlock)
{
   api = *question;
   const struct nvk_tgd3d_native_query query = {
      .sType = VK_STRUCTURE_TYPE_NVK_TGD3D_NATIVE_QUERY_MESA,
      .api = &api,
   };
   /* This enables all features which are in the chain */
   const VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT,
      .pNext = (void *)&query,
   };
   NVK_HOST_VK(nvk_host_create_device(&host, interlock ? (const void *)&features : &query));

   if (!api.owner) {
      CHECK(!memcmp(&api, question, sizeof(api)));
      return false;
   }
   VK_FROM_HANDLE(nvk_device, dev, host.device);
   CHECK(api.owner == host.device);
   CHECK(api.version == question->version && api.size == question->size);
   CHECK(api.macros == question->macros && api.scratches == question->scratches);
   CHECK(api.handles == nvk_root_descriptor_offset(dynamic_buffers));
   CHECK(api.sample_locations == nvk_root_descriptor_offset(draw.sample_locations));
   CHECK(api.zero_page && api.zero_page == dev->zero_page->va->addr);
   CHECK(api.get_shader && api.get_target && api.get_vertex_format && api.get_level);
   CHECK(api.take && api.reserve && api.append);
   CHECK(api.get_memory && api.place_image && api.place_buffer);
   CHECK(api.first_address == dev->nvkmd->va_start && api.end_address == dev->nvkmd->va_end);
   CHECK(api.first_address < api.end_address && !((api.first_address | api.end_address) % 65536));
   return true;
}

static bool
check_negotiation(void)
{
   const struct nvk_tgd3d_native_api right = {
      .version = NVK_TGD3D_NATIVE_VERSION,
      .size = sizeof(api),
      .macros = NVK_MME_COUNT,
      .scratches = NVK_MME_NUM_SCRATCH,
   };
   uint32_t accepted = 0;
   for (uint32_t i = 0; i < 9; i++) {
      struct nvk_tgd3d_native_api wrong = right;
      uint32_t *const fields[] = {&wrong.version, &wrong.size, &wrong.macros, &wrong.scratches};
      if (i < 8)
         *fields[i / 2] += i % 2 ? 1 : -1;
      accepted += create_device(&wrong, i == 8);
      nvk_host_destroy_device(&host);
   }
   CHECK(!accepted);

   const bool found = create_device(&right, false);
   const struct nv_device_info *info =
      &nvk_device_physical(nvk_device_from_handle(host.device))->info;
   CHECK(found == (info->chipset == 0x12b || info->chipset == 0x12e));
   return found;
}

static void
check_target(VkFormat format, VkSampleCountFlagBits samples, VkImageUsageFlags usage, bool expected)
{
   struct nvk_host_image image = nvk_host_image_create(&host, format, 64, 32, samples, usage);
   VK_FROM_HANDLE(nvk_image_view, view, image.view);
   const uint32_t *words = api.get_target(image.view);
   CHECK(words == (expected ? view->target.dw : NULL));
   if (expected) {
      const uint64_t address = nvk_image_base_address((struct nvk_image *)view->vk.image, 0);
      CHECK(words[0] == address >> 32 && words[1] == (uint32_t)address);
      CHECK(words[usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT ? 3 : 6] == 32); /* the height */
   }
   nvk_host_image_finish(&host, &image);
}

static void
check_targets(void)
{
   const VkImageUsageFlags color = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   const VkImageUsageFlags depth = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   check_target(VK_FORMAT_R8G8B8A8_UNORM, 1, color, true);
   check_target(VK_FORMAT_R8G8B8A8_UNORM, 1, color | VK_IMAGE_USAGE_SAMPLED_BIT, true);
   check_target(VK_FORMAT_R8G8B8A8_UNORM, 1, VK_IMAGE_USAGE_SAMPLED_BIT, false);
   check_target(VK_FORMAT_D32_SFLOAT, 1, depth, true);
   check_target(VK_FORMAT_D24_UNORM_S8_UINT, 1, depth, true);
   check_target(VK_FORMAT_R8G8B8A8_UNORM, 2, color, false);
   check_target(VK_FORMAT_R8G8B8A8_UNORM, 4, color, false);
   check_target(VK_FORMAT_D32_SFLOAT, 8, depth, false);
}

static void
check_vertex_formats(void)
{
#define FORMAT(widths, type, swap) \
   (NV9097_SET_VERTEX_ATTRIBUTE_A_COMPONENT_BIT_WIDTHS_##widths << 21 | \
    NV9097_SET_VERTEX_ATTRIBUTE_A_NUMERICAL_TYPE_NUM_##type << 27 | (uint32_t)(swap) << 31)
   static const struct {
      VkFormat format;
      uint32_t expected;
   } formats[] = {
      {VK_FORMAT_R8G8B8A8_UNORM, FORMAT(R8_G8_B8_A8, UNORM, 0)},
      {VK_FORMAT_B8G8R8A8_UNORM, FORMAT(R8_G8_B8_A8, UNORM, 1)},
      {VK_FORMAT_R16G16_SINT, FORMAT(R16_G16, SINT, 0)},
      {VK_FORMAT_R32G32B32A32_SFLOAT, FORMAT(R32_G32_B32_A32, FLOAT, 0)},
      /* These take two attributes, or are none at all */
      {VK_FORMAT_R64G64B64_SFLOAT, 0},
      {VK_FORMAT_R64G64B64A64_SFLOAT, 0},
      {VK_FORMAT_UNDEFINED, 0},
      {VK_FORMAT_BC1_RGB_UNORM_BLOCK, 0},
      {VK_FORMAT_D32_SFLOAT, 0},
      {VK_FORMAT_ASTC_4x4_SFLOAT_BLOCK, 0},
   };
   for (uint32_t i = 0; i < ARRAY_SIZE(formats); i++)
      CHECK(api.get_vertex_format(host.device, formats[i].format) == formats[i].expected);
}

static VkResult
no_memory(struct nvkmd_dev *dev, struct vk_object_base *object, uint64_t size, uint64_t alignment,
          enum nvkmd_mem_flags flags, struct nvkmd_mem **mem)
{
   return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

/* What the driver knows about a shader once it has been compiled */
static struct nvk_shader shader;

static const struct nvk_tgd3d_native_shader *
native_shader(void)
{
   memset(&shader.tgd3d_native, 0, sizeof(shader.tgd3d_native));
   nvk_tgd3d_init_native_shader(&shader);
   return api.get_shader(nvk_shader_to_handle(&shader));
}

static bool
accepted_with(uint32_t slot, struct nvk_cbuf cbuf)
{
   const struct nvk_cbuf_map before = shader.cbuf_map;
   shader.cbuf_map.cbufs[slot] = cbuf;
   shader.cbuf_map.cbuf_count = MAX2(shader.cbuf_map.cbuf_count, slot + 1);
   const bool accepted = native_shader() != NULL;
   shader.cbuf_map = before;
   return accepted;
}

static bool
accepted_reading(struct nvk_root_reads reads)
{
   shader.cbuf_map.root_reads = reads;
   const bool accepted = native_shader() != NULL;
   shader.cbuf_map.root_reads = (struct nvk_root_reads) {0};
   return accepted;
}

/* For a vertex shader with this word in its header. Other stages see nothing
 * of a draw. */
static uint8_t
draw_parameters(uint32_t word, uint32_t header, struct nvk_root_reads reads)
{
   shader.info.hdr[word] = header;
   shader.cbuf_map.root_reads = reads;
   shader.info.stage = MESA_SHADER_FRAGMENT;
   CHECK(native_shader() && !shader.tgd3d_native.draw_parameters);
   shader.info.stage = MESA_SHADER_VERTEX;
   CHECK(native_shader());
   shader.info.hdr[word] = 0;
   shader.cbuf_map.root_reads = (struct nvk_root_reads) {0};
   return shader.tgd3d_native.draw_parameters;
}

static struct nvk_cbuf
uniform_buffer(uint32_t set, uint32_t binding)
{
   return (struct nvk_cbuf) {
      .type = NVK_CBUF_TYPE_UBO_DESC,
      .desc_set = set,
      .desc_offset = binding * sizeof(union nvk_buffer_descriptor),
   };
}

static void
check_shaders(void)
{
   VK_FROM_HANDLE(nvk_device, dev, host.device);
   static uint32_t words[20];
   shader = (struct nvk_shader) {
      .vk.base = {.device = &dev->vk, .type = VK_OBJECT_TYPE_SHADER_EXT, .client_visible = true},
      .info = {.stage = MESA_SHADER_VERTEX, .num_gprs = 7},
      .cbuf_map = {
         .cbuf_count = 2,
         .cbufs = {{.type = NVK_CBUF_TYPE_ROOT_DESC}, {.type = NVK_CBUF_TYPE_SHADER_DATA}},
      },
      .push_dw = words,
      .push_dw_count = 15,
      .vtgm_push_dw_count = 20,
      .data_size = 0x30,
      .data_addr = 0x1234567800,
      .hdr_addr = 0x4500,
      .setup_id = 0x1111222233334444,
      .vtgm_setup_id = 0x5555666677778888,
   };
   const struct nvk_tgd3d_native_shader *native = native_shader();
   CHECK(native && native->words == words && native->count == 15 && native->last_count == 20);
   CHECK(native->setup == shader.setup_id && native->last_setup == shader.vtgm_setup_id);
   CHECK(native->data_address == shader.data_addr && native->data_size == 0x30);
   CHECK(native->program == 0x4500 && native->registers == 7);

   /* What a vertex shader asks about a draw: the number of a vertex, which is
    * the attribute 0x2fc and so has the bit 351 in the header, or a word of
    * the root table.  Neighbours of both mean something else.
    */
   const uint8_t vertex = NVK_TGD3D_NATIVE_READS_VERTEX;
   const uint8_t instance = NVK_TGD3D_NATIVE_READS_INSTANCE;
   const struct nvk_root_reads none = {0};
   CHECK(!draw_parameters(10, 0, none));
   CHECK(draw_parameters(10, 0x80000000, none) == vertex);
   CHECK(!draw_parameters(10, 0x7fffffff, none));
   CHECK(!draw_parameters(9, 0xffffffff, none) && !draw_parameters(11, 0xffffffff, none));
   CHECK(draw_parameters(10, 0, (struct nvk_root_reads) {.base_vertex = 1}) == vertex);
   CHECK(draw_parameters(10, 0, (struct nvk_root_reads) {.base_instance = 1}) == instance);
   CHECK(draw_parameters(10, 0x80000000, (struct nvk_root_reads) {.base_instance = 1}) == (vertex | instance));
   CHECK(!draw_parameters(10, 0, (struct nvk_root_reads) {.dynamic_buffers = 1}));

   for (mesa_shader_stage stage = MESA_SHADER_VERTEX; stage <= MESA_SHADER_MESH; stage++) {
      shader.info.stage = stage;
      CHECK(!!native_shader() == (stage <= MESA_SHADER_FRAGMENT));
   }
   shader.info.stage = MESA_SHADER_FRAGMENT;

   /* The frontend sends handles, and macros what depends on a draw.  Nobody
    * would send the rest.
    */
   CHECK(accepted_reading((struct nvk_root_reads) {.dynamic_buffers = 1}));
   CHECK(!accepted_reading((struct nvk_root_reads) {.dynamic_starts = 1}));
   CHECK(!accepted_reading((struct nvk_root_reads) {.sets = 0x4}));
   CHECK(!accepted_reading((struct nvk_root_reads) {.push = 0x8}));

   /* Buffers have to be where the frontend puts them */
   for (uint32_t slot = 0; slot < ARRAY_SIZE(shader.cbuf_map.cbufs); slot++) {
      const bool stable = slot >= NVK_TGD3D_NATIVE_FIRST_BINDING;
      for (uint32_t binding = 0; binding < NVK_TGD3D_MAX_CONSTANT_BUFFERS; binding++) {
         const bool right = stable && slot == 2 + binding % 14;
         CHECK(accepted_with(slot, uniform_buffer(0, binding)) == right);
         CHECK(!accepted_with(slot, uniform_buffer(1, binding)));
      }
      CHECK(accepted_with(slot, (struct nvk_cbuf) {.type = NVK_CBUF_TYPE_INVALID}));
      CHECK(accepted_with(slot, (struct nvk_cbuf) {.type = NVK_CBUF_TYPE_ROOT_DESC}) == (slot == 0));
      CHECK(accepted_with(slot, (struct nvk_cbuf) {.type = NVK_CBUF_TYPE_SHADER_DATA}) == (slot == 1));
      CHECK(!accepted_with(slot, (struct nvk_cbuf) {.type = NVK_CBUF_TYPE_DESC_SET}));
      CHECK(!accepted_with(slot, (struct nvk_cbuf) {.type = NVK_CBUF_TYPE_DYNAMIC_UBO}));
   }

   /* Shaders share local memory, which grows when they are bound */
   const uint64_t before = dev->slm.bytes_per_tpc;
   shader.info.slm_size = 0x1000;
   shader.info.crs_size = 0x800;
   nvk_tgd3d_init_native_shader(&shader);
   CHECK(dev->slm.bytes_per_tpc == before);
   CHECK(native_shader());
   const uint64_t warps = (uint64_t)nvk_device_physical(dev)->info.max_warps_per_mp *
                          nvk_device_physical(dev)->info.mp_per_tpc;
   CHECK(dev->slm.bytes_per_tpc >= (0x1000 * 32 + 0x800) * warps && dev->slm.bytes_per_tpc > before);

   /* No memory, no shader */
   const struct nvkmd_dev_ops *ops = dev->nvkmd->ops;
   struct nvkmd_dev_ops without = *ops;
   without.alloc_mem = no_memory;
   dev->nvkmd->ops = &without;
   shader.info.slm_size = 0x2000;
   CHECK(!native_shader());
   dev->nvkmd->ops = ops;
   CHECK(native_shader());
}

static void
check_commands(void)
{
   VkCommandPool pool = nvk_host_command_pool(&host);
   VkCommandBuffer handle = nvk_host_command_buffer(&host, pool);
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, handle);
   struct nvk_host_image a = nvk_host_image_create(&host, VK_FORMAT_R8G8B8A8_UNORM, 64, 32, 1,
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   struct nvk_host_image b = nvk_host_image_create(&host, VK_FORMAT_R8G8B8A8_UNORM, 16, 16, 1,
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   struct nvk_host_buffer buffer = nvk_host_buffer_create(&host, 256);
   bool *const known = &cmd->state.gfx.vertex_fetch.ib_known;

   nvk_host_begin(&host, handle);
   CHECK(!api.take(handle) && api.take(handle));

   for (uint32_t i = 0; i < 5; i++) {
      /* Something which NVK knows about the engine, and must forget */
      *known = true;
      CHECK(api.take(handle));
      CHECK(*known);
      switch (i) {
      case 0:
         host.CmdPipelineBarrier2(handle, &(VkDependencyInfo) {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &(VkMemoryBarrier2) {
               .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
               .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT,
            },
         });
         break;
      case 1:
         host.CmdFillBuffer(handle, buffer.handle, 0, 128, 1);
         break;
      case 2:
         host.CmdBeginRendering(handle, &(VkRenderingInfo) {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea.extent = {64, 32},
            .layerCount = 1,
            .colorAttachmentCount = 1,
            .pColorAttachments = &(VkRenderingAttachmentInfo) {
               .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
               .imageView = a.view,
               .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
               .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
               .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            },
         });
         break;
      case 3:
         host.CmdBlitImage(handle, a.handle, VK_IMAGE_LAYOUT_GENERAL, b.handle, VK_IMAGE_LAYOUT_GENERAL, 1,
            &(VkImageBlit) {
               .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
               .srcOffsets = {{0, 0, 0}, {64, 32, 1}},
               .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
               .dstOffsets = {{0, 0, 0}, {16, 16, 1}},
            }, VK_FILTER_LINEAR);
         break;
      case 4:
         NVK_HOST_VK(host.EndCommandBuffer(handle));
         nvk_host_begin(&host, handle);
         break;
      }
      /* Render passes, also of its own, and new command buffers */
      CHECK(*known == (i < 2));
      CHECK(api.take(handle) == (i < 2));
      if (i == 2)
         host.CmdEndRendering(handle);
   }

   /* There always is room, also in the next piece of memory.  Barriers then go
    * to the 3D engine.
    */
   for (uint32_t i = 0; i < 1000; i++) {
      const uint32_t words = 1 + i % 512;
      api.reserve(handle, words);
      CHECK(cmd->push_mem_limit - cmd->push.end >= words);
      CHECK(!cmd->push.last_hdr && nvk_cmd_buffer_last_subchannel(cmd) == SUBC_NV9097);
      for (uint32_t j = 0; j < words; j++)
         *cmd->push.end++ = NVC0_FIFO_PKHDR_IL(SUBC_NV9097, NV9097_NO_OPERATION, 0);
      if (i % 100 == 50)
         host.CmdFillBuffer(handle, buffer.handle, 0, 128, 1);
   }
   NVK_HOST_VK(host.EndCommandBuffer(handle));

   nvk_host_buffer_finish(&host, &buffer);
   nvk_host_image_finish(&host, &a);
   nvk_host_image_finish(&host, &b);
   host.DestroyCommandPool(host.device, pool, NULL);
}

/* Words which tell their place.  Each one is a packet. */
static uint32_t
numbered(uint32_t n)
{
   return NVC0_FIFO_PKHDR_IL(SUBC_NV9097, NV9097_NO_OPERATION, n & 0x1fff);
}

static void
check_pieces(void)
{
   enum { PIECES = 9 };
   static const struct {
      uint32_t count, flags;
      uint32_t between; /* words of the driver after it */
   } pieces[PIECES] = {
      {5, NVK_TGD3D_NATIVE_HEADER, 0},
      {NVK_TGD3D_NATIVE_PIECE, NVK_TGD3D_NATIVE_HEADER, 3},
      {NVK_TGD3D_NATIVE_PIECE - 1, NVK_TGD3D_NATIVE_HEADER, 0},
      {1, 0, 0},
      {0, NVK_TGD3D_NATIVE_HEADER, 0},
      {NVK_TGD3D_NATIVE_PIECE, NVK_TGD3D_NATIVE_HEADER, 0},
      {NVK_TGD3D_NATIVE_PIECE, 0, 1},
      {300, 0, 2},
      {2, NVK_TGD3D_NATIVE_HEADER, 0},
   };
   VK_FROM_HANDLE(nvk_device, dev, host.device);
   const bool in_place = NVK_HOST_PUSH && dev->vk.submit_mode == VK_QUEUE_SUBMIT_MODE_IMMEDIATE;
   VkCommandPool pool = nvk_host_command_pool(&host);
   VkCommandBuffer handle = nvk_host_command_buffer(&host, pool);
   VK_FROM_HANDLE(nvk_cmd_buffer, cmd, handle);
   uint32_t *const memory = malloc(PIECES * NVK_TGD3D_NATIVE_PIECE * sizeof(uint32_t));
   CHECK(memory);

   /* Without memory for more, as long as the pool has none left over.  Then
    * behind what the driver begins with, and instead of that */
   for (uint32_t round = 0; round < 3; round++) {
      const bool lost = round == 0, alone = round == 2;
      nvk_host_begin(&host, handle);
      const uint32_t prologue = nv_push_dw_count(&cmd->push);
      CHECK(prologue && !cmd->pushes.size);

      const struct nvkmd_dev_ops *const ops = dev->nvkmd->ops;
      struct nvkmd_dev_ops without = *ops;
      without.alloc_mem = no_memory;
      if (lost)
         dev->nvkmd->ops = &without;

      uint32_t n = 0;
      for (uint32_t i = 0; i < PIECES; i++) {
         uint32_t *const words = memory + i * NVK_TGD3D_NATIVE_PIECE;
         for (uint32_t j = 0; j < pieces[i].count; j++)
            words[j] = numbered(n++);
         api.append(handle, words, pieces[i].count, pieces[i].flags | (alone && !i ? NVK_TGD3D_NATIVE_ALONE : 0));
         if (pieces[i].count && cmd->push_mem)
            CHECK(!cmd->push.last_hdr && nvk_cmd_buffer_last_subchannel(cmd) == SUBC_NV9097);
         for (uint32_t j = 0; j < pieces[i].between; j++) {
            struct nv_push *p = nvk_cmd_buffer_push(cmd, 1);
            P_IMMD(p, NV9097, NO_OPERATION, n++ & 0x1fff);
         }
         /* It takes no notice of the state */
         CHECK(!cmd->state.tgd3d_graphics);
      }
      dev->nvkmd->ops = ops;
      const VkResult result = host.EndCommandBuffer(handle);
      CHECK(result == (lost && !NVK_HOST_PUSH ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS));
      if (result != VK_SUCCESS)
         continue;

      uint32_t seen = 0, kept = 0, piece = 0;
      util_dynarray_foreach(&cmd->pushes, struct nvk_cmd_push, push) {
         const uint32_t *words = push->map;
         uint32_t count = push->range / 4;
         if (!alone && !kept) { /* The first one may have more behind it */
            CHECK(count >= prologue);
            kept = prologue;
            words += kept;
            count -= kept;
         }
         for (uint32_t j = 0; j < count; j++)
            CHECK(words[j] == numbered(seen++));
         for (; in_place && piece < PIECES && !pieces[piece].count; piece++);
         if (in_place && piece < PIECES && push->map == memory + piece * NVK_TGD3D_NATIVE_PIECE) {
            CHECK(push->range == pieces[piece].count * 4);
            CHECK(push->has_header == !!(pieces[piece].flags & NVK_TGD3D_NATIVE_HEADER));
            piece++;
         }
      }
      CHECK(seen == n && piece == (in_place ? PIECES : 0));
   }
   free(memory);
   host.DestroyCommandPool(host.device, pool, NULL);
}

int
main(void)
{
   static const char *const instance_extensions[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};
   nvk_host_init_instance(&host, vk_icdGetInstanceProcAddr, ARRAY_SIZE(instance_extensions), instance_extensions);
   host.extensions[host.extension_count++] = VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;

   const bool found = check_negotiation();
   if (found) {
      check_targets();
      check_vertex_formats();
      check_shaders();
      check_commands();
      check_pieces();
      check_copies(&host, &api);
   }
   nvk_host_close(&host);
   printf("PASS: %s\n", found ? "the interface keeps its word" : "this chip does not have the interface");
   return 0;
}
