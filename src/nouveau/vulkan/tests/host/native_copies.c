/* SPDX-License-Identifier: MIT
 *
 * Copies which tgd3d records itself, compared with those of the driver.
 *
 * The driver mostly takes shaders for copies, but knows how the copy engine
 * would do each of them.  The frontend has to launch the same, with what it is
 * told about a level of an image.  The kernel driver has to accept that.
 *
 * And images and buffers in memory which the driver has not allocated.
 */
#include "nvk_buffer.h"
#include "nvk_cmd_buffer.h"
#include "nvk_device.h"
#include "nvk_image.h"

#include "nvk_host.h"
#include "tgd3d_copies.h"

#include "nv_push_cl90b5.h"

#include "copy_stream.h"
#include "gm20b_mmu.h"

#include <string.h>

#define CHECK NVK_HOST_CHECK

/* ------------------------------------------------------------------ */
/* What the copy engine is told                                         */

struct side {
   uint32_t pitch; /* if there are only rows, otherwise the rest */
   uint32_t blocks, width, height, depth, layer, x, y;
};

/* Everything a launch depends on, with widths in bytes */
struct launch {
   uint64_t src, dst; /* dst is all there is for a fill */
   struct side from, to;
   uint32_t bytes, lines;
   uint32_t fills, value;
   uint32_t how; /* the launch itself without what is above */
   uint32_t unused; /* there is nothing between the others */
};

/* One for each slice, and the driver takes up to 33 words for that */
enum { LAUNCHES = 12 };
struct launches {
   uint32_t count;
   struct launch launch[LAUNCHES];
};

struct registers {
   uint32_t value[0x800 / 4];
   bool known[0x800 / 4]; /* since the last launch: the kernel driver does not let them last longer */
};

static uint32_t
reg(const struct registers *r, uint32_t method)
{
   if (!r->known[method / 4]) {
      fprintf(stderr, "a launch needs %s\n", P_PARSE_NV90B5_MTHD(method));
      abort();
   }
   return r->value[method / 4];
}

static uint64_t
address(const struct registers *r, uint32_t method)
{
   return (uint64_t)reg(r, method) << 32 | reg(r, method + 4);
}

/* The registers for the destination follow those for the source in the same
 * order.
 */
static struct side
read_side(const struct registers *r, uint32_t blocks, uint32_t pitch, bool rows, uint32_t element, bool several)
{
   if (rows)
      return (struct side) {.pitch = several ? reg(r, pitch) : 0};
   const uint32_t at = NV90B5_SET_SRC_BLOCK_SIZE;
   const uint32_t origin = reg(r, blocks + NV90B5_SET_SRC_ORIGIN - at);
   return (struct side) {
      .blocks = reg(r, blocks),
      .width = reg(r, blocks + NV90B5_SET_SRC_WIDTH - at) * element,
      .height = reg(r, blocks + NV90B5_SET_SRC_HEIGHT - at),
      .depth = reg(r, blocks + NV90B5_SET_SRC_DEPTH - at),
      .layer = reg(r, blocks + NV90B5_SET_SRC_LAYER - at),
      .x = NVVAL_GET(origin, NV90B5, SET_SRC_ORIGIN, X) * element,
      .y = NVVAL_GET(origin, NV90B5, SET_SRC_ORIGIN, Y),
   };
}

