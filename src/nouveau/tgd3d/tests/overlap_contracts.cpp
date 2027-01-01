/* SPDX-License-Identifier: MIT
 * Execute recorded copy commands on CPU storage. These controls catch illegal
 * Vulkan overlap, missing scratch dependencies and premature retirement;
 * they do not run a GPU or prove WDDM/physical display behavior.
 */
#include "tgd3d.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>

using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

namespace {
struct Memory { std::vector<uint8_t> bytes; };
struct Buffer { size_t size; Memory *memory = nullptr; };
struct Image {
   UINT width, height, depth;
   std::vector<uint8_t> bytes;
   UINT mips = 1, layers = 1, block = 1, texel = 4;
   Image *alias = nullptr; /* has the memory */
   bool shared = false;    /* other images can have the same memory */

   static UINT level(UINT size, UINT mip) { return std::max(size >> mip, 1u); }
   UINT blocks(UINT texels) const { return (texels + block - 1) / block; }
   size_t row(UINT texels) const { return (size_t)blocks(texels) * texel; }
   size_t size(UINT mip) const { return row(level(width, mip)) * blocks(level(height, mip)) * level(depth, mip); }
   size_t at(UINT mip, UINT layer, UINT x = 0, UINT y = 0, UINT z = 0) const
   {
      size_t begin = 0;
      for (UINT i = 0; i < mips; ++i) begin += size(i) * (layer + (i < mip));
      return begin + ((size_t)z * blocks(level(height, mip)) + y / block) * row(level(width, mip)) + x / block * texel;
   }
   std::vector<uint8_t> &memory() { return alias ? alias->bytes : bytes; }
};
struct Copy {
   Image *srcImage = nullptr, *dstImage = nullptr;
   Buffer *srcBuffer = nullptr, *dstBuffer = nullptr;
   VkImageCopy image = {};
   VkBufferCopy buffer = {};
   unsigned barrier;
};
static std::vector<Copy> copies;
static unsigned images, buffers, memories, barriers, waits, errors;
static uint64_t completed;
static HRESULT error;
static unsigned failStage;
template<typename T, typename H> T *object(H handle) { return (T *)(uintptr_t)handle; }
template<typename H, typename T> H handle(T *object) { return (H)(uintptr_t)object; }

static void init(Device &dev, Adapter &adapter)
{
   images = buffers = memories = barriers = waits = errors = 0;
   completed = 6; error = S_OK; failStage = 0; copies.clear();
   dev.adapter = &adapter; dev.caps = &adapter.vk.caps;
   adapter.vk.vk.GetPhysicalDeviceFormatProperties =
      [](VkPhysicalDevice, VkFormat, VkFormatProperties *p) VKAPI_CALL {
         *p = {};
         p->linearTilingFeatures = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                                   VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
         p->optimalTilingFeatures = p->linearTilingFeatures | VK_FORMAT_FEATURE_BLIT_DST_BIT;
      };
   dev.vkdev = (VkDevice)(uintptr_t)1; dev.cmd = (VkCommandBuffer)(uintptr_t)2;
   dev.fence = (VkSemaphore)(uintptr_t)3; dev.submitted = completed;
   adapter.vk.caps.memory.memoryTypeCount = 1;
   adapter.vk.caps.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { error = hr; ++errors; };
   dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL { *out = completed; return VK_SUCCESS; };
   dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) VKAPI_CALL { ++waits; return VK_TIMEOUT; };
   dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *in, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
      if (failStage == 1) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      CHECK(in->mipLevels == 1 && in->arrayLayers == 1 && in->samples == VK_SAMPLE_COUNT_1_BIT);
      auto image = new Image{in->extent.width, in->extent.height, in->extent.depth, {}};
      image->bytes.resize((size_t)image->width * image->height * image->depth * 4);
      *out = handle<VkImage>(image); ++images; return VK_SUCCESS;
   };
   dev.vk.GetImageMemoryRequirements = [](VkDevice, VkImage h, VkMemoryRequirements *out) VKAPI_CALL {
      *out = {object<Image>(h)->bytes.size(), 256, 1};
   };
   dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *in, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
      if (failStage == 5) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      CHECK(in->usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
      *out = handle<VkBuffer>(new Buffer{(size_t)in->size}); ++buffers; return VK_SUCCESS;
   };
   dev.vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer h, VkMemoryRequirements *out) VKAPI_CALL {
      *out = {object<Buffer>(h)->size, 256, 1};
   };
   dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *in, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
      if (failStage == 2) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      auto memory = new Memory; memory->bytes.resize(in->allocationSize);
      *out = handle<VkDeviceMemory>(memory); ++memories; return VK_SUCCESS;
   };
   dev.vk.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory, VkDeviceSize) VKAPI_CALL {
      return failStage == 3 ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
   };
   dev.vk.BindBufferMemory = [](VkDevice, VkBuffer b, VkDeviceMemory m, VkDeviceSize offset) VKAPI_CALL {
      if (failStage == 6) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      CHECK(!offset); object<Buffer>(b)->memory = object<Memory>(m); return VK_SUCCESS;
   };
   dev.vk.MapMemory = [](VkDevice, VkDeviceMemory h, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **out) VKAPI_CALL {
      if (failStage == 7) return VK_ERROR_MEMORY_MAP_FAILED;
      *out = object<Memory>(h)->bytes.data(); return VK_SUCCESS;
   };
   dev.vk.UnmapMemory = [](VkDevice, VkDeviceMemory) VKAPI_CALL {};
   dev.vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out) VKAPI_CALL {
      CHECK(failStage == 4); *out = VK_NULL_HANDLE; return VK_ERROR_OUT_OF_HOST_MEMORY;
   };
   dev.vk.DestroyImage = [](VkDevice, VkImage h, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(images); --images; delete object<Image>(h); };
   dev.vk.DestroyBuffer = [](VkDevice, VkBuffer h, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(buffers); --buffers; delete object<Buffer>(h); };
   dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory h, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(memories); --memories; delete object<Memory>(h); };
   dev.vk.CmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo *in) VKAPI_CALL {
      if (in->memoryBarrierCount) {
         CHECK(in->pMemoryBarriers[0].srcAccessMask & VK_ACCESS_2_MEMORY_WRITE_BIT);
         CHECK(in->pMemoryBarriers[0].dstAccessMask & VK_ACCESS_2_MEMORY_READ_BIT);
         ++barriers;
      }
   };
   dev.vk.CmdCopyBuffer = [](VkCommandBuffer, VkBuffer src, VkBuffer dst, UINT count, const VkBufferCopy *r) VKAPI_CALL {
      CHECK(count == 1);
      if (src == dst) CHECK(r->srcOffset + r->size <= r->dstOffset || r->dstOffset + r->size <= r->srcOffset);
      Copy c; c.srcBuffer = object<Buffer>(src); c.dstBuffer = object<Buffer>(dst);
      c.buffer = *r; c.barrier = barriers; copies.push_back(c);
   };
   dev.vk.CmdCopyImage = [](VkCommandBuffer, VkImage src, VkImageLayout sl, VkImage dst,
                          VkImageLayout dl, UINT count, const VkImageCopy *r) VKAPI_CALL {
      CHECK(sl == VK_IMAGE_LAYOUT_GENERAL && dl == sl && count == 1);
      if (src == dst) {
         CHECK(r->srcSubresource.mipLevel != r->dstSubresource.mipLevel ||
            r->srcOffset.x + r->extent.width <= (UINT)r->dstOffset.x ||
            r->dstOffset.x + r->extent.width <= (UINT)r->srcOffset.x ||
            r->srcOffset.y + r->extent.height <= (UINT)r->dstOffset.y ||
            r->dstOffset.y + r->extent.height <= (UINT)r->srcOffset.y ||
            r->srcOffset.z + r->extent.depth <= (UINT)r->dstOffset.z ||
            r->dstOffset.z + r->extent.depth <= (UINT)r->srcOffset.z);
      }
      Copy c; c.srcImage = object<Image>(src); c.dstImage = object<Image>(dst);
      c.image = *r; c.barrier = barriers; copies.push_back(c);
   };
   dev.vk.CmdBlitImage = [](VkCommandBuffer, VkImage src, VkImageLayout sl, VkImage dst,
                           VkImageLayout dl, UINT count, const VkImageBlit *b, VkFilter filter) VKAPI_CALL {
      CHECK(src != dst && sl == VK_IMAGE_LAYOUT_GENERAL && dl == sl && count == 1);
      CHECK(filter == VK_FILTER_NEAREST && b->srcOffsets[1].x - b->srcOffsets[0].x ==
            b->dstOffsets[1].x - b->dstOffsets[0].x && b->srcOffsets[1].y - b->srcOffsets[0].y ==
            b->dstOffsets[1].y - b->dstOffsets[0].y);
      Copy c; c.srcImage = object<Image>(src); c.dstImage = object<Image>(dst);
      c.image.srcSubresource = b->srcSubresource; c.image.dstSubresource = b->dstSubresource;
      c.image.srcOffset = b->srcOffsets[0]; c.image.dstOffset = b->dstOffsets[0];
      c.image.extent = {(UINT)(b->srcOffsets[1].x - b->srcOffsets[0].x),
                         (UINT)(b->srcOffsets[1].y - b->srcOffsets[0].y), 1};
      c.barrier = barriers; copies.push_back(c);
   };
}

static void execute(Device &dev)
{
   CHECK(!waits && !errors);
   if (copies.size() == 2) CHECK(copies[1].barrier > copies[0].barrier);
   for (const auto &c : copies) {
      if (c.srcBuffer) {
         std::memcpy(c.dstBuffer->memory->bytes.data() + c.buffer.dstOffset,
                     c.srcBuffer->memory->bytes.data() + c.buffer.srcOffset, c.buffer.size);
      } else {
         const auto &r = c.image;
         for (UINT z = 0; z < r.extent.depth; ++z)
            for (UINT y = 0; y < r.extent.height; ++y) {
               size_t src = (((size_t)r.srcOffset.z + z) * c.srcImage->height + r.srcOffset.y + y) * c.srcImage->width + r.srcOffset.x;
               size_t dst = (((size_t)r.dstOffset.z + z) * c.dstImage->height + r.dstOffset.y + y) * c.dstImage->width + r.dstOffset.x;
               std::memcpy(c.dstImage->bytes.data() + dst * 4, c.srcImage->bytes.data() + src * 4, r.extent.width * 4);
            }
      }
   }
   dev.submitted = dev.recordingSeq(); completed = dev.submitted;
   retire(&dev); copies.clear();
}

static void fill(std::vector<uint8_t> &bytes)
{ for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = (i * 37 + i / 11) & 255; }

static void image_copy(UINT depth, UINT sx, UINT sy, UINT dx, UINT dy)
{
   Adapter adapter; Device dev; init(dev, adapter);
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   Resource r; r.dev = &dev; r.kind = ResKind::Image;
   r.dim = depth == 1 ? D3D10DDIRESOURCE_TEXTURE2D : D3D10DDIRESOURCE_TEXTURE3D;
   r.width = 13; r.height = 9; r.depth = depth;
   r.format = DXGI_FORMAT_B8G8R8A8_UNORM; r.vkFormat = VK_FORMAT_B8G8R8A8_UNORM;
   r.imageType = depth == 1 ? VK_IMAGE_TYPE_2D : VK_IMAGE_TYPE_3D; r.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   CHECK(image_create(&dev, &r) == S_OK);
   auto image = object<Image>(r.storage.image); fill(image->bytes);
   auto expected = image->bytes, original = expected;
   const UINT sz = 0, dz = depth == 1 ? 0 : 1, slices = depth == 1 ? 1 : 2;
   D3D10_DDI_BOX box = {(LONG)sx, (LONG)sy, (LONG)sz, (LONG)sx + 8, (LONG)sy + 5, (LONG)slices};
   for (UINT z = 0; z < slices; ++z) for (UINT y = 0; y < 5; ++y) for (UINT x = 0; x < 8; ++x)
      for (UINT c = 0; c < 4; ++c)
         expected[(((size_t)(dz + z) * 9 + dy + y) * 13 + dx + x) * 4 + c] =
            original[(((size_t)z * 9 + sy + y) * 13 + sx + x) * 4 + c];
   t.pfnResourceCopyRegion({&dev}, {&r}, 0, dx, dy, dz, {&r}, 0, &box, 0);
   CHECK(copies.size() == 2 && images == 2 && memories == 2 && dev.deferred.size() == 2);
   retire(&dev); CHECK(images == 2 && memories == 2); /* no completion yet */
   execute(dev); CHECK(image->bytes == expected && images == 1 && memories == 1);
   /* Exact self-copy is a no-op; invalid coordinates cannot reach Vulkan. */
   t.pfnResourceCopyRegion({&dev}, {&r}, 0, sx, sy, sz, {&r}, 0, &box, 0);
   CHECK(copies.empty());
   box.left = -1;
   t.pfnResourceCopyRegion({&dev}, {&r}, 0, 0, 0, 0, {&r}, 0, &box, 0);
   CHECK(errors == 1 && error == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && copies.empty());
   box.left = sx;
   for (UINT stage : {1u, 2u, 3u, 4u}) {
      dev.lost = S_OK;  // Inject each failure independently.
      errors = 0; failStage = stage;
      if (stage == 4) dev.cmd = VK_NULL_HANDLE;
      t.pfnResourceCopyRegion({&dev}, {&r}, 0, dx, dy, dz, {&r}, 0, &box, 0);
      CHECK(errors == 1 && error == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost));
      CHECK(copies.empty() && images == 1 && memories == 1 && image->bytes == expected);
      CHECK(dev.deferred.empty());
   }
   storage_destroy(&dev, r.storage, true); CHECK(!images && !memories && !waits);
}

static void dxgi_self_blt(UINT sx, UINT sy, UINT dx, UINT dy)
{
   Adapter adapter; Device dev; init(dev, adapter);
   DXGI1_4_DDI_BASE_FUNCTIONS t; dxgi_fill_presentation14(&t);
   Resource r; r.dev = &dev; r.kind = ResKind::Image; r.dim = D3D10DDIRESOURCE_TEXTURE2D;
   r.width = 13; r.height = 9; r.format = DXGI_FORMAT_B8G8R8A8_UNORM;
   r.vkFormat = VK_FORMAT_B8G8R8A8_UNORM; r.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   CHECK(image_create(&dev, &r) == S_OK);
   auto image = object<Image>(r.storage.image); fill(image->bytes);
   auto expected = image->bytes; const auto original = expected;
   for (UINT y = 0; y < 5; ++y) for (UINT x = 0; x < 8; ++x) for (UINT c = 0; c < 4; ++c)
      expected[((dy + y) * 13 + dx + x) * 4 + c] = original[((sy + y) * 13 + sx + x) * 4 + c];
   DXGI_DDI_ARG_BLT1 args = {};
   args.hDevice = (DXGI_DDI_HDEVICE)&dev; args.hSrcResource = args.hDstResource = (DXGI_DDI_HRESOURCE)&r;
   args.SrcLeft = sx; args.SrcTop = sy; args.SrcRight = sx + 8; args.SrcBottom = sy + 5;
   args.DstLeft = dx; args.DstTop = dy; args.DstRight = dx + 8; args.DstBottom = dy + 5;
   args.Rotate = DXGI_DDI_MODE_ROTATION_IDENTITY;
   CHECK(t.pfnBlt1(&args) == S_OK);
   CHECK(copies.size() == 2 && images == 2 && memories == 2 && dev.deferred.size() == 2);
   /* The next copy has to know which rectangle this one reads and which it writes. */
   const auto is = [](const CopyRange &range, const Image *of, UINT x, UINT y) {
      return range.object == uint64_t(uintptr_t(of)) && !range.sub && range.begin[0] == x && range.begin[1] == y && !range.begin[2] &&
             range.end[0] == x + 8 && range.end[1] == y + 5 && range.end[2] == 1;
   };
   CHECK(dev.copiesSinceBarrier == 1 && is(dev.copiesTo[0], image, dx, dy) && is(dev.copiesFrom[0], copies[1].srcImage, 0, 0));
   retire(&dev); CHECK(images == 2 && memories == 2);
   execute(dev); CHECK(image->bytes == expected && images == 1 && memories == 1);
   // Fail after the source snapshot has already been recorded, at rotated
   // Blt pipeline allocation. The target must remain intact and the scratch
   // must survive until that first copy completes, despite the returned OOM.
   r.bind = D3D10_DDI_BIND_RENDER_TARGET;
   args.Rotate = DXGI_DDI_MODE_ROTATION_ROTATE180;
   dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *,
                                   const VkAllocationCallbacks *, VkPipelineLayout *) VKAPI_CALL {
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   };
   CHECK(t.pfnBlt1(&args) == E_OUTOFMEMORY);
   CHECK(errors == 1 && error == E_OUTOFMEMORY && SUCCEEDED(dev.lost));
   errors = 0; // the injected failure was reported; execution below checks retirement
   CHECK(copies.size() == 1 && images == 2 && memories == 2 && image->bytes == expected);
   retire(&dev); CHECK(images == 2 && memories == 2);
   execute(dev); CHECK(images == 1 && memories == 1 && image->bytes == expected);
   args.Rotate = DXGI_DDI_MODE_ROTATION_IDENTITY; r.bind = 0;
   for (UINT stage : {1u, 2u, 3u, 4u}) {
      failStage = stage; errors = 0;
      if (stage == 4) dev.cmd = VK_NULL_HANDLE;
      const HRESULT hr = t.pfnBlt1(&args);
      CHECK(FAILED(hr) && (stage == 4 || hr == E_OUTOFMEMORY));
      CHECK(copies.empty() && images == 1 && memories == 1 && image->bytes == expected && dev.deferred.empty());
   }
   storage_destroy(&dev, r.storage, true); CHECK(!images && !memories && !waits);
}

static void buffer_copy(UINT from, UINT to)
{
   Adapter adapter; Device dev; init(dev, adapter);
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   Resource r; r.dev = &dev; r.size = r.width = 128;
   CHECK(slice_alloc(&dev, r.size, 256, &r.slice) == S_OK);
   for (UINT i = 0; i < r.size; ++i) r.slice.cpu()[i] = (i * 17 + 3) & 255;
   std::vector<uint8_t> expected(r.slice.cpu(), r.slice.cpu() + r.size);
   const auto original = expected;
   for (UINT i = 0; i < 72; ++i) expected[to + i] = original[from + i];
   D3D10_DDI_BOX box = {(LONG)from, 0, 0, (LONG)from + 72, 1, 1};
   t.pfnResourceCopyRegion({&dev}, {&r}, 0, to, 0, 0, {&r}, 0, &box, 0);
   // The scratch bytes behind the buffer stay out of use until the copies ran.
   Chunk *chunk = r.slice.chunk;
   const VkDeviceSize used = chunk->used;
   CHECK(copies.size() == 2 && chunk->live == 1 && chunk->lastUse == dev.recordingSeq() && used >= r.size + 72);
   retire(&dev); CHECK(chunk->lastUse && chunk->used == used);
   execute(dev); CHECK(chunk->live == 1 && chunk->used == used && !std::memcmp(r.slice.cpu(), expected.data(), r.size));
   slice_release(&dev, r.slice, r.sliceLastUse);
   CHECK(chunk == dev.currentChunk && !chunk->used && !chunk->retiring); upload_destroy(&dev);
   CHECK(!buffers && !memories && !waits);
}