static struct launch
read_launch(const struct registers *r, uint32_t how)
{
   struct launch l = {0};
   const uint32_t length = reg(r, NV90B5_LINE_LENGTH_IN), count = reg(r, NV90B5_LINE_COUNT);
   const bool multi = NVVAL_GET(how, NV90B5, LAUNCH_DMA, MULTI_LINE_ENABLE);
   if (!length) {
      CHECK(!count && !multi); /* only waits */
      l.how = how;
      return l;
   }

   uint32_t element = 1;
   if (NVVAL_GET(how, NV90B5, LAUNCH_DMA, REMAP_ENABLE)) {
      const uint32_t remap = reg(r, NV90B5_SET_REMAP_COMPONENTS);
      const uint32_t components = NVVAL_GET(remap, NV90B5, SET_REMAP_COMPONENTS, NUM_DST_COMPONENTS) + 1;
      element = (NVVAL_GET(remap, NV90B5, SET_REMAP_COMPONENTS, COMPONENT_SIZE) + 1) * components;
      CHECK(NVVAL_GET(remap, NV90B5, SET_REMAP_COMPONENTS, NUM_SRC_COMPONENTS) + 1 == components);
      l.fills = NVVAL_GET(remap, NV90B5, SET_REMAP_COMPONENTS, DST_X) == NV90B5_SET_REMAP_COMPONENTS_DST_X_CONST_A;
      if (l.fills) {
         CHECK(element == 4 && components == 1);
         l.value = reg(r, NV90B5_SET_REMAP_CONST_A);
      } else {
         /* All of them stay where they are */
         for (uint32_t i = 0; i < components; i++)
            CHECK(((remap >> 4 * i) & 7) == i);
      }
   }
   const bool from_rows = NVVAL_GET(how, NV90B5, LAUNCH_DMA, SRC_MEMORY_LAYOUT);
   const bool to_rows = NVVAL_GET(how, NV90B5, LAUNCH_DMA, DST_MEMORY_LAYOUT);
   l.bytes = length * element;
   l.lines = multi ? count : 1;
   l.dst = address(r, NV90B5_OFFSET_OUT_UPPER);
   l.to = read_side(r, NV90B5_SET_DST_BLOCK_SIZE, NV90B5_PITCH_OUT, to_rows, element, l.lines > 1);
   if (!l.fills) {
      l.src = address(r, NV90B5_OFFSET_IN_UPPER);
      l.from = read_side(r, NV90B5_SET_SRC_BLOCK_SIZE, NV90B5_PITCH_IN, from_rows, element, l.lines > 1);
   }
   l.how = how & ~(NVDEF(NV90B5, LAUNCH_DMA, REMAP_ENABLE, TRUE) | NVDEF(NV90B5, LAUNCH_DMA, MULTI_LINE_ENABLE, TRUE));
   return l;
}

static void
read_launches(struct launches *out, const uint32_t *words, uint32_t count)
{
   struct registers r = {0};
   bool pending = false;
   out->count = 0;
   for (uint32_t n = 0; n < count;) {
      const uint32_t header = words[n++];
      const bool immediate = header >> 29 == 4;
      const uint32_t length = immediate ? 1 : header >> 16 & 0x1fff;
      CHECK((immediate || header >> 29 == 1) && (header >> 13 & 7) == SUBC_NV90B5);
      for (uint32_t i = 0; i < length; i++) {
         const uint32_t method = (header & 0x1fff) * 4 + i * 4;
         const uint32_t value = immediate ? header >> 16 & 0x1fff : words[n++];
         if (method == NV90B5_LAUNCH_DMA) {
            CHECK(out->count < ARRAY_SIZE(out->launch));
            out->launch[out->count++] = read_launch(&r, value);
            memset(&r, 0, sizeof(r));
            pending = false;
         } else {
            CHECK(method / 4 < ARRAY_SIZE(r.value) && !r.known[method / 4]);
            r.value[method / 4] = value;
            r.known[method / 4] = pending = true;
         }
      }
      CHECK(n <= count);
   }
   CHECK(!pending);
}

/* It looks at each word, and at a launch with all that this will touch. */
static void
check_kernel(const uint32_t *words, uint32_t count)
{
   const struct tg_gpu_command_va all = {.limit = TG_GPU_VA_LIMIT};
   struct tg_gpu_copy_state state = {0};
   uint64_t end = 0;
   for (uint32_t n = 0; n < count;) {
      const uint32_t header = words[n++];
      const bool immediate = header >> 29 == 4;
      for (uint32_t i = 0, length = immediate ? 1 : header >> 16 & 0x1fff; i < length; i++)
         CHECK(tg_gpu_copy_method(&state, (header & 0x1fff) * 4 + i * 4, immediate ? header >> 16 & 0x1fff : words[n++], &all, &end));
   }
}

/* ------------------------------------------------------------------ */
/* Both of them                                                         */

static struct nvk_host *host;
static const struct nvk_tgd3d_native_api *api;
static struct nvk_cmd_buffer *cmd;
static uint32_t words[LAUNCHES * 26];
static uint32_t compared, launched;

static uint32_t
pick(uint32_t n)
{
   static uint64_t state = 1;
   state = state * 6364136223846793005 + 1442695040888963407;
   return (state >> 33) % n;
}

/* What the driver records between these two */
static uint32_t *
begin(void)
{
   nvk_cmd_buffer_push(cmd, LAUNCHES * 33);
   return cmd->push.end;
}

static void
same(const char *what, const uint32_t *driver, uint32_t count)
{
   struct launches a, b;
   read_launches(&a, driver, cmd->push.end - driver);
   CHECK(count <= ARRAY_SIZE(words));
   read_launches(&b, words, count);
   check_kernel(words, count);
   if (!a.count || a.count != b.count || memcmp(a.launch, b.launch, a.count * sizeof(a.launch[0]))) {
      fprintf(stderr, "%s: %u launches of the driver, %u of tgd3d\n", what, a.count, b.count);
      for (uint32_t i = 0; i < MIN2(a.count, b.count); i++) {
         const uint32_t *x = (const uint32_t *)&a.launch[i], *y = (const uint32_t *)&b.launch[i];
         for (uint32_t w = 0; w < sizeof(a.launch[0]) / 4; w++)
            if (x[w] != y[w])
               fprintf(stderr, "launch %u, word %u: %x, but %x\n", i, w, x[w], y[w]);
      }
      abort();
   }
   compared++;
   launched += a.count;
}

/* Larger than memory is.  Nobody executes the copies. */
static struct nvk_buffer
large_buffer(uint64_t at)
{
   VK_FROM_HANDLE(nvk_device, dev, host->device);
   return (struct nvk_buffer) {
      .vk = {
         .base = {.device = &dev->vk, .type = VK_OBJECT_TYPE_BUFFER, .client_visible = true},
         .device_address = at,
         .size = 1ull << 37,
      },
   };
}
static struct nvk_buffer buffers[2];

static void
check_bytes(uint64_t bytes)
{
   const uint64_t from = pick(1 << 20), to = pick(1 << 20);
   uint32_t *start = begin();
   nvk_cmd_copy_buffer_ce(cmd, &(VkCopyBufferInfo2) {
      .sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2,
      .srcBuffer = nvk_buffer_to_handle(&buffers[0]),
      .dstBuffer = nvk_buffer_to_handle(&buffers[1]),
      .regionCount = 1,
      .pRegions = &(VkBufferCopy2) {
         .sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2, .srcOffset = from, .dstOffset = to, .size = bytes,
      },
   });
   same("a copy", start, tgd3d_copy_bytes(words, buffers[1].vk.device_address + to,
                                          buffers[0].vk.device_address + from, bytes));

   const uint64_t at = buffers[1].vk.device_address + (to & ~3ull);
   const uint32_t value = pick(1u << 31);
   if (bytes / 4) {
      start = begin();
      nvk_cmd_fill_memory_ce(cmd, at, bytes, value);
      same("a fill", start, tgd3d_fill_words(words, at, bytes / 4, value));
   }

   /* To wait for work without its writes the driver takes the engine which has
    * had the last command.
    */
   start = begin();
   host->CmdPipelineBarrier2(nvk_cmd_buffer_to_handle(cmd), &(VkDependencyInfo) {
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .memoryBarrierCount = 1,
      .pMemoryBarriers = &(VkMemoryBarrier2) {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      },
   });
   same("a wait", start, tgd3d_copies_done(words));
}