static void staging_copy()
{
   Adapter adapter; Device dev; init(dev, adapter);
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   Resource r; r.dev = &dev; r.kind = ResKind::Staging; r.width = 13; r.height = 9; r.depth = 3;
   r.dim = D3D10DDIRESOURCE_TEXTURE3D;
   r.format = DXGI_FORMAT_B8G8R8A8_UNORM; r.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   r.size = 64 * 9 * 3; r.layout.push_back({0, 64, 64 * 9, 13, 9, 3});
   CHECK(slice_alloc(&dev, r.size, 256, &r.slice) == S_OK);
   std::vector<uint8_t> original(r.size); fill(original);
   std::memcpy(r.slice.cpu(), original.data(), r.size); auto expected = original;
   for (UINT z = 0; z < 2; ++z) for (UINT y = 0; y < 5; ++y) for (UINT x = 0; x < 8 * 4; ++x)
      expected[(z + 1) * 64 * 9 + (y + 2) * 64 + 3 * 4 + x] = original[z * 64 * 9 + (y + 1) * 64 + 4 + x];
   D3D10_DDI_BOX box = {1, 1, 0, 9, 6, 2};
   t.pfnResourceCopyRegion({&dev}, {&r}, 0, 3, 2, 1, {&r}, 0, &box, 0);
   CHECK(!errors && !waits && copies.empty() && !std::memcmp(r.slice.cpu(), expected.data(), r.size));
   slice_release(&dev, r.slice, 0); upload_destroy(&dev); CHECK(!buffers && !memories);
}

static void buffer_scratch_failures()
{
   for (UINT stage : {5u, 2u, 6u, 7u, 4u}) {
      Adapter adapter; Device dev; init(dev, adapter);
      D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
      Resource r; r.dev = &dev; r.size = r.width = 128;
      CHECK(slice_alloc(&dev, r.size, 256, &r.slice) == S_OK);
      std::vector<uint8_t> original(r.size); fill(original);
      std::memcpy(r.slice.cpu(), original.data(), r.size);
      /* Force a new scratch chunk for allocation failures. For the command
       * failure, exercise releasing a scratch slice in the live source chunk. */
      if (stage != 4) dev.currentChunk->used = dev.currentChunk->size;
      else dev.cmd = VK_NULL_HANDLE;
      failStage = stage;
      D3D10_DDI_BOX box = {4, 0, 0, 76, 1, 1};
      t.pfnResourceCopyRegion({&dev}, {&r}, 0, 12, 0, 0, {&r}, 0, &box, 0);
      CHECK(errors == 1 && error == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost));
      CHECK(copies.empty() && buffers == 1 && memories == 1 && !waits &&
            r.slice.chunk->live == 1 && !r.slice.chunk->retiring);
      CHECK(!std::memcmp(r.slice.cpu(), original.data(), r.size));
      slice_release(&dev, r.slice, 0); upload_destroy(&dev); CHECK(!buffers && !memories);
   }
}

static void discard_hint()
{
   Adapter adapter; Device dev; init(dev, adapter);
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   Resource r; r.dev = &dev; r.kind = ResKind::Image; r.storage.lastUse = 7;
   r.storage.layoutReady = r.storage.preinitialized = true; r.storage.writeSerial = 11;
   View v; v.dev = &dev; v.res = &r; v.type = ViewType::RTV;
   dev.rtv[0] = &v; dev.writeSerial = 11;
   D3D10_DDI_RECT rects[] = {{1, 2, 9, 8}, {0, 0, 0, 0}};
   t.pfnDiscard({&dev}, D3D10DDI_HT_RESOURCE, &r, nullptr, 0);
   t.pfnDiscard({&dev}, D3D10DDI_HT_RENDERTARGETVIEW, &v, rects, 2);
   CHECK(!errors && !waits && copies.empty() && dev.deferred.empty() && dev.rtv[0] == &v &&
         dev.submitted == 6 && completed == 6 && r.storage.lastUse == 7 && r.storage.writeSerial == 11 &&
         r.storage.layoutReady && r.storage.preinitialized);
}

static void dxgi_linear_destination_contract()
{
   Adapter adapter;
   Device dev;
   init(dev, adapter);
   Resource src, dst;
   for (auto *r : {&src, &dst}) {
      r->dev = &dev; r->kind = ResKind::Image; r->dim = D3D10DDIRESOURCE_TEXTURE2D;
      r->format = DXGI_FORMAT_B8G8R8A8_UNORM; r->vkFormat = VK_FORMAT_B8G8R8A8_UNORM;
      r->width = 13; r->height = 9; r->aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      CHECK(image_create(&dev, r) == S_OK);
   }
   dst.storage.preinitialized = true;
   dst.storage.tiling = VK_IMAGE_TILING_LINEAR;
   static VkImage linear_image;
   static unsigned invalid_blits;
   linear_image = dst.storage.image;
   invalid_blits = 0;
   dev.vk.CmdBlitImage = [](VkCommandBuffer, VkImage, VkImageLayout, VkImage destination,
                            VkImageLayout, UINT, const VkImageBlit *, VkFilter) VKAPI_CALL {
      if (destination == linear_image) ++invalid_blits;
   };
   auto &source = object<Image>(src.storage.image)->bytes;
   auto &destination = object<Image>(dst.storage.image)->bytes;
   fill(source); destination.assign(destination.size(), 0xa7);
   auto expected = destination;
   for (UINT y = 0; y < 4; ++y)
      std::memcpy(&expected[((y+3)*13+4)*4], &source[((y+1)*13+2)*4], 7*4);
   DXGI1_2_DDI_BASE_FUNCTIONS table{};
   dxgi_fill_presentation12(&table, false);
   DXGI_DDI_ARG_BLT1 args{};
   args.hDevice=(DXGI_DDI_HDEVICE)&dev;
   args.hSrcResource=(DXGI_DDI_HRESOURCE)&src; args.hDstResource=(DXGI_DDI_HRESOURCE)&dst;
   args.SrcLeft=2; args.SrcRight=9; args.SrcTop=1; args.SrcBottom=5;
   args.DstLeft=4; args.DstRight=11; args.DstTop=3; args.DstBottom=7;
   args.Flags.Present=1; args.Rotate=DXGI_DDI_MODE_ROTATION_IDENTITY;
   CHECK(table.pfnBlt1(&args)==S_OK);
   std::printf("LINEAR_DXGI unsupported_blits=%u copy_regions=%zu\n",invalid_blits,copies.size());
   CHECK(invalid_blits==0 && copies.size()==1);
   execute(dev);
   CHECK(destination==expected && waits==0);
   src.format = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; src.vkFormat = VK_FORMAT_B8G8R8A8_SRGB;
   destination.assign(destination.size(), 0xa7);
   CHECK(table.pfnBlt1(&args) == S_OK && !invalid_blits && copies.size()==1);
   execute(dev); CHECK(destination==expected);
   src.format = DXGI_FORMAT_B8G8R8A8_UNORM; src.vkFormat = VK_FORMAT_B8G8R8A8_UNORM;
   source.assign(source.size(), 0x57); destination.assign(destination.size(), 0xa7);
   expected=destination;
   args.Flags.Stretch=1;
   args.SrcLeft=2; args.SrcRight=6; args.SrcTop=1; args.SrcBottom=3;
   args.DstLeft=1; args.DstRight=9; args.DstTop=3; args.DstBottom=7;
   for (UINT y=3;y<7;++y) std::memset(&expected[(y*13+1)*4],0x57,8*4);
   static unsigned filtered;
   filtered=0;
   dev.vk.CmdBlitImage=[](VkCommandBuffer,VkImage from,VkImageLayout sl,VkImage to,VkImageLayout dl,
                          UINT count,const VkImageBlit *b,VkFilter filter) VKAPI_CALL {
      CHECK(to!=linear_image && from!=to && sl==VK_IMAGE_LAYOUT_GENERAL && dl==sl && count==1);
      CHECK(filter==VK_FILTER_LINEAR && b->srcOffsets[0].x==2 && b->srcOffsets[0].y==1 &&
            b->srcOffsets[1].x==6 && b->srcOffsets[1].y==3 && b->dstOffsets[0].x==0 &&
            b->dstOffsets[0].y==0 && b->dstOffsets[1].x==8 && b->dstOffsets[1].y==4);
      const Image &in=*object<Image>(from);
      for (auto byte:in.bytes) CHECK(byte==0x57);
      Image &scratch=*object<Image>(to); CHECK(scratch.width==8 && scratch.height==4);
      scratch.bytes.assign(scratch.bytes.size(), in.bytes[0]);
      ++filtered;
   };
   failStage=1;
   CHECK(table.pfnBlt1(&args)==E_OUTOFMEMORY && copies.empty() && !filtered && !invalid_blits);
   failStage=0;
   CHECK(table.pfnBlt1(&args)==S_OK && filtered==1 && !invalid_blits && copies.size()==1 && images==3);
   CHECK(copies[0].dstImage==object<Image>(linear_image) && copies[0].image.dstOffset.x==1 && copies[0].image.dstOffset.y==3);
   retire(&dev); CHECK(images==3);
   execute(dev); CHECK(destination==expected && images==2);
   args.Flags.Stretch=0; args.DstRight=args.DstLeft+(args.SrcRight-args.SrcLeft);
   args.DstBottom=args.DstTop+(args.SrcBottom-args.SrcTop);
   adapter.vk.vk.GetPhysicalDeviceFormatProperties =
      [](VkPhysicalDevice, VkFormat, VkFormatProperties *p) VKAPI_CALL {
         *p = {}; p->optimalTilingFeatures = VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
      };
   CHECK(table.pfnBlt1(&args)==DXGI_ERROR_UNSUPPORTED && !invalid_blits && copies.empty());

   storage_destroy(&dev,src.storage,true); storage_destroy(&dev,dst.storage,true);
   std::puts("PASS: legal DXGI copy to a transfer-only linear destination with untouched border");
}

/* Rows of copies. Vulkan gives no order to commands between two barriers. Here
 * those run backwards, and not before the GPU is said to be done with them: a
 * missing barrier shows in the bytes, and so does what the CPU writes early. */
struct Span { const std::vector<uint8_t> *memory; size_t begin, end; };
struct Move {
   const std::vector<uint8_t> *from;
   std::vector<uint8_t> *to;
   size_t source, target, bytes;

   Move(const std::vector<uint8_t> *src, std::vector<uint8_t> *dst, VkDeviceSize srcOffset,
        VkDeviceSize dstOffset, VkDeviceSize length) : from(src), to(dst)
   {
      // Validate in device units before converting to a possibly 32-bit host index.
      CHECK(srcOffset <= src->size() && length <= src->size() - srcOffset);
      CHECK(dstOffset <= dst->size() && length <= dst->size() - dstOffset);
      source = static_cast<size_t>(srcOffset);
      target = static_cast<size_t>(dstOffset);
      bytes = static_cast<size_t>(length);
   }
};
constexpr uint16_t UNKNOWN = 0xffff;
static bool same(const uint8_t *bytes, const std::vector<uint16_t> &want)
{
   for (size_t i = 0; i < want.size(); ++i) if (want[i] != UNKNOWN && want[i] != bytes[i]) return false;
   return true;
}
struct Seen { std::vector<uint8_t> got; std::vector<uint16_t> want; };
struct Command {
   std::vector<Move> moves;
   std::vector<Span> reads, writes;
   std::shared_ptr<Seen> seen; /* what a draw reads */
   bool shared = false;        /* the driver does not know what else has this memory */
   unsigned barrier = 0;
};
struct Submission { uint64_t seq; std::vector<Command> commands; };
static std::vector<Command> recorded;
static std::vector<Submission> queued;
static unsigned lastBarrier, sinceBarrier, joined, separated;
static const Image *newLayout;
static bool otherWork, everyCopyWaits, pass;
static const Device *running;
static bool uploading; /* The source has only been written by the CPU. */

static bool meet(const std::vector<Span> &a, const std::vector<Span> &b)
{
   for (const Span &x : a) for (const Span &y : b)
      if (x.memory == y.memory && x.begin < y.end && y.begin < x.end) return true;
   return false;
}

static void record(Command c)
{
   sinceBarrier = barriers == lastBarrier ? sinceBarrier + 1 : 1;
   c.barrier = lastBarrier = barriers; newLayout = nullptr; pass = false;
   recorded.push_back(std::move(c));
}

/* A copy of the driver. It waits if it meets one of those since the last
 * barrier, after anything else and if there are too many to look at. */
static void copied(Command c, const Image *source = nullptr)
{
   bool wait = everyCopyWaits || otherWork || sinceBarrier == std::size(Device{}.copiesTo);
   for (size_t i = recorded.size() - sinceBarrier; !wait && i < recorded.size(); ++i)
      wait = c.shared || recorded[i].shared || meet(recorded[i].writes, c.writes) || meet(recorded[i].writes, c.reads) || meet(recorded[i].reads, c.writes);
   CHECK(barriers == lastBarrier + wait);
   ++(wait ? separated : joined);
   /* The first use of a source puts its layout behind that barrier. */
   otherWork = newLayout && newLayout == source;
   record(std::move(c));
}

template<typename From, typename To>
static Command rows(const std::vector<uint8_t> &from, std::vector<uint8_t> &to, size_t bytes, UINT height, UINT depth,
                    From source, To target)
{
   Command c;
   for (UINT z = 0; z < depth; ++z) for (UINT y = 0; y < height; ++y)
      c.moves.push_back({&from, &to, source(y, z), target(y, z), bytes});
   return c;
}
/* An image has the texels of each row, a buffer everything from first to last. */
static std::vector<Span> read_by(const Command &c, bool texels)
{
   std::vector<Span> v;
   for (const Move &m : c.moves) v.push_back({m.from, m.source, m.source + m.bytes});
   return texels ? v : std::vector<Span>{{v[0].memory, v[0].begin, v.back().end}};
}
static std::vector<Span> written_by(const Command &c, bool texels)
{
   std::vector<Span> v;
   for (const Move &m : c.moves) v.push_back({m.to, m.target, m.target + m.bytes});
   return texels ? v : std::vector<Span>{{v[0].memory, v[0].begin, v.back().end}};
}

/* What the driver notes of a copy is what Vulkan is told to do. */
static bool alike(const CopyRange &a, const CopyRange &b)
{
   return a.object == b.object && a.sub == b.sub && std::equal(a.begin, a.begin + 3, b.begin) && std::equal(a.end, a.end + 3, b.end);
}
static bool notes(const CopyRange &range, VkBuffer buffer, const std::vector<Span> &bytes)
{
   const auto &chunks = running->chunks;
   const auto of = std::find_if(chunks.begin(), chunks.end(), [&](const Chunk *chunk) { return chunk->buffer == buffer; });
   return of != chunks.end() &&
      alike(range, {(uint64_t)(uintptr_t)*of, 0, {UINT(bytes[0].begin), 0, 0}, {UINT(bytes[0].end), 1, 1}});
}
static bool notes(const CopyRange &range, const Image &i, const VkImageSubresourceLayers &sub, VkOffset3D at, VkExtent3D size, bool level = false)
{
   if (i.shared) return range.object == CopyRange::ANYTHING;
   const UINT mip = sub.mipLevel;
   if (level) at = {}, size = {Image::level(i.width, mip), Image::level(i.height, mip), Image::level(i.depth, mip)};
   return alike(range, {(uint64_t)(uintptr_t)&i, mip + sub.baseArrayLayer * i.mips, {UINT(at.x), UINT(at.y), UINT(at.z)},
                        {at.x + size.width, at.y + size.height, at.z + size.depth}});
}
/* The levels a render target view stands for. */
struct Target {
   Image *image; UINT mip, first, layers;
   View view;
   void init(Device &dev, Resource &r, UINT level, UINT layer, UINT count)
   {
      image = object<Image>(r.storage.image); mip = level; first = layer; layers = count;
      view.dev = &dev; view.res = &r; view.type = ViewType::RTV;
      view.width = r.mipWidth(mip); view.height = r.mipHeight(mip); view.layers = layers;
      view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, first, layers};
      view.cache[0] = {r.storage.image, handle<VkImageView>(this), false, 0};
   }
};
static const CopyRange &target() { return running->copiesTo[running->copiesSinceBarrier - 1]; }
static const CopyRange &source() { return running->copiesFrom[running->copiesSinceBarrier - 1]; }

static std::vector<uint8_t> &bytes_of(VkBuffer b) { return object<Buffer>(b)->memory->bytes; }
static size_t linear(const Image &i, const VkBufferImageCopy &r, UINT y, UINT z)
{
   const UINT width = r.bufferRowLength ? r.bufferRowLength : r.imageExtent.width;
   const UINT height = r.bufferImageHeight ? r.bufferImageHeight : r.imageExtent.height;
   return r.bufferOffset + ((size_t)z * i.blocks(height) + y) * i.row(width);
}
static size_t tiled(const Image &i, const VkImageSubresourceLayers &sub, const VkOffset3D &at, UINT y, UINT z)
{
   CHECK(sub.layerCount == 1);
   return i.at(sub.mipLevel, sub.baseArrayLayer, at.x, at.y + y * i.block, at.z + z);
}