struct image {
   VkImage handle;
   VkDeviceMemory memory;
   struct nvk_image *image;
   VkImageAspectFlags aspects;
   uint32_t element, width, height; /* bytes and texels of an element */
};

static struct image
create_image(const VkImageCreateInfo *info)
{
   struct image i = {0};
   NVK_HOST_VK(host->CreateImage(host->device, info, NULL, &i.handle));
   VkMemoryRequirements req;
   host->GetImageMemoryRequirements(host->device, i.handle, &req);
   NVK_HOST_VK(host->AllocateMemory(host->device, &(VkMemoryAllocateInfo) {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = __builtin_ctz(req.memoryTypeBits),
   }, NULL, &i.memory));
   NVK_HOST_VK(host->BindImageMemory(host->device, i.handle, i.memory, 0));
   i.image = nvk_image_from_handle(i.handle);
   i.aspects = i.image->vk.aspects;
   const enum pipe_format format = i.image->planes[0].nil.format.p_format;
   i.element = util_format_get_blocksize(format);
   i.width = util_format_get_blockwidth(format);
   i.height = util_format_get_blockheight(format);
   return i;
}

static uint32_t placed;

/* In memory of the frontend's an image is what it is in the driver's, but for
 * the address.  With depth and stencil in 64 bits it has a second part for
 * copies of the stencil, and that is something else in memory.
 */
static void
check_placed(const struct image *i, const VkImageCreateInfo *info)
{
   VkImage handle;
   NVK_HOST_VK(host->CreateImage(host->device, info, NULL, &handle));
   VkMemoryRequirements req;
   host->GetImageMemoryRequirements(host->device, handle, &req);
   struct nvk_tgd3d_native_memory need;
   const bool alone = info->format != VK_FORMAT_D32_SFLOAT_S8_UINT;
   CHECK(api->get_memory(handle, &need) == alone);
   if (!alone) {
      host->DestroyImage(host->device, handle, NULL);
      return;
   }
   placed++;
   CHECK(need.size == req.size && need.alignment == req.alignment);
   CHECK(need.kind == i->image->planes[0].nil.pte_kind);

   const uint64_t address = ROUND_DOWN_TO(api->end_address - need.size, need.alignment);
   const uint64_t base = nvk_image_base_address(i->image, 0);
   api->place_image(handle, address);
   for (uint32_t n = 0; n < info->mipLevels; n++) {
      struct nvk_tgd3d_native_level a, b;
      CHECK(api->get_level(i->handle, n, &a) && api->get_level(handle, n, &b));
      CHECK(a.address - base == b.address - address);
      b.address = a.address;
      CHECK(!memcmp(&a, &b, sizeof(a)));
   }
   host->DestroyImage(host->device, handle, NULL);
}

/* The driver has compressed images and regions for ZCULL, if the kernel does,
 * and knows what memory they need.  Windows has neither: from now on nor does
 * this device.
 */
static void
check_unusual_memory(void)
{
   struct nvk_physical_device *pdev =
      (struct nvk_physical_device *)nvk_device_physical(nvk_device_from_handle(host->device));
   uint32_t compressed = 0, regions = 0;
   pdev->nvkmd->kmd_info.has_compression = true; /* no kernel driver here says so */
   for (uint32_t n = 0; n < 4; n++) {
      const bool depth = n % 2;
      if (n == 2) {
         pdev->debug_flags |= NVK_DEBUG_NO_COMPRESSION;
         pdev->info.has_zcull_info = false;
      }
      VkImage handle;
      NVK_HOST_VK(host->CreateImage(host->device, &(VkImageCreateInfo) {
         .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
         .format = depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_B8G8R8A8_UNORM, .extent = {1024, 1024, 1},
         .mipLevels = 1, .arrayLayers = 1, .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      }, NULL, &handle));
      struct nvk_image *image = nvk_image_from_handle(handle);
      const bool special = image->can_compress || image->zcull.nil.size_B;
      struct nvk_tgd3d_native_memory need;
      CHECK(api->get_memory(handle, &need) == !special && !(special && n >= 2));
      compressed += image->can_compress;
      regions += image->zcull.nil.size_B > 0;
      if (!special) { /* The frontend creates neither of these so far. */
         image->vk.create_flags |= VK_IMAGE_CREATE_SPARSE_BINDING_BIT;
         CHECK(!api->get_memory(handle, &need));
         image->vk.create_flags &= ~VK_IMAGE_CREATE_SPARSE_BINDING_BIT;
         image->vk.usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
         CHECK(!api->get_memory(handle, &need));
         image->vk.usage &= ~VK_IMAGE_USAGE_HOST_TRANSFER_BIT;
         CHECK(api->get_memory(handle, &need));
      }
      host->DestroyImage(host->device, handle, NULL);
   }
   CHECK(compressed);
   if (!NVK_HOST_PUSH) /* the shim says that there are some */
      CHECK(regions);
}

/* So is a buffer.  Where the kernel driver wants to be told about the arguments
 * of an indirect call, the driver can find them there, too.
 */
static void
check_placed_buffer(void)
{
   VK_FROM_HANDLE(nvk_device, dev, host->device);
   const bool told = dev->nvkmd->ops->import_va != NULL;
   const uint64_t address = api->end_address - (1 << 20);
   uint64_t offset;
   VkBuffer handle;
   NVK_HOST_VK(host->CreateBuffer(host->device, &(VkBufferCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 8192, .usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
   }, NULL, &handle));
   if (told)
      CHECK(api->place_buffer(handle, api->end_address - 4096) == VK_ERROR_INVALID_EXTERNAL_HANDLE);
   NVK_HOST_VK(api->place_buffer(handle, address));
   CHECK(vk_buffer_address(&nvk_buffer_from_handle(handle)->vk, 16) == address + 16);

   struct nvkmd_mem *mem = nvkmd_dev_lookup_mem_by_va(dev->nvkmd, address + 8188, &offset);
   CHECK((mem != NULL) == told);
   if (mem) {
      CHECK(offset == 8188 && mem->size_B == 8192);
      nvkmd_mem_unref(mem);
   }
   CHECK(!nvkmd_dev_lookup_mem_by_va(dev->nvkmd, address - 1, &offset));
   CHECK(!nvkmd_dev_lookup_mem_by_va(dev->nvkmd, address + 8192, &offset));
   host->DestroyBuffer(host->device, handle, NULL);
   CHECK(!nvkmd_dev_lookup_mem_by_va(dev->nvkmd, address, &offset));
}

/* A place in an image and what is there from it on, in elements */
struct place {
   VkImageSubresourceLayers sub;
   VkExtent3D level; /* in texels */
   uint32_t x, y, z, width, height, depth;
   struct nvk_tgd3d_native_level info;
};

static struct place
pick_place(const struct image *i)
{
   const struct vk_image *vk = &i->image->vk;
   struct place p = {.sub = {.layerCount = 1}};
   p.sub.aspectMask = i->aspects;
   p.sub.mipLevel = pick(vk->mip_levels);
   p.sub.baseArrayLayer = pick(vk->array_layers);
   p.level = vk_image_mip_level_extent(vk, p.sub.mipLevel);
   const uint32_t width = DIV_ROUND_UP(p.level.width, i->width), height = DIV_ROUND_UP(p.level.height, i->height);
   p.x = pick(width);
   p.y = pick(height);
   p.z = pick(p.level.depth);
   p.width = width - p.x;
   p.height = height - p.y;
   p.depth = MIN2(p.level.depth - p.z, LAUNCHES);
   CHECK(api->get_level(i->handle, p.sub.mipLevel, &p.info));
   return p;
}

static VkOffset3D
offset_of(const struct image *i, const struct place *p)
{
   return (VkOffset3D) {p->x * i->width, p->y * i->height, p->z};
}