static void init_rows(Device &dev, Adapter &adapter)
{
   init(dev, adapter);
   recorded.clear(); queued.clear(); newLayout = nullptr; running = &dev; uploading = true;
   lastBarrier = sinceBarrier = joined = separated = 0; otherWork = true; everyCopyWaits = !dev.barrierDedup;
   dev.vk.CreateImage = [](VkDevice, const VkImageCreateInfo *in, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
      auto image = new Image{in->extent.width, in->extent.height, in->extent.depth, {}};
      image->mips = in->mipLevels; image->layers = in->arrayLayers;
      if (in->format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK) image->block = 4;
      if (in->format != VK_FORMAT_B8G8R8A8_UNORM) image->texel = 8;
      image->bytes.resize(image->at(0, image->layers));
      *out = handle<VkImage>(image); ++images; return VK_SUCCESS;
   };
   dev.vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out) VKAPI_CALL {
      *out = VK_NULL_HANDLE; return VK_ERROR_OUT_OF_HOST_MEMORY;
   };
   dev.vk.BeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo *) VKAPI_CALL {
      CHECK(recorded.empty()); lastBarrier = barriers; sinceBarrier = 0; otherWork = true; pass = false; return VK_SUCCESS;
   };
   dev.vk.CmdPipelineBarrier2 = [](VkCommandBuffer, const VkDependencyInfo *in) VKAPI_CALL {
      barriers += in->memoryBarrierCount;
      if (in->imageMemoryBarrierCount) newLayout = object<Image>(in->pImageMemoryBarriers->image);
   };
   dev.vk.CmdCopyBuffer = [](VkCommandBuffer, VkBuffer src, VkBuffer dst, UINT count, const VkBufferCopy *r) VKAPI_CALL {
      CHECK(count == 1);
      Command c; c.moves.push_back({&bytes_of(src), &bytes_of(dst), r->srcOffset, r->dstOffset, r->size});
      c.reads = read_by(c, false); c.writes = written_by(c, false);
      CHECK(notes(target(), dst, c.writes) && notes(source(), src, c.reads));
      CHECK(!meet(c.reads, c.writes)); copied(std::move(c));
   };
   dev.vk.CmdCopyImage = [](VkCommandBuffer, VkImage src, VkImageLayout, VkImage dst, VkImageLayout, UINT count,
                            const VkImageCopy *r) VKAPI_CALL {
      Image &from = *object<Image>(src), &to = *object<Image>(dst);
      CHECK(count == 1 && from.texel == to.texel && !uploading);
      CHECK(notes(target(), to, r->dstSubresource, r->dstOffset, r->extent, from.block != to.block));
      CHECK(notes(source(), from, r->srcSubresource, r->srcOffset, r->extent));
      Command c = rows(from.memory(), to.memory(), from.row(r->extent.width), from.blocks(r->extent.height), r->extent.depth,
         [&](UINT y, UINT z) { return tiled(from, r->srcSubresource, r->srcOffset, y, z); },
         [&](UINT y, UINT z) { return tiled(to, r->dstSubresource, r->dstOffset, y, z); });
      c.reads = read_by(c, true); c.writes = written_by(c, true);
      CHECK(!meet(c.reads, c.writes));
      /* Blocks of another size: the driver looks at the whole level. */
      const size_t begin = to.at(r->dstSubresource.mipLevel, r->dstSubresource.baseArrayLayer);
      if (from.block != to.block) c.writes = {{&to.memory(), begin, begin + to.size(r->dstSubresource.mipLevel)}};
      c.shared = from.shared || to.shared; copied(std::move(c), &from != &to ? &from : nullptr);
   };
   dev.vk.CmdCopyBufferToImage = [](VkCommandBuffer, VkBuffer src, VkImage dst, VkImageLayout, UINT count, const VkBufferImageCopy *r) VKAPI_CALL {
      Image &to = *object<Image>(dst); CHECK(count == 1);
      Command c = rows(bytes_of(src), to.memory(), to.row(r->imageExtent.width), to.blocks(r->imageExtent.height), r->imageExtent.depth,
         [&](UINT y, UINT z) { return linear(to, *r, y, z); },
         [&](UINT y, UINT z) { return tiled(to, r->imageSubresource, r->imageOffset, y, z); });
      c.reads = read_by(c, false); c.writes = written_by(c, true); c.shared = to.shared;
      CHECK(notes(target(), to, r->imageSubresource, r->imageOffset, r->imageExtent));
      CHECK(uploading ? !source().object : notes(source(), src, c.reads));
      copied(std::move(c));
   };
   dev.vk.CmdCopyImageToBuffer = [](VkCommandBuffer, VkImage src, VkImageLayout, VkBuffer dst, UINT count, const VkBufferImageCopy *r) VKAPI_CALL {
      Image &from = *object<Image>(src); CHECK(count == 1);
      Command c = rows(from.memory(), bytes_of(dst), from.row(r->imageExtent.width), from.blocks(r->imageExtent.height), r->imageExtent.depth,
         [&](UINT y, UINT z) { return tiled(from, r->imageSubresource, r->imageOffset, y, z); },
         [&](UINT y, UINT z) { return linear(from, *r, y, z); });
      c.reads = read_by(c, true); c.writes = written_by(c, false); c.shared = from.shared;
      CHECK(!uploading && notes(source(), from, r->imageSubresource, r->imageOffset, r->imageExtent) && notes(target(), dst, c.writes));
      copied(std::move(c), &from);
   };
   /* A clear which nothing else could take along. */
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *in) VKAPI_CALL {
      CHECK(in->colorAttachmentCount == 1 && in->pColorAttachments->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
      const Target &t = *object<Target>(in->pColorAttachments->imageView);
      Command c; c.seen = std::make_shared<Seen>();
      c.seen->got.assign(t.image->size(t.mip), uint8_t(in->pColorAttachments->clearValue.color.float32[0] * 255 + 0.5f));
      for (UINT i = 0; i < t.layers; ++i)
         c.moves.push_back({&c.seen->got, &t.image->memory(), 0, t.image->at(t.mip, t.first + i), t.image->size(t.mip)});
      otherWork = true; record(std::move(c));
   };
   dev.vk.CmdEndRendering = [](VkCommandBuffer) VKAPI_CALL {};
}

static void submit(Device &dev)
{
   flush_pending_clears(&dev, nullptr);
   if (!dev.cmd) return;
   queued.push_back({dev.recordingSeq(), std::move(recorded)}); recorded.clear();
   dev.submitted = dev.recordingSeq(); dev.sharedImages.clear();
   dev.freeCommands.push_back(dev.cmd); dev.cmd = VK_NULL_HANDLE; dev.cmdHasWork = false;
}

static void complete(Device &dev)
{
   if (queued.empty()) return;
   const Submission s = std::move(queued.front()); queued.erase(queued.begin());
   for (size_t begin = 0, end; begin < s.commands.size(); begin = end) {
      for (end = begin; end < s.commands.size() && s.commands[end].barrier == s.commands[begin].barrier;) ++end;
      for (size_t i = end; i-- > begin;) {
         for (const Move &m : s.commands[i].moves) std::memcpy(m.to->data() + m.target, m.from->data() + m.source, m.bytes);
         if (const Seen *seen = s.commands[i].seen.get()) CHECK(same(seen->got.data(), seen->want));
      }
   }
   completed = s.seq; retire(&dev);
}

/* What a draw or dispatch does here: it reads or writes a whole resource. */
static void draw_reads(Device &dev, Resource &r, const std::vector<uint16_t> &want)
{
   flush_pending_clears(&dev, nullptr);
   if (!pass) command_barrier(&dev); // Each pass begins with one.
   Command c; c.seen = std::make_shared<Seen>(); c.seen->got.resize(want.size()); c.seen->want = want;
   if (r.kind == ResKind::Image) {
      image_use(&dev, r.storage, false); barrier_for_read(&dev, r.storage.writeSerial);
      c.moves.push_back({&object<Image>(r.storage.image)->memory(), &c.seen->got, 0, 0, want.size()});
   } else {
      barrier_for_read(&dev, dev.bufferWriteSerial); buffer_use(&dev, &r);
      c.moves.push_back({&bytes_of(slice_buffer(&dev, r.slice)), &c.seen->got, r.slice.offset, 0, want.size()});
   }
   CHECK(cmd_draw(&dev)); otherWork = true; record(std::move(c)); pass = true;
}
static void draw_writes(Device &dev, Resource &r, std::vector<uint16_t> &want, uint8_t value)
{
   Command c; c.seen = std::make_shared<Seen>(); c.seen->got.assign(want.size(), value);
   want.assign(want.size(), value);
   CHECK(cmd_begin(&dev, r.kind == ResKind::Image ? &r.storage : nullptr));
   if (r.kind == ResKind::Image) {
      image_use(&dev, r.storage, true);
      c.moves.push_back({&c.seen->got, &object<Image>(r.storage.image)->memory(), 0, 0, want.size()});
   } else {
      buffer_use(&dev, &r, true); buffer_written(&dev);
      c.moves.push_back({&c.seen->got, &bytes_of(slice_buffer(&dev, r.slice)), 0, r.slice.offset, want.size()});
   }
   CHECK(cmd_draw(&dev)); otherWork = true; record(std::move(c));
}