/* An extent of elements can only end between blocks at the end of the level */
static VkExtent3D
extent_of(const struct image *i, const struct place *p, uint32_t width, uint32_t height, uint32_t depth)
{
   return (VkExtent3D) {
      MIN2(width * i->width, p->level.width - p->x * i->width),
      MIN2(height * i->height, p->level.height - p->y * i->height),
      depth,
   };
}

static void
check_rows(const struct image *i)
{
   const struct place p = pick_place(i);
   VkBufferImageCopy2 region = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2,
      .bufferOffset = pick(1 << 16) * i->element,
      .imageSubresource = p.sub,
      .imageOffset = offset_of(i, &p),
      .imageExtent = extent_of(i, &p, 1 + pick(p.width), 1 + pick(p.height), 1 + pick(p.depth)),
   };
   if (pick(2))
      region.bufferRowLength = (DIV_ROUND_UP(region.imageExtent.width, i->width) + pick(5)) * i->width;
   if (pick(2))
      region.bufferImageHeight = (DIV_ROUND_UP(region.imageExtent.height, i->height) + pick(5)) * i->height;
   const VkBufferImageCopy same_region = {
      region.bufferOffset, region.bufferRowLength, region.bufferImageHeight, region.imageSubresource,
      region.imageOffset, region.imageExtent,
   };

   uint32_t *start = begin();
   nvk_cmd_copy_buffer_to_image_ce(cmd, &(VkCopyBufferToImageInfo2) {
      .sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2,
      .srcBuffer = nvk_buffer_to_handle(&buffers[0]),
      .dstImage = i->handle,
      .regionCount = 1,
      .pRegions = &region,
   });
   same("an upload", start, tgd3d_copy_rows(words, &p.info, buffers[0].vk.device_address, &same_region, true));

   start = begin();
   nvk_cmd_copy_image_to_buffer_ce(cmd, &(VkCopyImageToBufferInfo2) {
      .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2,
      .srcImage = i->handle,
      .dstBuffer = nvk_buffer_to_handle(&buffers[1]),
      .regionCount = 1,
      .pRegions = &region,
   });
   same("a read back", start, tgd3d_copy_rows(words, &p.info, buffers[1].vk.device_address, &same_region, false));
}

static void
check_levels(const struct image *to, const struct image *from)
{
   const struct place d = pick_place(to), s = pick_place(from);
   const uint32_t width = 1 + pick(MIN2(d.width, s.width)), height = 1 + pick(MIN2(d.height, s.height));
   const VkImageCopy region = {
      .srcSubresource = s.sub,
      .srcOffset = offset_of(from, &s),
      .dstSubresource = d.sub,
      .dstOffset = offset_of(to, &d),
      .extent = extent_of(from, &s, width, height, 1 + pick(MIN2(d.depth, s.depth))),
   };
   uint32_t *start = begin();
   nvk_cmd_copy_image_ce(cmd, &(VkCopyImageInfo2) {
      .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2,
      .srcImage = from->handle,
      .dstImage = to->handle,
      .regionCount = 1,
      .pRegions = &(VkImageCopy2) {
         .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
         .srcSubresource = region.srcSubresource, .srcOffset = region.srcOffset,
         .dstSubresource = region.dstSubresource, .dstOffset = region.dstOffset,
         .extent = region.extent,
      },
   });
   same("between images", start, tgd3d_copy_levels(words, &d.info, &s.info, &region));
}