static void copies_in_a_row(uint32_t seed, bool dedup)
{
   Adapter adapter; Device dev; dev.barrierDedup = dedup; init_rows(dev, adapter);
   D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
   std::mt19937 random(seed);
   const auto pick = [&](UINT n) { return UINT(random() % n); };
   struct Thing {
      Resource r;
      Image shape;
      std::vector<uint16_t> own, *want = &own; /* what Direct3D has written, laid out like the memory */
      std::vector<uint64_t> busy;              /* of a buffer: until when each four bytes are in use */
      uint8_t *cpu() { return r.kind == ResKind::Image ? object<Image>(r.storage.image)->memory().data() : r.slice.cpu(); }
   };
   constexpr auto plain = DXGI_FORMAT_B8G8R8A8_UNORM;
   const struct { UINT width, height, depth, mips, layers; DXGI_FORMAT format; VkFormat vk; UINT block, texel; } shapes[]{
      {13, 9, 1, 3, 2, plain, VK_FORMAT_B8G8R8A8_UNORM, 1, 4}, {16, 8, 1, 2, 1, plain, VK_FORMAT_B8G8R8A8_UNORM, 1, 4},
      {8, 6, 4, 2, 1, plain, VK_FORMAT_B8G8R8A8_UNORM, 1, 4},
      /* Two images of one allocation each, as if a device opened what it shares. */
      {12, 12, 1, 1, 1, plain, VK_FORMAT_B8G8R8A8_UNORM, 1, 4}, {12, 12, 1, 1, 1, plain, VK_FORMAT_B8G8R8A8_UNORM, 1, 4},
      {10, 10, 1, 1, 1, plain, VK_FORMAT_B8G8R8A8_UNORM, 1, 4}, {10, 10, 1, 1, 1, plain, VK_FORMAT_B8G8R8A8_UNORM, 1, 4},
      {16, 16, 1, 4, 1, DXGI_FORMAT_BC1_UNORM, VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 4, 8},
      {16, 16, 1, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, 1, 8},
      {4, 4, 1, 3, 1, DXGI_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_UINT, 1, 8}};
   constexpr UINT PLAIN = 7;
   Thing textures[std::size(shapes)], stagings[4], buffers_[4];
   for (UINT i = 0; i < std::size(shapes); ++i) {
      Thing &a = textures[i]; Resource &r = a.r; const auto &s = shapes[i];
      r.dev = &dev; r.kind = ResKind::Image; r.format = s.format; r.vkFormat = s.vk; r.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      r.dim = s.depth > 1 ? D3D10DDIRESOURCE_TEXTURE3D : D3D10DDIRESOURCE_TEXTURE2D;
      r.imageType = s.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
      r.width = s.width; r.height = s.height; r.depth = s.depth; r.mips = s.mips; r.arraySize = s.layers;
      r.maps.resize(r.subresources());
      CHECK(image_create(&dev, &r) == S_OK);
      a.shape = {s.width, s.height, s.depth, {}}; a.shape.mips = s.mips; a.shape.layers = s.layers; a.shape.block = s.block; a.shape.texel = s.texel;
      a.own.resize(a.shape.at(0, s.layers));
      CHECK(a.own.size() == object<Image>(r.storage.image)->bytes.size());
      r.storage.preinitialized = i == 3 || i == 4; r.storage.externalShared = i == 5 || i == 6;
      object<Image>(r.storage.image)->shared = i >= 3 && i <= 6;
      if (i == 4 || i == 6) { object<Image>(r.storage.image)->alias = object<Image>(textures[i - 1].r.storage.image); a.want = &textures[i - 1].own; }
   }
   Target targets[PLAIN][4]; // The last level, the first one, and the first and the last layer of that.
   for (UINT i = 0; i < PLAIN; ++i) for (UINT j = 0; j < 4; ++j)
      targets[i][j].init(dev, textures[i].r, j ? 0 : shapes[i].mips - 1, j == 3 ? shapes[i].layers - 1 : 0, j < 2 ? shapes[i].layers : 1);
   for (UINT i = 0; i < std::size(stagings); ++i) {
      constexpr UINT image[] = {0, 2, PLAIN, PLAIN + 2};
      Thing &a = stagings[i]; Resource &r = a.r; const auto &s = shapes[image[i]];
      r.dev = &dev; r.kind = ResKind::Staging; r.format = s.format; r.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      r.dim = s.depth > 1 ? D3D10DDIRESOURCE_TEXTURE3D : D3D10DDIRESOURCE_TEXTURE2D;
      r.width = s.width; r.height = s.height; r.depth = s.depth; r.mips = s.mips; r.arraySize = s.layers;
      a.shape = {s.width, s.height, s.depth, {}}; a.shape.mips = s.mips; a.shape.layers = s.layers;
      a.shape.block = s.block; a.shape.texel = s.texel;
      for (UINT sub = 0; sub < r.subresources(); ++sub) {
         const UINT mip = sub % r.mips, pitch = UINT(a.shape.row(r.mipWidth(mip))) + 3 * s.texel;
         const UINT slice = pitch * a.shape.blocks(r.mipHeight(mip));
         r.layout.push_back({r.size, pitch, slice, r.mipWidth(mip), r.mipHeight(mip), r.mipDepth(mip)});
         r.size += (VkDeviceSize)slice * r.mipDepth(mip);
      }
      CHECK(slice_alloc(&dev, r.size, 256, &r.slice) == S_OK);
      std::memset(r.slice.cpu(), 0, r.size); a.own.resize(r.size);
   }
   for (UINT i = 0; i < 4; ++i) {
      Thing &a = buffers_[i]; Resource &r = a.r;
      constexpr UINT sizes[]{256, 4096, 6000, 20000};
      r.dev = &dev; r.size = r.width = sizes[i];
      CHECK(resource_slice_alloc(&r, &r.slice) == S_OK);
      std::memset(r.slice.cpu(), 0, r.size); a.own.resize(r.size); a.busy.resize(r.size / 4);
   }

   /* Where a texel lies in the memory of a texture or staging texture. */
   const auto at = [](const Thing &a, UINT sub, UINT x, UINT y, UINT z) {
      if (a.r.kind == ResKind::Image) return a.shape.at(sub % a.r.mips, sub / a.r.mips, x, y, z);
      const SubLayout &l = a.r.layout[sub];
      return size_t(l.offset + (size_t)z * l.depthPitch + (size_t)(y / a.shape.block) * l.rowPitch +
                    (x / a.shape.block) * a.shape.texel);
   };
   const auto some = [&](UINT size, UINT most, UINT step, UINT &begin, UINT &count) { // In steps, or up to the edge.
      count = 1 + pick(std::min(most, size)); begin = pick(size - count + 1);
      begin -= begin % step; count = std::min(size - begin, (count + step - 1) / step * step);
   };
   std::vector<uint8_t> data;
   const auto fresh = [&](size_t bytes) { data.resize(bytes); for (auto &b : data) b = uint8_t(random()); };
   const auto use = [&](Thing &a, size_t begin, size_t end) {
      for (size_t i = begin / 4; i < std::min(a.busy.size(), (end + 3) / 4); ++i) a.busy[i] = dev.recordingSeq();
   };

   const auto update_texture = [&](Thing &a) {
      const UINT sub = pick(a.r.subresources()), mip = sub % a.r.mips;
      UINT x = 0, y = 0, z = 0, w = a.r.mipWidth(mip), h = a.r.mipHeight(mip), d = a.r.mipDepth(mip);
      const bool whole = !pick(4), mapped = whole && pick(2);
      if (!whole) { some(w, 6, a.shape.block, x, w); some(h, 5, a.shape.block, y, h); some(d, 2, 1, z, d); }
      const size_t bytes = a.shape.row(w); const UINT count = a.shape.blocks(h);
      UINT pitch = UINT(bytes) + 4 * pick(3), depthPitch = pitch * count + 4 * pick(3);
      const D3D10_DDI_BOX box{LONG(x), LONG(y), LONG(z), LONG(x + w), LONG(y + h), LONG(z + d)};
      if (mapped) {
         D3D10DDI_MAPPED_SUBRESOURCE m{}; t.pfnResourceMap({&dev}, {&a.r}, sub, D3D10_DDI_MAP_WRITE_DISCARD, 0, &m);
         CHECK(m.pData); pitch = m.RowPitch; depthPitch = m.DepthPitch; fresh((size_t)depthPitch * d);
         std::memcpy(m.pData, data.data(), data.size()); t.pfnResourceUnmap({&dev}, {&a.r}, sub);
      } else {
         fresh((size_t)depthPitch * d);
         t.pfnResourceUpdateSubresourceUP({&dev}, {&a.r}, sub, whole ? nullptr : &box, data.data(), pitch, depthPitch, pick(3));
      }
      for (UINT k = 0; k < d; ++k) for (UINT j = 0; j < count; ++j)
         std::copy_n(&data[(size_t)k * depthPitch + (size_t)j * pitch], bytes, &(*a.want)[at(a, sub, x, y + j * a.shape.block, z + k)]);
      std::fill(data.begin(), data.end(), 0xee);
   };
   const auto copy_texture = [&](Thing &to, Thing &from) {
      const UINT fs = from.shape.block, ts = to.shape.block; // A block here can be a texel there.
      const UINT src = pick(from.r.subresources()), dst = pick(to.r.subresources()), sm = src % from.r.mips, dm = dst % to.r.mips;
      /* A sub-block mip can be the edge of a BC image. Avoid generating
       * a same-format copy between that edge and a larger full block.
       */
      if (fs == ts && fs > 1 && from.r.mipWidth(sm) != to.r.mipWidth(dm) &&
          (from.r.mipWidth(sm) < fs || to.r.mipWidth(dm) < ts))
         return;
      const auto place = [&](UINT have, UINT room, UINT f, UINT u, UINT &begin, UINT &count, UINT &where) {
         const UINT blocks = (have + f - 1) / f, places = (room + u - 1) / u, n = 1 + pick(std::min(blocks, places));
         begin = pick(blocks - n + 1) * f; count = std::min(have - begin, n * f);
         where = pick(places - n + 1) * u;
      };
      UINT x, y, z, w, h, d, dx, dy, dz;
      place(from.r.mipWidth(sm), to.r.mipWidth(dm), fs, ts, x, w, dx);
      place(from.r.mipHeight(sm), to.r.mipHeight(dm), fs, ts, y, h, dy);
      place(from.r.mipDepth(sm), to.r.mipDepth(dm), 1, 1, z, d, dz);
      const D3D10_DDI_BOX box{LONG(x), LONG(y), LONG(z), LONG(x + w), LONG(y + h), LONG(z + d)};
      uploading = false;
      t.pfnResourceCopyRegion({&dev}, {&to.r}, dst, dx, dy, dz, {&from.r}, src, &box, pick(3));
      uploading = true;
      const std::vector<uint16_t> before = *from.want;
      for (UINT k = 0; k < d; ++k) for (UINT j = 0; j < from.shape.blocks(h); ++j)
         std::copy_n(&before[at(from, src, x, y + j * fs, z + k)], from.shape.row(w), &(*to.want)[at(to, dst, dx, dy + j * ts, dz + k)]);
   };
   const auto update_buffer = [&](Thing &a) {
      const UINT size = UINT(a.r.size);
      constexpr UINT hints[]{D3D11_1DDI_COPY_DISCARD, D3D11_1DDI_COPY_NO_OVERWRITE};
      UINT begin = 0, end = size, flags = pick(4) ? 0 : hints[pick(2)];
      if (pick(6)) { UINT count; some(size, pick(2) ? 64 : size, 4, begin, count); end = begin + count; }
      if (flags == D3D11_1DDI_COPY_NO_OVERWRITE) // Only for what is not in use.
         for (UINT i = begin / 4; i < (end + 3) / 4; ++i) if (a.busy[i] > completed) flags = 0;
      if (flags == D3D11_1DDI_COPY_DISCARD) a.want->assign(size, UNKNOWN);
      fresh(end - begin);
      const D3D10_DDI_BOX box{LONG(begin), 0, 0, LONG(end), 1, 1};
      t.pfnResourceUpdateSubresourceUP({&dev}, {&a.r}, 0, begin || end != size || pick(2) ? &box : nullptr, data.data(), 0, 0, flags);
      std::copy(data.begin(), data.end(), a.want->begin() + begin);
      std::fill(data.begin(), data.end(), 0xee);
   };
   const auto copy_buffer = [&](Thing &to, Thing &from) {
      UINT begin, count; some(UINT(from.r.size), UINT(std::min(from.r.size, to.r.size)), 4, begin, count);
      const UINT where = pick(UINT(to.r.size) - count + 1) & ~3u;
      const D3D10_DDI_BOX box{LONG(begin), 0, 0, LONG(begin + count), 1, 1};
      uploading = false; t.pfnResourceCopyRegion({&dev}, {&to.r}, 0, where, 0, 0, {&from.r}, 0, &box, 0); uploading = true;
      const std::vector<uint16_t> before(from.want->begin() + begin, from.want->begin() + begin + count);
      std::copy(before.begin(), before.end(), to.want->begin() + where);
      use(from, begin, begin + count); use(to, where, where + count);
   };
   /* Clears wait for the render pass of their image, or for a copy of it. */
   const auto clear = [&](UINT i, UINT j) {
      Thing &a = textures[i]; const Target &to = targets[i][j];
      const uint8_t value = uint8_t(random()); FLOAT color[4]; std::fill_n(color, 4, value / 255.0f);
      /* Only one which reaches the same texels through another view has to
       * come first, and takes along those before it. */
      const size_t commands = recorded.size(), waiting = dev.pendingClears.size();
      bool again = false, meets = false;
      for (const PendingClear &c : dev.pendingClears) {
         const Target &other = *object<Target>(c.view->cache[0].view);
         again |= &other == &to;
         const bool layers = other.first < to.first + to.layers && to.first < other.first + other.layers;
         meets |= &other != &to && (other.image == to.image ? other.mip == to.mip && layers : other.image->shared && to.image->shared);
      }
      t.pfnClearRenderTargetView({&dev}, {&targets[i][j].view}, color);
      CHECK(!again || !meets);
      CHECK(recorded.size() == commands + (meets ? waiting : 0) && dev.pendingClears.size() == (meets ? 1 : waiting + !again));
      for (UINT layer = 0; layer < to.layers; ++layer)
         std::fill_n(a.want->begin() + a.shape.at(to.mip, to.first + layer), a.shape.size(to.mip), value);
   };
   UINT passed = 0;
   const auto beside = [&](const Thing &x, const Thing &y, auto &&copy) {
      const size_t before = dev.pendingClears.size(), commands = recorded.size();
      size_t waiting = before;
      for (const PendingClear &c : dev.pendingClears) for (const Thing *thing : {&x, &y})
         if (thing->r.kind == ResKind::Image && (c.view->res == &thing->r || object<Image>(thing->r.storage.image)->shared)) waiting = 0;
      copy();
      if (recorded.size() == commands) waiting = before; // From a place to the same place.
      CHECK(dev.pendingClears.size() == waiting); passed += waiting != 0;
   };
   const auto any = [&]() -> Thing & {
      const UINT i = pick(std::size(shapes) + 4); return i < std::size(shapes) ? textures[i] : buffers_[i - std::size(shapes)];
   };
   const auto check = [&] {
      for (auto &a : textures) CHECK(same(a.cpu(), *a.want));
      for (auto &a : stagings) CHECK(same(a.cpu(), *a.want));
      for (auto &a : buffers_) CHECK(same(a.cpu(), *a.want));
   };
   /* A single 64-bit texel holds the bytes of a 4x4 BC1 block. Exercise
    * each direction with padding, subregions, small mips and queued reuse.
    * The first and last copies check the entire level, including its tail.
    */
   for (UINT direction = 0; direction < 2; ++direction) {
      Thing &a = stagings[2 + direction], &b = stagings[3 - direction];
      Thing &x = textures[direction ? PLAIN : PLAIN + 2];
      for (size_t i = 0; i < a.own.size(); ++i)
         (*a.want)[i] = a.cpu()[i] = uint8_t(i * 5 + 1);
      for (UINT sub = 0; sub < 3; ++sub) {
         const UINT n = 4 >> sub;
         const auto whole = [&](Thing &to, Thing &from) {
            uploading = false;
            t.pfnResourceCopyRegion({&dev}, {&to.r}, sub, 0, 0, 0, {&from.r}, sub, nullptr, 0);
            uploading = true;
            CHECK(!errors && SUCCEEDED(dev.lost));
            for (UINT j = 0; j < n; j++)
               std::copy_n(&(*from.want)[at(from, sub, 0, j * from.shape.block, 0)], n * 8,
                           &(*to.want)[at(to, sub, 0, j * to.shape.block, 0)]);
         };
         whole(x, a);
         whole(a, x);
         for (unsigned j = 0; j < 32; j++) {
            copy_texture(x, a);
            copy_texture(a, x);
         }
         whole(a, x);
         submit(dev);
         while (!queued.empty()) complete(dev);
         check();
         /* Reinterpret a staging texture in host memory too. */
         whole(b, a);
         copy_texture(a, b);
         check();
      }
   }
   /* Four plain texels cannot fit the last three BC blocks. The same
    * applies in reverse if the destination has only three texels left.
    * Misaligned block offsets must not advance the command stream.
    */
   const auto reject = [&](Thing &to, UINT x, Thing &from, const D3D10_DDI_BOX *box) {
      const size_t before = recorded.size();
      t.pfnResourceCopyRegion({&dev}, {&to.r}, 0, x, 0, 0, {&from.r}, 0, box, 0);
      CHECK(errors == 1 && error == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && before == recorded.size());
      dev.lost = S_OK; // Inject each rejected copy independently.
      errors = 0;
   };
   const D3D10_DDI_BOX one{0, 0, 0, 1, 1, 1}, shifted{2, 0, 0, 6, 4, 1};
   reject(textures[PLAIN], 4, stagings[3], nullptr);
   reject(stagings[3], 1, textures[PLAIN], nullptr);
   reject(stagings[2], 2, textures[PLAIN + 2], &one);
   reject(textures[PLAIN + 2], 0, stagings[2], &shifted);
   check();
   UINT draws = 0, checks = 0;
   for (UINT step = 0; step < 1500; ++step) {
      const UINT kind = pick(17), count = pick(3) ? 1 + pick(6) : 1 + pick(30);
      Thing &a = textures[pick(std::size(shapes))], &b = buffers_[pick(4)], &s = stagings[pick(2)];
      const bool one = pick(2); // Often many copies into one resource.
      for (UINT i = 0; i < count; ++i) {
         if (kind < 4) { Thing &to = one ? a : textures[pick(std::size(shapes))]; beside(to, to, [&] { update_texture(to); }); }
         else if (kind < 6) {
            Thing &from = textures[pick(PLAIN)], &to = one && &a < &textures[PLAIN] ? a : textures[pick(PLAIN)];
            if (from.want != to.want || &from == &to) beside(to, from, [&] { copy_texture(to, from); });
         } else if (kind == 6) {
            Thing &from = textures[PLAIN + pick(2)], &to = textures[PLAIN + pick(2)];
            beside(to, from, [&] { copy_texture(to, from); });
         } else if (kind < 9) { // Through one staging texture, in both directions.
            Thing &other = textures[pick(PLAIN)]; const bool down = pick(2);
            beside(s, other, [&] { if (down) copy_texture(s, other); else copy_texture(other, s); });
         }
         else if (kind < 12) { Thing &to = one ? b : buffers_[pick(4)]; beside(to, to, [&] { update_buffer(to); }); }
         else if (kind == 12) { Thing &to = one ? b : buffers_[pick(4)], &from = buffers_[pick(4)]; beside(to, from, [&] { copy_buffer(to, from); }); }
         else if (i > 4) break;
         else if (kind == 16) clear(pick(PLAIN), pick(4));
         else if (kind == 13) { Thing &r = any(); draw_reads(dev, r.r, *r.want); use(r, 0, r.r.size); ++draws; }
         else if (kind == 14) { Thing &r = any(); draw_writes(dev, r.r, *r.want, uint8_t(random())); use(r, 0, r.r.size); ++draws; }
         else if (pick(2)) submit(dev);
         else complete(dev);
         CHECK(!errors && !waits && SUCCEEDED(dev.lost));
      }
      if (step % 100 == 99) {
         submit(dev); while (!queued.empty()) complete(dev);
         check(); ++checks;
      }
      /* An image which no command has used yet gets its layout again. */
      if (!pick(20) && a.r.storage.lastUse != dev.recordingSeq()) a.r.storage.layoutReady = false;
   }
   CHECK(draws > 100 && checks == 15 && separated > 1000 && passed > 100 && (dedup ? joined > 700 : !joined));
   for (auto &a : textures) storage_destroy(&dev, a.r.storage, true);
   for (auto &a : stagings) slice_release(&dev, a.r.slice, 0);
   for (auto &a : buffers_) slice_release(&dev, a.r.slice, 0);
   upload_destroy(&dev); CHECK(!images && !buffers && !memories && !waits);
}