void
check_copies(struct nvk_host *h, const struct nvk_tgd3d_native_api *a)
{
#define IMAGE(TYPE, FORMAT, W, H, D, LEVELS, LAYERS, SAMPLES, TILING) {                                                 \
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_##TYPE, .format = VK_FORMAT_##FORMAT,    \
      .extent = {W, H, D}, .mipLevels = LEVELS, .arrayLayers = LAYERS, .samples = SAMPLES,                              \
      .tiling = VK_IMAGE_TILING_##TILING, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,   \
   }
   static const VkImageCreateInfo infos[] = {
      IMAGE(1D, R8G8B8A8_UNORM, 300, 1, 1, 9, 3, 1, OPTIMAL),
      IMAGE(2D, R8_UNORM, 257, 130, 1, 9, 2, 1, OPTIMAL),
      IMAGE(2D, R8G8_UNORM, 64, 64, 1, 7, 1, 1, OPTIMAL),
      IMAGE(2D, B5G6R5_UNORM_PACK16, 37, 200, 1, 1, 1, 1, OPTIMAL),
      IMAGE(2D, B8G8R8A8_UNORM, 1280, 720, 1, 1, 1, 1, OPTIMAL),
      IMAGE(2D, R8G8B8A8_UNORM, 1280, 720, 1, 1, 1, 1, LINEAR),
      IMAGE(2D, R32G32B32_SFLOAT, 200, 100, 1, 1, 1, 1, LINEAR),
      IMAGE(2D, R8G8B8A8_SRGB, 128, 128, 1, 8, 12, 1, OPTIMAL),
      IMAGE(2D, A2B10G10R10_UNORM_PACK32, 1, 1, 1, 1, 1, 1, OPTIMAL),
      IMAGE(2D, R16G16B16A16_SFLOAT, 641, 359, 1, 10, 1, 1, OPTIMAL),
      IMAGE(2D, R32G32B32A32_SFLOAT, 100, 50, 1, 7, 6, 1, OPTIMAL),
      IMAGE(2D, BC1_RGB_UNORM_BLOCK, 255, 129, 1, 8, 2, 1, OPTIMAL),
      IMAGE(2D, BC3_UNORM_BLOCK, 512, 256, 1, 10, 1, 1, OPTIMAL),
      IMAGE(2D, BC4_UNORM_BLOCK, 5, 3, 1, 3, 1, 1, OPTIMAL),
      IMAGE(2D, BC7_SRGB_BLOCK, 60, 60, 1, 6, 6, 1, OPTIMAL),
      IMAGE(2D, D16_UNORM, 320, 240, 1, 1, 2, 1, OPTIMAL),
      IMAGE(2D, D32_SFLOAT, 800, 600, 1, 1, 1, 1, OPTIMAL),
      IMAGE(2D, X8_D24_UNORM_PACK32, 100, 100, 1, 1, 1, 1, OPTIMAL),
      IMAGE(2D, D24_UNORM_S8_UINT, 800, 600, 1, 4, 2, 1, OPTIMAL),
      IMAGE(2D, D24_UNORM_S8_UINT, 32, 48, 1, 1, 1, 1, OPTIMAL),
      IMAGE(2D, D32_SFLOAT_S8_UINT, 300, 300, 1, 1, 1, 1, OPTIMAL),
      IMAGE(2D, D32_SFLOAT_S8_UINT, 33, 17, 1, 1, 1, 1, OPTIMAL),
      IMAGE(2D, R8G8B8A8_UNORM, 100, 60, 1, 1, 2, 2, OPTIMAL),
      IMAGE(2D, R8G8B8A8_UNORM, 100, 60, 1, 1, 1, 4, OPTIMAL),
      IMAGE(2D, B8G8R8A8_UNORM, 33, 77, 1, 1, 2, 4, OPTIMAL),
      IMAGE(2D, R16G16B16A16_SFLOAT, 80, 80, 1, 1, 1, 8, OPTIMAL),
      IMAGE(2D, D32_SFLOAT, 80, 80, 1, 1, 1, 4, OPTIMAL),
      IMAGE(3D, R8G8B8A8_UNORM, 40, 30, 17, 6, 1, 1, OPTIMAL),
      IMAGE(3D, R8_UNORM, 65, 9, 5, 7, 1, 1, OPTIMAL),
      IMAGE(3D, R32G32B32A32_SFLOAT, 16, 16, 64, 7, 1, 1, OPTIMAL),
      IMAGE(3D, BC1_RGBA_UNORM_BLOCK, 24, 20, 9, 5, 1, 1, OPTIMAL),
   };