/* An update of a part leaves the rest alone and what earlier work reads. It
 * never waits: the CPU carries over what little there is, else the GPU copies. */
static void buffer_updates()
{
   enum State { Idle, Read, ReadSubmitted, Written, WrittenSubmitted, Done };
   constexpr UINT begin = 64, part = 256;
   for (const UINT size : {part + 4096, part + 4096 + 4, 100000u}) for (const bool whole : {false, true})
   for (const UINT flags : {0, int(D3D11_1DDI_COPY_DISCARD), int(D3D11_1DDI_COPY_NO_OVERWRITE)})
   for (const State state : {Idle, Read, ReadSubmitted, Written, WrittenSubmitted, Done}) for (const bool unmapped : {false, true}) {
      Adapter adapter; Device dev; init_rows(dev, adapter);
      D3DWDDM1_3DDI_DEVICEFUNCS t; device_fill_table13(&t);
      Resource r; r.dev = &dev; r.size = r.width = size;
      CHECK(resource_slice_alloc(&r, &r.slice) == S_OK);
      std::vector<uint8_t> data(size); fill(data);
      std::memcpy(r.slice.cpu(), data.data(), size);
      std::vector<uint16_t> want(data.begin(), data.end());
      auto early = want; // Without a promise the update does not show there.
      if (flags == D3D11_1DDI_COPY_NO_OVERWRITE && !whole) std::fill_n(early.begin() + begin, part, UNKNOWN);
      if (state == Read || state == ReadSubmitted || state == Done) draw_reads(dev, r, early);
      if (state == Written || state == WrittenSubmitted) draw_writes(dev, r, want, 0x5a);
      if (state == ReadSubmitted || state == WrittenSubmitted || state == Done) submit(dev);
      if (state == Done) complete(dev);

      const Slice before = r.slice; const size_t commands = recorded.size();
      const D3D10_DDI_BOX box{LONG(begin), 0, 0, LONG(begin + part), 1, 1};
      uint8_t *const mapping = r.slice.chunk->cpu;
      if (unmapped) r.slice.chunk->cpu = nullptr; // As after an Offer.
      data.assign(size, 0xc3);
      t.pfnResourceUpdateSubresourceUP({&dev}, {&r}, 0, whole ? nullptr : &box, data.data(), 0, 0, flags);
      if (flags == D3D11_1DDI_COPY_DISCARD) want.assign(size, UNKNOWN);
      std::fill_n(want.begin() + (whole ? 0 : begin), whole ? size : part, 0xc3);

      const bool writing = state == Written || state == WrittenSubmitted, reading = state == Read || state == ReadSubmitted;
      const bool forget = whole || flags == D3D11_1DDI_COPY_DISCARD, little = size - part <= 4096;
      const bool patched = !forget && (writing || (reading && !flags && !little));
      const bool renamed = (writing || reading) && (forget || (!writing && !flags && little));
      CHECK(!errors && !waits && recorded.size() == commands + patched);
      CHECK((r.slice.chunk != before.chunk || r.slice.offset != before.offset) == renamed);
      CHECK(!renamed || (!r.sliceLastUse && !r.sliceLastWrite));
      before.chunk->cpu = mapping;
      CHECK(patched ? r.sliceLastWrite == dev.recordingSeq() && r.sliceLastUse == dev.recordingSeq() : same(r.slice.cpu(), want));
      draw_reads(dev, r, want); submit(dev);
      while (!queued.empty()) complete(dev);
      CHECK(same(r.slice.cpu(), want));
      slice_release(&dev, r.slice, 0); upload_destroy(&dev); CHECK(!buffers && !memories && !waits);
   }
}