#undef IMAGE
   enum { IMAGES = ARRAY_SIZE(infos) };
   host = h;
   api = a;
   buffers[0] = large_buffer(0x1234500000);
   buffers[1] = large_buffer(0x5500000000);
   VkCommandPool pool = nvk_host_command_pool(host);
   VkCommandBuffer handle = nvk_host_command_buffer(host, pool);
   cmd = nvk_cmd_buffer_from_handle(handle);
   nvk_host_begin(host, handle);

   static const uint64_t sizes[] = {
      1, 4, 100, 0x1fffc, 0x20000, 0x20004, 0x3ffff, 0x40000, 0x123456, 0x3fffc, 0xfffffffc, 0x100000000, 0x400000000,
      0x3fffffffc, 0x400000004, 0x801234567,
   };
   for (uint32_t i = 0; i < ARRAY_SIZE(sizes); i++)
      check_bytes(sizes[i]);
   for (uint32_t i = 0; i < 200; i++)
      check_bytes(1 + ((uint64_t)pick(1u << 31) << 4 >> pick(32)));

   check_unusual_memory();
   struct image images[IMAGES];
   for (uint32_t i = 0; i < IMAGES; i++) {
      images[i] = create_image(&infos[i]);
      CHECK(images[i].image->plane_count == 1);
      check_placed(&images[i], &infos[i]);
   }
   check_placed_buffer();
   uint32_t pairs = 0;
   for (uint32_t i = 0; i < IMAGES; i++) {
      /* The frontend has the driver tear these elements apart, and Vulkan does
       * not have samples in buffers.
       */
      if (!(images[i].aspects & VK_IMAGE_ASPECT_STENCIL_BIT) && infos[i].samples == 1)
         for (uint32_t n = 0; n < 200; n++)
            check_rows(&images[i]);
      for (uint32_t j = 0; j < IMAGES; j++) {
         const bool parts = (images[i].aspects | images[j].aspects) & VK_IMAGE_ASPECT_STENCIL_BIT;
         if (images[i].element != images[j].element || infos[i].samples != infos[j].samples ||
             (parts && infos[i].format != infos[j].format))
            continue;
         pairs += i != j;
         for (uint32_t n = 0; n < 50; n++)
            check_levels(&images[i], &images[j]);
      }
   }
   CHECK(pairs > 2 * IMAGES);

   /* Only the driver knows what to do with several planes */
   struct image planes = create_image(&(VkImageCreateInfo) {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, .extent = {64, 64, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = 1, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
   });
   struct nvk_tgd3d_native_level level;
   struct nvk_tgd3d_native_memory memory;
   CHECK(planes.image->plane_count == 2 && !api->get_level(planes.handle, 0, &level));
   CHECK(!api->get_memory(planes.handle, &memory));

   /* The same for rows if there is more than one slice of them, which it does
    * not create so far.
    */
   for (uint32_t i = 0; i < IMAGES; i++) {
      struct nil_image *nil = &images[i].image->planes[0].nil;
      if (infos[i].imageType != VK_IMAGE_TYPE_3D)
         continue;
      const struct nil_tiling tiling = nil->levels[0].tiling;
      nil->levels[0].tiling = (struct nil_tiling) {.gob_type = NIL_GOB_TYPE_LINEAR};
      CHECK(!api->get_level(images[i].handle, 0, &level));
      nil->levels[0].tiling = tiling;
      CHECK(api->get_level(images[i].handle, 0, &level));
   }

   NVK_HOST_VK(host->EndCommandBuffer(handle));
   host->DestroyImage(host->device, planes.handle, NULL);
   host->FreeMemory(host->device, planes.memory, NULL);
   for (uint32_t i = 0; i < IMAGES; i++) {
      host->DestroyImage(host->device, images[i].handle, NULL);
      host->FreeMemory(host->device, images[i].memory, NULL);
   }
   host->DestroyCommandPool(host->device, pool, NULL);
   printf("%u copies, fills and waits are the same %u launches, %u images are the same in other memory\n",
          compared, launched, placed);
}