/* A submission can write to 16 allocations of the runtime at most. Copies to
 * more of them go into another one, and none is recorded if that fails. The
 * same goes for a clear which waited for all of them. */
static void copies_to_displayable_images()
{
   for (const bool clearing : {false, true}) for (const bool failing : {false, true}) {
      Adapter adapter; Device dev; init_rows(dev, adapter);
      D3D10DDI_DEVICEFUNCS t{}; resource_fill_table(&t); draw_fill_table(&t);
      static std::vector<std::vector<uint32_t>> written; static bool fail;
      written.clear(); fail = failing;
      dev.vk.EndCommandBuffer = [](VkCommandBuffer) VKAPI_CALL { return VK_SUCCESS; };
      dev.vk.ResetCommandBuffer = [](VkCommandBuffer, VkCommandBufferResetFlags) VKAPI_CALL { return VK_SUCCESS; };
      dev.vk.QueueSubmit2 = [](VkQueue, uint32_t count, const VkSubmitInfo2 *in, VkFence) VKAPI_CALL {
         CHECK(count == 1 && in->pNext);
         if (fail) return VK_ERROR_DEVICE_LOST;
         const auto *w = static_cast<const wsi_win32_written_primaries *>(in->pNext);
         written.emplace_back(w->allocations, w->allocations + w->count);
         queued.push_back({in->pSignalSemaphoreInfos->value, std::move(recorded)}); recorded.clear();
         return VK_SUCCESS;
      };
      dev.freeCommands.push_back((VkCommandBuffer)(uintptr_t)9);
      Resource images_[17]; std::vector<uint16_t> want[17];
      for (UINT i = 0; i < 17; ++i) {
         Resource &r = images_[i];
         r.dev = &dev; r.kind = ResKind::Image; r.format = DXGI_FORMAT_B8G8R8A8_UNORM; r.vkFormat = VK_FORMAT_B8G8R8A8_UNORM;
         r.aspects = VK_IMAGE_ASPECT_COLOR_BIT; r.dim = D3D10DDIRESOURCE_TEXTURE2D; r.imageType = VK_IMAGE_TYPE_2D;
         r.width = r.height = 4; r.maps.resize(1);
         CHECK(image_create(&dev, &r) == S_OK);
         r.storage.writtenAllocation = 100 + i;
      }
      const auto update = [&](UINT i, uint8_t value) {
         std::vector<uint8_t> data(64, value); want[i].assign(64, value);
         t.pfnResourceUpdateSubresourceUP({&dev}, {&images_[i]}, 0, nullptr, data.data(), 16, 64);
      };
      Target last; last.init(dev, images_[16], 0, 0, 1);
      if (clearing) {
         FLOAT color[]{17 / 255.0f, 17 / 255.0f, 17 / 255.0f, 17 / 255.0f}; want[16].assign(64, 17);
         t.pfnClearRenderTargetView({&dev}, {&last.view}, color);
      }
      for (UINT i = 0; i < 16; ++i) update(i, uint8_t(i + 1));
      CHECK(!errors && queued.empty() && recorded.size() == 16 && dev.writtenCount == 16 && dev.pendingClears.size() == clearing);
      if (clearing) flush_pending_clears(&dev, nullptr);
      else update(16, 17);
      if (failing) CHECK(errors && FAILED(dev.lost) && recorded.size() == 16 && !images_[16].storage.lastUse);
      else {
         CHECK(!errors && queued.size() == 1 && recorded.size() == 1 && dev.writtenCount == 1 && dev.writtenAllocations[0] == 116);
         CHECK(written.size() == 1 && written[0].size() == 16 && written[0][0] == 100 && written[0][15] == 115);
         CHECK(images_[0].storage.lastUse == 7 && images_[16].storage.lastUse == 8);
         if (!clearing) update(16, 18);
         CHECK(dev.writtenCount == 1);
         CHECK(flush(&dev, false) == S_OK && queued.size() == 2 && written[1] == std::vector<uint32_t>{116});
         while (!queued.empty()) complete(dev);
         for (UINT i = 0; i < 17; ++i) CHECK(same(object<Image>(images_[i].storage.image)->bytes.data(), want[i]));
      }
      for (Resource &r : images_) storage_destroy(&dev, r.storage, true);
      upload_destroy(&dev); CHECK(!images && !buffers && !memories && !waits);
   }
}

/* Whatever fails, the buffer keeps its bytes and its storage, and what was
 * taken for the update goes back. */
static void buffer_update_failures()
{
   enum Failure { NoStorage, NoUpload, NoMapping, NoCommands, Lost };
   for (const Failure failure : {NoStorage, NoUpload, NoMapping, NoCommands, Lost}) {
      Adapter adapter; Device dev; init_rows(dev, adapter);
      D3D10DDI_DEVICEFUNCS t{}; resource_fill_table(&t);
      const UINT size = failure == NoStorage || failure == NoMapping ? 4000 : 100000; // The CPU or the GPU
      Resource r; r.dev = &dev; r.size = r.width = size;
      CHECK(resource_slice_alloc(&r, &r.slice) == S_OK);
      std::vector<uint8_t> data(size); fill(data); std::memcpy(r.slice.cpu(), data.data(), size);
      std::vector<uint16_t> want(data.begin(), data.end());
      draw_reads(dev, r, want);
      std::vector<Slice> taken; Slice slice;
      if (failure == NoStorage) { failStage = 2; while (SUCCEEDED(resource_slice_alloc(&r, &slice))) taken.push_back(slice); }
      CHECK(slice_alloc(&dev, 16, 16, &slice) == (failure == NoStorage ? E_OUTOFMEMORY : S_OK));
      if (failure == NoUpload) { failStage = 2; dev.currentChunk->used = dev.currentChunk->size; }
      if (failure == NoCommands) { submit(dev); dev.freeCommands.clear(); }
      if (failure == Lost) dev.lost = DXGI_ERROR_DEVICE_REMOVED;
      uint8_t *const mapped = r.slice.chunk->cpu;
      if (failure == NoMapping) { failStage = 7; r.slice.chunk->cpu = nullptr; }
      const Slice before = r.slice; const uint64_t last = r.sliceLastUse;
      std::vector<uint32_t> live; for (const Chunk *c : dev.chunks) live.push_back(c->live);
      const size_t commands = recorded.size(); errors = 0;
      const D3D10_DDI_BOX box{64, 0, 0, 320, 1, 1};
      data.assign(256, 0xc3);
      t.pfnResourceUpdateSubresourceUP({&dev}, {&r}, 0, &box, data.data(), 0, 0);
      r.slice.chunk->cpu = mapped;
      CHECK(errors && recorded.size() == commands && r.slice.chunk == before.chunk && r.slice.offset == before.offset);
      CHECK(r.sliceLastUse == last && !r.sliceLastWrite && same(r.slice.cpu(), want) && dev.chunks.size() == live.size());
      for (size_t i = 0; i < live.size(); ++i) CHECK(dev.chunks[i]->live == live[i]);
      CHECK(FAILED(dev.lost) == (failure == NoCommands || failure == Lost));
      if (failure == NoStorage || failure == NoUpload) CHECK(errors == 1 && error == E_OUTOFMEMORY);
      /* Nothing is wrong with the next one. */
      failStage = errors = 0; dev.lost = S_OK;
      if (failure == NoCommands) dev.freeCommands.push_back((VkCommandBuffer)(uintptr_t)2);
      t.pfnResourceUpdateSubresourceUP({&dev}, {&r}, 0, &box, data.data(), 0, 0);
      std::fill_n(want.begin() + 64, 256, 0xc3);
      CHECK(!errors); draw_reads(dev, r, want); submit(dev);
      while (!queued.empty()) complete(dev);
      CHECK(same(r.slice.cpu(), want) && !waits);
      for (const Slice &s : taken) slice_release(&dev, s, 0);
      if (failure != NoStorage) slice_release(&dev, slice, 0);
      slice_release(&dev, r.slice, 0); upload_destroy(&dev); CHECK(!buffers && !memories);
   }
}
}

void overlap_contracts()
{
   buffer_updates(); buffer_update_failures(); copies_to_displayable_images();
   for (uint32_t seed = 1; seed <= 6; ++seed) copies_in_a_row(seed, seed % 3);
   std::puts("PASS: copies in a row wait only for those they have something in common with, partial buffer updates never wait for the GPU, and the order between two barriers makes no difference (CPU control)");
   dxgi_linear_destination_contract();
   dxgi_self_blt(1, 1, 3, 2); dxgi_self_blt(3, 2, 1, 1);
   buffer_copy(4, 12); buffer_copy(12, 4);
   image_copy(1, 1, 1, 3, 2); image_copy(1, 3, 2, 1, 1); image_copy(3, 1, 1, 3, 2);
   staging_copy(); buffer_scratch_failures(); discard_hint();
   std::puts("PASS: overlapping buffer/image/staging copies preserve snapshot pixels and outside bytes, use legal scratch transfers/barriers, retire only after completion; Discard preserves in-flight ownership (CPU control)");
}
