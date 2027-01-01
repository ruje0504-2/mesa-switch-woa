/* SPDX-License-Identifier: MIT
 * Public video DDIs with CPU KMT/Vulkan substitutes. Exercises retained
 * failed cleanup, frame errors, array backing and decoder-buffer bounds.
 * The generated pixels and counters are controls, never hardware evidence.
 */
#include "tgd3d.h"
#include "tgd3d_dxva_h264.h"
#include "nouveau/vulkan/nvkmd/windows/nvdec_escape_abi.h"
#include "../../../../tegra-x1-wddm/windows/nvdec_control.h"
#include <d3dkmthk.h>
#include <malloc.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

using namespace tgd3d;
int program_fail_new_after(int count);
long program_live_allocations();
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)
namespace {
struct Geometry {
   UINT width, sample_height, texture_height, kmd_pitch, coded_height;
   UINT transfer_bytes() const { return kmd_pitch * coded_height * 3 / 2; }
   UINT texture_bytes() const { return width * texture_height * 3 / 2; }
};
constexpr Geometry hd720 = {1280, 720, 720, 1280, 720};
const GUID h264 = {0x1b81be68,0xa0c7,0x11d3,{0xb9,0x84,0x00,0xc0,0x4f,0x2e,0x73,0xc5}};
struct Memory { std::vector<uint8_t> bytes; };
struct Buffer { VkDeviceSize size; };
struct State {
   Geometry geometry = hd720;
   unsigned expected_slot = 2;
   int expected_ref = -1;
   LONG load_error = 0, close_error = 0, destroy_error = 0;
   unsigned opens = 0, devices = 0, decodes = 0, destroys = 0, closes = 0;
   unsigned buffers = 0, memories = 0, notifications = 0;
   bool short_output = false;
   HRESULT error = S_OK;
   unsigned slices = 1;
   LONG delivery_error = 0, decode_error = 0;
   const void *packet = nullptr;  // of the last frame
   std::vector<uint8_t> request;  // what came in it
} state;
template<typename T, typename H> T *object(H h) { return (T *)(uintptr_t)h; }
template<typename H, typename T> H handle(T *p) { return (H)(uintptr_t)p; }
}

extern "C" NTSTATUS APIENTRY D3DKMTOpenAdapterFromLuid(const D3DKMT_OPENADAPTERFROMLUID *a)
{
   CHECK(a->AdapterLuid.LowPart == 0x1234 && !a->AdapterLuid.HighPart);
   ++state.opens; const_cast<D3DKMT_OPENADAPTERFROMLUID *>(a)->hAdapter = 10; return 0;
}
extern "C" NTSTATUS APIENTRY D3DKMTCreateDevice(D3DKMT_CREATEDEVICE *d)
{ CHECK(d->hAdapter == 10); ++state.devices; d->hDevice = 20; return 0; }
extern "C" NTSTATUS APIENTRY D3DKMTDestroyDevice(const D3DKMT_DESTROYDEVICE *d)
{ CHECK(d->hDevice == 20); ++state.destroys; return state.destroy_error; }
extern "C" NTSTATUS APIENTRY D3DKMTCloseAdapter(const D3DKMT_CLOSEADAPTER *a)
{ CHECK(a->hAdapter == 10); ++state.closes; return 0; }
extern "C" NTSTATUS APIENTRY D3DKMTEscape(const D3DKMT_ESCAPE *e)
{
   CHECK(e->hAdapter == 10 && e->hDevice == 20 && e->Flags.Value == 1 && !e->hContext);
   auto *h = static_cast<tg_nvdec_escape *>(e->pPrivateDriverData);
   CHECK(h->size == e->PrivateDriverDataSize);
   CHECK(h->magic == TG_NVDEC_ESCAPE_MAGIC && h->version == TG_NVDEC_ESCAPE_VERSION && !h->result && !h->reserved);
   CHECK(h->size == sizeof(*h) + std::max(h->input_bytes, h->output_bytes) && _msize(h) >= h->size);
   void *payload = h + 1;
   switch (h->command) {
   case TG_NVDEC_ESCAPE_LOAD: {
      auto req = *static_cast<tg_nvdec_load_request *>(payload);
      CHECK(req.version == 1 && req.size == 128000);
      h->session = 31; h->result = state.load_error;
      auto *out = static_cast<tg_nvdec_load_result *>(payload);
      *out = {}; out->version = 1; out->booted = !state.load_error; out->firmware_bytes = 128000;
      std::memcpy(out->sha256, req.sha256, 32); return 0;
   }
   case TG_NVDEC_ESCAPE_CONFIGURE: {
      auto req = *static_cast<tg_nvdec_config_request *>(payload);
      const auto &g = state.geometry;
      CHECK(h->session == 31 && req.width == g.width && req.height == g.sample_height);
      auto *out = static_cast<tg_nvdec_config_result *>(payload);
      *out = {}; out->version = 1; out->pitch = g.kmd_pitch; out->aligned_height = g.coded_height;
      out->frame_size = g.transfer_bytes();
      return 0;
   }
   case TG_NVDEC_ESCAPE_DECODE: {
      const auto &g = state.geometry;
      const UINT frame_bytes = g.transfer_bytes();
      auto *req = static_cast<tg_nvdec_decode_request *>(payload);
      CHECK(h->session == 31 && req->pic.curr_slot == state.expected_slot && req->slice_count == state.slices);
      CHECK(req->pic.dpb_count == (state.expected_ref < 0 ? 0 : 1));
      if (state.expected_ref >= 0)
         CHECK(req->pic.dpb[0].slot == (unsigned)state.expected_ref && req->pic.dpb[0].is_long_term);
      CHECK(req->pic.scaling4x4[0][0] == 16 && req->output_size == frame_bytes);
      CHECK(h->input_bytes == sizeof(*req) + req->bitstream_size + (req->slice_count + 1) * sizeof(uint32_t) &&
            h->output_bytes == sizeof(tg_nvdec_decode_result) + frame_bytes);
      state.packet = h;
      state.request.assign((const uint8_t *)payload, (const uint8_t *)payload + h->input_bytes);
      ++state.decodes;
      if (state.delivery_error) return state.delivery_error;
      auto *out = static_cast<tg_nvdec_decode_result *>(payload);
      if (state.decode_error) { // a message, which nothing ends, and no picture
         std::memset(payload, 0, h->output_bytes);
         out->version = 1; h->result = out->result = state.decode_error;
         std::memset(out->error, 'x', sizeof(out->error)); return 0;
      }
      CHECK(req->pic.width == g.width && req->pic.height == g.sample_height &&
            req->pic.coded_width == g.width && req->pic.coded_height == g.coded_height);
      *out = {}; out->version = 1; out->width = g.width; out->height = g.sample_height;
      out->pitch = g.kmd_pitch; out->aligned_height = g.coded_height;
      out->frame_size = frame_bytes; out->bytes_written = frame_bytes - state.short_output;
      out->expected_syncpoint = out->observed_syncpoint = 40;
      out->mbs_correctly_decoded = (g.width / 16) * (g.coded_height / 16);
      auto *pixels = reinterpret_cast<uint8_t *>(out + 1);
      std::memset(pixels, 0xcd, frame_bytes);
      for (UINT row = 0; row < g.coded_height * 3 / 2; ++row)
         std::memset(pixels + row * g.kmd_pitch, row < g.coded_height ? 0x3d : 0x78, g.width);
      return 0;
   }
   case TG_NVDEC_ESCAPE_CLOSE:
      h->result = state.close_error;
      if (!h->result) h->session = 0;
      return 0;
   default: CHECK(false); return -1;
   }
}

namespace {
void init(Device &dev, Adapter &adapter)
{
   state = {};
   adapter.videoEnabled = true; adapter.videoFirmware.resize(128000);
   adapter.info.version = TG_GPU_ADAPTER_ABI; adapter.info.size = sizeof(adapter.info);
   adapter.info.flags = TG_GPU_ADAPTER_LUID_VALID | TG_GPU_ADAPTER_NATIVE_SUBMIT;
   adapter.info.luid_low = 0x1234;
   adapter.vk.caps.memory.memoryTypeCount = 1;
   adapter.vk.caps.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   dev.adapter = &adapter; dev.caps = &adapter.vk.caps;
   dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
   dev.vkdev = (VkDevice)(uintptr_t)1;
   dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { state.error = hr; ++state.notifications; };
   dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *i, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
      *out = handle<VkBuffer>(new Buffer{i->size}); ++state.buffers; return VK_SUCCESS;
   };
   dev.vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer b, VkMemoryRequirements *out) VKAPI_CALL {
      *out = {object<Buffer>(b)->size, 256, 1};
   };
   dev.vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
      auto *m = new Memory; m->bytes.resize(i->allocationSize, 0xa5);
      *out = handle<VkDeviceMemory>(m); ++state.memories; return VK_SUCCESS;
   };
   dev.vk.BindBufferMemory = [](VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) VKAPI_CALL { return VK_SUCCESS; };
   dev.vk.MapMemory = [](VkDevice, VkDeviceMemory m, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **out) VKAPI_CALL {
      *out = object<Memory>(m)->bytes.data(); return VK_SUCCESS;
   };
   dev.vk.UnmapMemory = [](VkDevice, VkDeviceMemory) VKAPI_CALL { CHECK(false); };
   dev.vk.DestroyBuffer = [](VkDevice, VkBuffer b, const VkAllocationCallbacks *) VKAPI_CALL {
      delete object<Buffer>(b); --state.buffers;
   };
   dev.vk.FreeMemory = [](VkDevice, VkDeviceMemory m, const VkAllocationCallbacks *) VKAPI_CALL {
      delete object<Memory>(m); --state.memories;
   };
}

D3D11_1DDIARG_CREATEVIDEODECODER decoder_args(Device &dev, D3D11_1DDI_VIDEODEVICEFUNCS &video)
{
   D3D11_1DDIARG_CREATEVIDEODECODER a = {};
   a.Desc = {h264, state.geometry.width, state.geometry.sample_height, DXGI_FORMAT_NV12};
   UINT count = 0; video.pfnGetVideoDecoderConfigCount({&dev}, &a.Desc, &count); CHECK(count == 1);
   video.pfnGetVideoDecoderConfig({&dev}, &a.Desc, 0, &a.Config);
   CHECK(a.Config.ConfigBitstreamRaw == 2 && a.Config.ConfigMinRenderTargetBuffCount == 17);
   return a;
}

void retained_cleanup()
{
   Device dev; Adapter adapter; init(dev, adapter);
   D3D11_1DDI_VIDEODEVICEFUNCS video; video_fill_table(&video);
   auto args = decoder_args(dev, video);
   std::vector<uint8_t> storage(video.pfnCalcPrivateVideoDecoderSize({&dev}, &args), 0xcc);
   state.load_error = (LONG)0xc00000b5u; state.close_error = state.destroy_error = (LONG)0xc000009eu;
   CHECK(FAILED(video.pfnCreateVideoDecoder({&dev}, &args, {storage.data()}, {})));
   CHECK(storage[0] == 0xcc && dev.videoSessions && state.destroys == 1 && !state.closes);
   CHECK(!video_device_destroy(&dev) && dev.videoSessions && state.destroys == 2 && !state.closes);
   state.close_error = state.destroy_error = 0;
   CHECK(video_device_destroy(&dev) && !dev.videoSessions && state.closes == 1);
   CHECK(!state.notifications);
}

void processor_enumeration()
{
   Device dev; Adapter adapter; init(dev, adapter);
   D3D11_1DDI_VIDEODEVICEFUNCS video; video_fill_table(&video);
   D3D11_1DDIARG_CREATEVIDEOPROCESSORENUM args = {};
   args.Desc.InputWidth = args.Desc.OutputWidth = 720;
   args.Desc.InputHeight = args.Desc.OutputHeight = 480;
   CHECK(video.pfnCalcPrivateVideoProcessorEnumSize && video.pfnCreateVideoProcessorEnum &&
         video.pfnGetVideoProcessorCaps && video.pfnCheckVideoProcessorFormat && video.pfnDestroyVideoProcessorEnum);
   CHECK(video.pfnCalcPrivateVideoProcessorEnumSize({&dev}, &args) == 0);
   CHECK(video.pfnCreateVideoProcessorEnum({&dev}, &args, {}, {}) == S_OK);
   D3D11_1DDI_VIDEO_PROCESSOR_CAPS caps, empty = {};
   std::memset(&caps, 0xff, sizeof(caps));
   video.pfnGetVideoProcessorCaps({&dev}, {}, &caps);
   CHECK(!std::memcmp(&caps, &empty, sizeof(caps)));
   UINT format = ~0u;
   video.pfnCheckVideoProcessorFormat({&dev}, {}, DXGI_FORMAT_NV12, &format);
   CHECK(!format && !video.pfnVideoProcessorBlt && !video.pfnVideoProcessorSetStreamRotation);
   video.pfnDestroyVideoProcessorEnum({&dev}, {});
   CHECK(!state.opens && !state.devices && !state.notifications);
}

void create_input(Device &dev, D3D11_1DDI_DEVICEFUNCS &ddi, const D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO &info,
                  D3D10DDI_HRESOURCE h)
{
   D3D10DDI_MIPINFO mip = {};
   mip.TexelWidth = mip.PhysicalWidth = info.Size;
   mip.TexelHeight = mip.PhysicalHeight = mip.TexelDepth = mip.PhysicalDepth = 1;
   D3D11DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
   desc.Usage = info.Usage; desc.MapFlags = D3D10_DDI_CPU_ACCESS_WRITE;
   desc.BindFlags = D3D11_DDI_BIND_DECODER; desc.DecoderBufferType = info.Type;
   desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   ddi.pfnCreateResource({&dev}, &desc, h, {(HANDLE)2});
}

void decoder_input_buffers()
{
   Device dev; Adapter adapter; init(dev, adapter);
   dev.vk.UnmapMemory = [](VkDevice, VkDeviceMemory) VKAPI_CALL {};
   D3D11_1DDI_VIDEODEVICEFUNCS video; video_fill_table(&video);
   D3D11_1DDI_DEVICEFUNCS ddi; device_fill_table11(&ddi);
   const auto decoder = decoder_args(dev, video);
   for (UINT i = 0; i < 4; ++i) {
      D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO info = {};
      video.pfnGetVideoDecoderBufferInfo({&dev}, &decoder.Desc, i, &info);
      alignas(Resource) uint8_t storage[sizeof(Resource)];
      D3D10DDI_HRESOURCE h = {storage};
      create_input(dev, ddi, info, h);
      CHECK(!state.notifications);
      /* The driver reads what the application puts in there, the GPU does
       * not: memory of the process, which stays where it is. */
      const Slice slice = reinterpret_cast<Resource *>(storage)->slice;
      CHECK(slice.chunk->kind == ChunkKind::Process && !slice.chunk->buffer && slice.size == info.Size && dev.chunks.size() == 1);
      for (UINT frame = 0; frame < 3; ++frame) {
         D3D10DDI_MAPPED_SUBRESOURCE mapped = {};
         ddi.pfnDynamicResourceMapDiscard({&dev}, h, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &mapped);
         CHECK(!state.notifications && mapped.pData == slice.cpu() && mapped.RowPitch == info.Size);
         std::memset(mapped.pData, 0x19 + frame, info.Size);
         ddi.pfnDynamicResourceUnmap({&dev}, h, 0);
      }
      /* No runtime copies from it or to it, for which Vulkan had no buffer. */
      Chunk chunk; chunk.buffer = (VkBuffer)(uintptr_t)1; chunk.cpu = storage;
      Resource other; other.dev = &dev; other.kind = ResKind::Buffer; other.size = info.Size;
      other.slice = {&chunk, 0, info.Size};
      ddi.pfnResourceCopy({&dev}, {&other}, h);
      CHECK(state.notifications == 1 && state.error == E_INVALIDARG);
      ddi.pfnResourceCopyRegion({&dev}, h, 0, 0, 0, 0, {&other}, 0, nullptr, 0);
      CHECK(state.notifications == 2); state.notifications = 0; dev.lost = S_OK;
      CHECK(static_cast<uint8_t *>(slice.cpu())[info.Size - 1] == 0x1b);
      ddi.pfnDestroyResource({&dev}, h);
      CHECK(!state.notifications && dev.chunks.empty());
   }
   CHECK(!state.buffers && !state.memories);
   upload_destroy(&dev);
}

/* True once the memory is back at the system. */
bool given_back(const void *memory)
{
   MEMORY_BASIC_INFORMATION info = {};
   CHECK(VirtualQuery(memory, &info, sizeof(info)));
   return info.State == MEM_FREE;
}

/* What a program does which reads its video back: a copy from the decoder's
 * texture to a staging texture, which it maps. Neither has anything of Vulkan,
 * so both are memory which the CPU reads through its cache. */
void nv12_readback()
{
   Device dev; Adapter adapter; init(dev, adapter);
   D3D10DDI_DEVICEFUNCS functions = {}; device_fill_table(&functions); resource_fill_table(&functions);
   constexpr UINT width = 1920, height = 1088, pitch = 2048, layers = 3;
   D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = mip.PhysicalWidth = width;
   mip.TexelHeight = mip.PhysicalHeight = height; mip.TexelDepth = mip.PhysicalDepth = 1;
   std::vector<uint8_t> source(layers * pitch * height * 3 / 2);
   for (size_t i = 0; i < source.size(); ++i) source[i] = uint8_t(i * 31 + i / pitch * 7 + 1);
   const auto texel = [&](UINT layer, UINT row, UINT x) { return source[(size_t(layer) * height * 3 / 2 + row) * pitch + x]; };
   D3D10_DDIARG_SUBRESOURCE_UP initial[layers];
   for (UINT i = 0; i < layers; ++i) initial[i] = {source.data() + size_t(i) * pitch * height * 3 / 2, pitch, 0};
   D3D10DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   desc.Format = DXGI_FORMAT_NV12; desc.MipLevels = desc.SampleDesc.Count = 1;
   alignas(Resource) uint8_t storage[2][sizeof(Resource)];
   auto *decoded = reinterpret_cast<Resource *>(storage[0]), *staging = reinterpret_cast<Resource *>(storage[1]);
   desc.Usage = D3D10_DDI_USAGE_DEFAULT; desc.BindFlags = D3D11_DDI_BIND_DECODER;
   desc.ArraySize = layers; desc.pInitialDataUP = initial;
   functions.pfnCreateResource({&dev}, &desc, {decoded}, {(HANDLE)1});
   desc.Usage = D3D10_DDI_USAGE_STAGING; desc.BindFlags = 0; desc.MapFlags = D3D10_DDI_CPU_ACCESS_READ;
   desc.ArraySize = 1; desc.pInitialDataUP = nullptr;
   functions.pfnCreateResource({&dev}, &desc, {staging}, {(HANDLE)2});
   CHECK(!state.notifications && !state.buffers && !state.memories && dev.chunks.size() == 2);
   for (const auto *res : {decoded, staging}) {
      const Chunk *chunk = res->slice.chunk;
      CHECK(res->kind == ResKind::Staging && chunk->kind == ChunkKind::Process && chunk->live == 1);
      CHECK(!chunk->buffer && !chunk->memory && !chunk->runtime && !res->slice.offset && res->slice.size == res->size);
      CHECK(!(uintptr_t(res->slice.cpu()) & 4095));
   }
   auto map = [&] {
      D3D10DDI_MAPPED_SUBRESOURCE mapped = {};
      functions.pfnStagingResourceMap({&dev}, {staging}, 0, D3D10_DDI_MAP_READ, 0, &mapped);
      CHECK(!state.notifications && mapped.pData == staging->slice.cpu() && mapped.RowPitch == width);
      return static_cast<const uint8_t *>(mapped.pData);
   };
   const uint8_t *pixels = map();
   for (size_t i = 0; i < staging->size; ++i) CHECK(!pixels[i]);
   functions.pfnStagingResourceUnmap({&dev}, {staging}, 0);
   for (UINT layer = 0; layer < layers; ++layer) {
      const UINT rows = layer ? 1080 : height; // the picture, or all of it
      const D3D10_DDI_BOX box = {0, 0, 0, width, LONG(rows), 1};
      functions.pfnResourceCopyRegion({&dev}, {staging}, 0, 0, 0, 0, {decoded}, layer, &box);
      CHECK(map() == pixels);
      for (UINT row = 0; row < height; ++row) for (UINT x = 0; x < width; x += 13)
         CHECK(pixels[size_t(row) * width + x] == texel(row < rows ? layer : 0, row, x));
      for (UINT row = 0; row < height / 2; ++row) for (UINT x = 0; x < width; x += 13)
         CHECK(pixels[size_t(height + row) * width + x] == texel(row < rows / 2 ? layer : 0, height + row, x));
      functions.pfnStagingResourceUnmap({&dev}, {staging}, 0);
   }
   /* Whatever else a caller copies must not get to Vulkan without a buffer. */
   Resource image; image.dev = &dev; image.kind = ResKind::Image; image.dim = D3D10DDIRESOURCE_TEXTURE2D;
   image.format = DXGI_FORMAT_R8_UNORM; image.width = width; image.height = height;
   functions.pfnResourceCopyRegion({&dev}, {&image}, 0, 0, 0, 0, {decoded}, 0, nullptr);
   CHECK(state.notifications == 1); dev.lost = S_OK;
   functions.pfnResourceCopyRegion({&dev}, {staging}, 0, 0, 0, 0, {&image}, 0, nullptr);
   CHECK(state.notifications == 2 && pixels[0] == texel(2, 0, 0)); dev.lost = S_OK;
   /* It is given back at once, and no idle storage of Vulkan is made of it. */
   upload_trim(&dev);
   CHECK(dev.chunks.size() == 2 && pixels[0] == texel(2, 0, 0) && !given_back(pixels));
   functions.pfnDestroyResource({&dev}, {staging});
   CHECK(given_back(pixels) && dev.chunks.size() == 1 && dev.chunks[0] == decoded->slice.chunk);
   pixels = decoded->slice.cpu();
   functions.pfnDestroyResource({&dev}, {decoded});
   CHECK(given_back(pixels) && dev.chunks.empty() && !dev.idleChunks && !dev.idleDedicatedBytes);
   /* One which is still there ends with the device. */
   functions.pfnCreateResource({&dev}, &desc, {staging}, {(HANDLE)3});
   pixels = staging->slice.cpu();
   upload_destroy(&dev);
   CHECK(given_back(pixels) && dev.chunks.empty() && !state.buffers && !state.memories && state.notifications == 2);
}

void nv12_copy_planes()
{
   Device dev; Adapter adapter; init(dev, adapter);
   D3D10DDI_DEVICEFUNCS functions = {}; resource_fill_table(&functions);
   std::vector<uint8_t> source(352), target(352, 0xa5);
   for (size_t i=0;i<source.size();++i) source[i] = (i*37+i/13)&255;
   Chunk a, b; a.cpu=source.data(); b.cpu=target.data();
   Resource src, dst;
   for (Resource *r : {&src,&dst}) {
      r->dev=&dev; r->kind=ResKind::Staging; r->dim=D3D10DDIRESOURCE_TEXTURE2D;
      r->format=DXGI_FORMAT_NV12; r->width=r->height=8; r->arraySize=2;
      r->layout={{16,12,144,8,8,1},{176,12,144,8,8,1}};
      r->maps.resize(2); r->size=352;
   }
   src.slice={&a,0,352}; dst.slice={&b,0,352};
   auto expected=target;
   D3D10_DDI_BOX box={2,2,0,6,6,1};
   for (UINT y=0;y<4;++y) for (UINT x=0;x<4;++x)
      expected[16+y*12+4+x]=source[176+(2+y)*12+2+x];
   for (UINT y=0;y<2;++y) for (UINT x=0;x<4;++x)
      expected[16+(8+y)*12+4+x]=source[176+(9+y)*12+2+x];
   functions.pfnResourceCopyRegion({&dev},{&dst},0,4,0,0,{&src},1,&box);
   CHECK(target==expected && !state.notifications);
   const auto before=target;
   box={0,0,0,4,4,1};
   for (UINT y=0;y<4;++y) for (UINT x=0;x<4;++x)
      expected[16+(2+y)*12+2+x]=before[16+y*12+x];
   for (UINT y=0;y<2;++y) for (UINT x=0;x<4;++x)
      expected[16+(9+y)*12+2+x]=before[16+(8+y)*12+x];
   functions.pfnResourceCopyRegion({&dev},{&dst},0,2,2,0,{&dst},0,&box);
   CHECK(target==expected && !state.notifications);
   uint8_t upload[36]; for (UINT i=0;i<36;++i) upload[i]=(uint8_t)(i+0x30);
   box={2,2,0,6,6,1};
   for (UINT y=0;y<4;++y) for (UINT x=0;x<4;++x)
      expected[16+(2+y)*12+2+x]=upload[y*6+x];
   for (UINT y=0;y<2;++y) for (UINT x=0;x<4;++x)
      expected[16+(9+y)*12+2+x]=upload[24+y*6+x];
   functions.pfnResourceUpdateSubresourceUP({&dev},{&dst},0,&box,upload,6,36);
   CHECK(target==expected && !state.notifications);
   box.left=1;box.right=5;
   functions.pfnResourceCopyRegion({&dev},{&dst},0,0,0,0,{&src},0,&box);
   CHECK(state.notifications==1 && target==expected);
   dev.lost=S_OK; a.videoWrites=1;
   functions.pfnResourceCopyRegion({&dev},{&dst},0,0,0,0,{&src},0,nullptr);
   CHECK(state.notifications==2 && target==expected);
}

void nv12_clear_output_view()
{
   Device dev; Adapter adapter; init(dev, adapter);
   D3D11_1DDI_VIDEODEVICEFUNCS video; video_fill_table(&video);
   D3D11_1DDI_DEVICEFUNCS ddi; device_fill_table11(&ddi);
   std::vector<uint8_t> bytes(328, 0xa5), expected = bytes;
   Chunk chunk; chunk.cpu = bytes.data(); chunk.size = bytes.size();
   Resource res; res.dev = &dev; res.kind = ResKind::Staging; res.bind = D3D11_DDI_BIND_DECODER;
   res.format = DXGI_FORMAT_NV12; res.width = res.height = 8; res.arraySize = 2;
   res.slice = {&chunk, 8, 312}; res.layout = {{0,12,144,8,8,1}, {160,12,144,8,8,1}};
   res.maps.resize(2);
   D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW desc = {{&res}, h264, 0, 1, 1};
   std::vector<uint8_t> storage(video.pfnCalcPrivateVideoDecoderOutputViewSize({&dev}, &desc));
   D3D11_1DDI_HVIDEODECODEROUTPUTVIEW view = {storage.data()};
   CHECK(video.pfnCreateVideoDecoderOutputView({&dev}, &desc, view, {}) == S_OK);
   auto clear = [&](const float color[4], const RECT *rects, UINT count) {
      ddi.pfnClearView({&dev}, D3D11_1DDI_HT_VIDEODECODEROUTPUTVIEW, view.pDrvPrivate, color, rects, count);
   };
   const float full[4] = {16.9f, 128, 128, 0};
   clear(full, nullptr, 0);
   const size_t plane = 8 + 160;
   for (unsigned y = 0; y < 12; ++y)
      std::memset(expected.data() + plane + y*12, y < 8 ? 16 : 128, 8);
   CHECK(!state.notifications && bytes == expected);
   const float color[4] = {std::numeric_limits<float>::quiet_NaN(), 240.75f,
                           std::numeric_limits<float>::infinity(), 0};
   const RECT rects[] = {{-2,2,4,6},{4,0,4,8}};
   clear(color, rects, 2);
   for (unsigned y = 2; y < 6; ++y) std::memset(expected.data() + plane + y*12, 0, 4);
   for (unsigned y = 9; y < 11; ++y) {
      uint8_t *uv = expected.data() + plane + y*12;
      uv[0] = uv[2] = 240; uv[1] = uv[3] = 255;
   }
   CHECK(!state.notifications && bytes == expected);
   const RECT invalid[] = {{0,0,8,8},{1,0,6,2}};
   clear(full, invalid, 2);
   CHECK(state.notifications == 1 && bytes == expected);
   dev.lost = S_OK; chunk.videoWrites = 1;
   clear(full, nullptr, 0);
   CHECK(state.notifications == 2 && bytes == expected);
   video.pfnDestroyVideoDecoderOutputView({&dev}, view);
}

void decode_frame(unsigned fault, bool release_target_early, Geometry geometry = hd720,
                  UINT array_size = 3)
{
   Device dev; Adapter adapter; init(dev, adapter);
   state.geometry = geometry;
   const UINT output_slice = array_size - 1;
   state.expected_slot = output_slice < TG_NVDEC_MAX_SURFACES ? output_slice : 0;
   const UINT frame_bytes = geometry.texture_bytes();
   D3D11_1DDI_VIDEODEVICEFUNCS video; video_fill_table(&video);
   auto args = decoder_args(dev, video);
   std::vector<uint8_t> storage(video.pfnCalcPrivateVideoDecoderSize({&dev}, &args));
   D3D11_1DDI_HDECODE decode = {storage.data()};
   CHECK(video.pfnCreateVideoDecoder({&dev}, &args, decode, {}) == S_OK);
   CHECK(dev.videoSessions && state.opens == 1 && state.devices == 1);
   for (UINT i = 0; i < 4; ++i) {
      D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO info = {};
      video.pfnGetVideoDecoderBufferInfo({&dev}, &args.Desc, i, &info);
      CHECK(info.Size && info.Usage == D3D10_DDI_USAGE_DYNAMIC);
      if (i == 0) CHECK(info.Type == D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS &&
                        info.Size == sizeof(tgd3d_dxva_pic_h264_buffer));
   }
   D3D11_1DDI_DEVICEFUNCS functions = {}; device_fill_table11(&functions);
   D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = mip.PhysicalWidth = geometry.width;
   mip.TexelHeight = mip.PhysicalHeight = geometry.texture_height; mip.TexelDepth = mip.PhysicalDepth = 1;
   D3D11DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   desc.Usage = D3D10_DDI_USAGE_DEFAULT; desc.BindFlags = D3D11_DDI_BIND_DECODER;
   desc.Format = DXGI_FORMAT_NV12; desc.SampleDesc.Count = 1; desc.MipLevels = 1; desc.ArraySize = array_size;
   auto *res = static_cast<Resource *>(::operator new(sizeof(Resource)));
   functions.pfnCreateResource({&dev}, &desc, {res}, {(HANDLE)1});
   CHECK(!state.notifications && res->kind == ResKind::Staging && res->layout.size() == array_size);
   CHECK(res->slice.chunk->kind == ChunkKind::Process && !state.buffers && !state.memories);
   std::memset(res->slice.cpu(), 0xa5, res->size);
   CHECK(res->size == array_size * frame_bytes && res->layout[output_slice].offset == output_slice * frame_bytes);
   D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW v = {{res}, h264, 0, output_slice, 1};
   std::vector<uint8_t> view_storage(video.pfnCalcPrivateVideoDecoderOutputViewSize({&dev}, &v));
   D3D11_1DDI_HVIDEODECODEROUTPUTVIEW view = {view_storage.data()};
   CHECK(video.pfnCreateVideoDecoderOutputView({&dev}, &v, view, {}) == S_OK);
   D3D11_1DDIARG_VIDEODECODERBEGINFRAME begin = {}; begin.hOutputView = view;
   CHECK(video.pfnVideoDecoderBeginFrame({&dev}, decode, &begin) == S_OK);
   CHECK(res->slice.chunk->live == 2 && res->slice.chunk->videoWrites == 1);
   CHECK(video.pfnVideoDecoderBeginFrame({&dev}, decode, &begin) == E_INVALIDARG);
   slice_unmap(&dev, res->slice); CHECK(res->slice.cpu());
   const Slice output = res->slice; slice_hold(output); // for the checks at the end
   tgd3d_dxva_pic_h264_buffer picture_buffer = {};
   auto &pic = picture_buffer.picture;
   pic.wFrameWidthInMbsMinus1 = geometry.width / 16 - 1;
   pic.wFrameHeightInMbsMinus1 = geometry.coded_height / 16 - 1;
   pic.ContinuationFlag = 1;
   pic.CurrPic.bPicEntry = (uint8_t)output_slice; pic.wBitFields = 0x1050;
   std::memset(pic.RefFrameList, 0xff, sizeof(pic.RefFrameList));
   tgd3d_dxva_qmatrix_h264 matrix; std::memset(&matrix, 16, sizeof(matrix));
   const uint8_t stream[] = {0,0,1,0x65,0xaa};
   tgd3d_dxva_slice_h264_short slice = {0, sizeof(stream), 0};
   Resource buffers[4]; Chunk chunks[4];
   const void *data[] = {&picture_buffer,&matrix,&slice,stream};
   UINT lengths[] = {sizeof(picture_buffer),sizeof(matrix),sizeof(slice),sizeof(stream)};
   const D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE types[] = {
      D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS,
      D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX,
      D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL,D3D11_1DDI_VIDEO_DECODER_BUFFER_BITSTREAM};
   D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC input[4] = {};
   for (UINT i=0;i<4;++i) {
      chunks[i].cpu = (uint8_t *)data[i]; chunks[i].size = lengths[i];
      buffers[i].dev = &dev; buffers[i].size = lengths[i]; buffers[i].slice = {&chunks[i],0,lengths[i]};
      buffers[i].bind = D3D11_DDI_BIND_DECODER;
      input[i].hResource = {&buffers[i]}; input[i].BufferType = types[i]; input[i].DataSize = lengths[i];
   }
   if (fault == 1) input[2].DataSize--;
   if (fault == 4) input[0].DataSize = sizeof(pic) - 1;
   if (!fault && release_target_early) input[0].DataSize = sizeof(pic);
   HRESULT submitted = video.pfnVideoDecoderSubmitBuffers({&dev}, decode, 4, input);
   CHECK((fault == 1 || fault == 4) == FAILED(submitted));
   if (fault == 2) { // a later invalid submission poisons already-complete inputs
      CHECK(FAILED(video.pfnVideoDecoderSubmitBuffers({&dev}, decode, 1, input)));
   }
   state.short_output = fault == 3;
   if (release_target_early) {
      video.pfnDestroyVideoDecoderOutputView({&dev}, view); std::memset(view_storage.data(), 0xdd, view_storage.size());
      functions.pfnDestroyResource({&dev}, {res}); std::memset(static_cast<void *>(res), 0xdd, sizeof(*res)); ::operator delete(res);
      CHECK(output.chunk->live == 2 && output.chunk->videoWrites == 1); // The decoder still writes there.
   }
   video.pfnVideoDecoderEndFrame({&dev}, decode);
   CHECK(state.decodes == (fault == 0 || fault == 3 ? 1u : 0u));
   CHECK(state.notifications == (fault ? 1u : 0u));
   UINT first_written = output_slice;
   if (array_size == 20 && !release_target_early && !fault) {
      auto next_frame = [&](UINT index, int ref, bool reference_picture) {
         video.pfnDestroyVideoDecoderOutputView({&dev}, view);
         v.FirstArraySlice = index;
         CHECK(video.pfnCreateVideoDecoderOutputView({&dev}, &v, view, {}) == S_OK);
         pic.CurrPic.bPicEntry = index;
         pic.RefPicFlag = reference_picture;
         pic.num_ref_frames = ref < 0 ? 0 : 1;
         pic.UsedForReferenceFlags = ref < 0 ? 0 : 3;
         pic.RefFrameList[0].bPicEntry = ref < 0 ? 0xff : (0x80 | ref);
         CHECK(video.pfnVideoDecoderBeginFrame({&dev}, decode, &begin) == S_OK);
         CHECK(video.pfnVideoDecoderSubmitBuffers({&dev}, decode, 4, input) == S_OK);
         video.pfnVideoDecoderEndFrame({&dev}, decode);
      };
      /* Public 19 lives in hardware slot 0. Public 18 gets slot 1 and
       * is displayed, but is not retained as a reference picture. */
      state.expected_slot = 1;
      state.expected_ref = 0;
      next_frame(18, 19, false);
      CHECK(state.decodes == 2 && !state.notifications);
      first_written = 18;
      next_frame(17, 18, true);
      CHECK(state.decodes == 2 && state.notifications == 1);
      next_frame(19, 18, true); // invalid reference rejects overwrite before submission
      CHECK(state.decodes == 2 && state.notifications == 2);
      next_frame(17, 19, true);
      CHECK(state.decodes == 2 && state.notifications == 3);
      /* A failed overwrite must also invalidate the old reference. */
      state.expected_slot = 0;
      state.expected_ref = -1;
      next_frame(19, -1, true);
      CHECK(state.decodes == 3 && state.notifications == 3);
      state.short_output = true;
      next_frame(19, -1, true);
      CHECK(state.decodes == 4 && state.notifications == 4);
      next_frame(17, 19, true);
      CHECK(state.decodes == 4 && state.notifications == 5);
   }
   if (!release_target_early) {
      CHECK(!res->slice.chunk->videoWrites && res->slice.chunk->live == 2);
      video.pfnDestroyVideoDecoderOutputView({&dev}, view);
      functions.pfnDestroyResource({&dev}, {res}); ::operator delete(res);
   }
   CHECK(dev.chunks.size() == 1 && output.chunk->live == 1 && !output.chunk->videoWrites && !output.chunk->retiring);
   CHECK(!output.offset && output.size == array_size * frame_bytes);
   const uint8_t *pixels = output.cpu();
   for (size_t i=0;i<output.size;++i) {
      uint8_t expected = 0xa5;
      if (!fault && i >= first_written*frame_bytes)
         expected = i % frame_bytes < geometry.width * geometry.texture_height ? 0x3d : 0x78;
      CHECK(pixels[i] == expected);
   }
   slice_release(&dev, output, 0);
   CHECK(given_back(pixels) && dev.chunks.empty() && !state.buffers && !state.memories);
   video.pfnDestroyVideoDecoder({&dev}, decode);
   CHECK(!dev.videoSessions && state.destroys == 1 && state.closes == 1);
}

/* A view obtained before Offer must obey the state of its resource. Neither
 * the input nor the output has a runtime allocation to pass to the OS. */
void offered_video(Device &dev, D3D11_1DDI_VIDEODEVICEFUNCS &video, D3D11_1DDI_HDECODE decode,
                   D3D11_1DDIARG_VIDEODECODERBEGINFRAME &begin, Resource *output,
                   D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC &input)
{
   DXGI1_4_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_presentation14(&dxgi);
   dev.kt.pfnOfferAllocationsCb = [](HANDLE, const D3DDDICB_OFFERALLOCATIONS *) APIENTRY -> HRESULT {
      CHECK(false); return E_FAIL;
   };
   auto *buffer = R(input.hResource);
   DXGI_DDI_HRESOURCE handles[] = {(DXGI_DDI_HRESOURCE)output, (DXGI_DDI_HRESOURCE)buffer};
   DXGI_DDI_ARG_OFFERRESOURCES offer = {(DXGI_DDI_HDEVICE)&dev, handles, 2, D3DDDI_OFFER_PRIORITY_NORMAL};
   CHECK(dxgi.pfnOfferResources(&offer) == S_OK && resource_is_offered(output) && resource_is_offered(buffer));
   CHECK(video.pfnVideoDecoderBeginFrame({&dev}, decode, &begin) == DXGI_ERROR_INVALID_CALL);
   CHECK(output->slice.chunk->live == 1 && !output->slice.chunk->videoWrites);
   const FLOAT black[] = {16, 128, 128, 0};
   const auto clear = [&] { return video_clear_output_view(&dev, begin.hOutputView.pDrvPrivate, black, nullptr, 0); };
   CHECK(clear() == DXGI_ERROR_INVALID_CALL);
   const auto *pixels = output->slice.cpu();
   CHECK(std::all_of(pixels, pixels + output->size, [](uint8_t x) { return x == 0xa5; }));

   BOOL discarded = TRUE;
   DXGI_DDI_ARG_RECLAIMRESOURCES reclaim = {(DXGI_DDI_HDEVICE)&dev, handles, &discarded, 1};
   CHECK(dxgi.pfnReclaimResources(&reclaim) == S_OK && !discarded && !resource_is_offered(output));
   CHECK(clear() == S_OK && pixels[0] == 16 && pixels[output->size - 1] == 128);
   CHECK(video.pfnVideoDecoderBeginFrame({&dev}, decode, &begin) == S_OK);
   CHECK(resource_is_offered(buffer));
   CHECK(video.pfnVideoDecoderSubmitBuffers({&dev}, decode, 1, &input) == DXGI_ERROR_INVALID_CALL);
   const unsigned errors = state.notifications;
   video.pfnVideoDecoderEndFrame({&dev}, decode);
   CHECK(state.notifications == errors + 1 && state.error == DXGI_ERROR_INVALID_CALL && !state.decodes);
   CHECK(!output->slice.chunk->videoWrites && pixels[0] == 16 && pixels[output->size - 1] == 128);
   reclaim.pResources = handles + 1;
   discarded = TRUE;
   CHECK(dxgi.pfnReclaimResources(&reclaim) == S_OK && !discarded && !resource_is_offered(buffer));
   // The caller will decode from these exact bytes without mapping the input again.
}

/* What one decoder exchanges with the kernel driver for its frames. Each
 * request is exact, whatever the frame before left in the packet; a frame
 * which does not get there or fails there changes no pixel and harms none of
 * the next; and after the first one no memory is taken from the system. */
void decode_packets()
{
   struct Part { size_t code; std::vector<uint8_t> bytes; }; // a slice behind a start code of 0, 3 or 4 bytes
   const std::vector<Part> few = {{3, {0x65, 0xaa, 1, 2}}, {4, {0x41}}, {0, {0x41, 0, 0, 3, 7}}};
   std::vector<Part> most(TG_NVDEC_MAX_SLICES); // the longest request: slices without start codes get them
   size_t left = 2u << 20;
   for (size_t i = most.size(); i--; left -= most[i].bytes.size()) {
      most[i].bytes.resize(i ? 1 + i * 37 % 8191 : left);
      for (size_t k = 0; k < most[i].bytes.size(); ++k) most[i].bytes[k] = uint8_t(0x41 + i * 5 + k * 3);
   }
   Device dev; Adapter adapter; init(dev, adapter);
   dev.nvk = true;
   state.expected_slot = 0; state.request.reserve(4u << 20);
   D3D11_1DDI_VIDEODEVICEFUNCS video; video_fill_table(&video);
   D3D11_1DDI_DEVICEFUNCS functions = {}; device_fill_table11(&functions);
   D3D10DDI_MIPINFO mip = {}; mip.TexelWidth = mip.PhysicalWidth = hd720.width;
   mip.TexelHeight = mip.PhysicalHeight = hd720.texture_height; mip.TexelDepth = mip.PhysicalDepth = 1;
   D3D11DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   desc.Usage = D3D10_DDI_USAGE_DEFAULT; desc.BindFlags = D3D11_DDI_BIND_DECODER;
   desc.Format = DXGI_FORMAT_NV12; desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
   alignas(Resource) uint8_t target[sizeof(Resource)]; auto *res = reinterpret_cast<Resource *>(target);
   functions.pfnCreateResource({&dev}, &desc, {res}, {(HANDLE)1});
   const D3D11_1DDIARG_CREATEVIDEODECODEROUTPUTVIEW v = {{res}, h264, 0, 0, 1};
   std::vector<uint8_t> view_storage(video.pfnCalcPrivateVideoDecoderOutputViewSize({&dev}, &v));
   D3D11_1DDIARG_VIDEODECODERBEGINFRAME begin = {}; begin.hOutputView = {view_storage.data()};
   CHECK(video.pfnCreateVideoDecoderOutputView({&dev}, &v, begin.hOutputView, {}) == S_OK);
   const auto args = decoder_args(dev, video);
   std::vector<uint8_t> storage(video.pfnCalcPrivateVideoDecoderSize({&dev}, &args));
   const D3D11_1DDI_HDECODE decode = {storage.data()};
   D3D11_1DDI_VIDEO_DECODER_BUFFER_INFO info = {};
   video.pfnGetVideoDecoderBufferInfo({&dev}, &args.Desc, 3, &info);
   alignas(Resource) uint8_t input_storage[sizeof(Resource)];
   D3D10DDI_HRESOURCE bitstream = {input_storage};
   create_input(dev, functions, info, bitstream);
   CHECK(!state.notifications && R(bitstream)->slice.chunk->kind == ChunkKind::Process);
   const long live = program_live_allocations();
   CHECK(video.pfnCreateVideoDecoder({&dev}, &args, decode, {}) == S_OK);

   tgd3d_dxva_pic_h264 pic = {};
   pic.wFrameWidthInMbsMinus1 = hd720.width / 16 - 1; pic.wFrameHeightInMbsMinus1 = hd720.coded_height / 16 - 1;
   pic.ContinuationFlag = 1; pic.wBitFields = 0x1050;
   std::memset(pic.RefFrameList, 0xff, sizeof(pic.RefFrameList));
   tgd3d_dxva_qmatrix_h264 matrix; std::memset(&matrix, 16, sizeof(matrix));
   /* True if the picture arrives. EndFrame may allocate so many times, with -1 as it likes. */
   const auto frame = [&](const std::vector<Part> &parts, int allocations, bool offer = false) {
      static const uint8_t code[] = {0,0,0,1}, end[] = {0,0,1,0x0b,0,0,0,0,0,0,1,0x0b,0,0,0,0};
      const auto append = [](std::vector<uint8_t> &to, const void *from, size_t bytes) {
         to.insert(to.end(), (const uint8_t *)from, (const uint8_t *)from + bytes);
      };
      std::vector<uint8_t> stream, sent; std::vector<uint32_t> offsets;
      std::vector<tgd3d_dxva_slice_h264_short> slices;
      for (const Part &p : parts) {
         slices.push_back({uint32_t(stream.size()), uint32_t(p.code + p.bytes.size()), 0});
         append(stream, code + sizeof(code) - p.code, p.code); append(stream, p.bytes.data(), p.bytes.size());
         offsets.push_back(uint32_t(sent.size()));
         append(sent, code + 1, 3); append(sent, p.bytes.data(), p.bytes.size());
      }
      append(sent, end, sizeof(end)); offsets.push_back(uint32_t(sent.size()));
      append(sent, offsets.data(), offsets.size() * sizeof(uint32_t));
      const void *data[] = {&pic, &matrix, slices.data()};
      const size_t lengths[] = {sizeof(pic), sizeof(matrix), slices.size() * sizeof(slices[0])};
      const D3D11_1DDI_VIDEO_DECODER_BUFFER_TYPE types[] = {
         D3D11_1DDI_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS, D3D11_1DDI_VIDEO_DECODER_BUFFER_INVERSE_QUANTIZATION_MATRIX,
         D3D11_1DDI_VIDEO_DECODER_BUFFER_SLICE_CONTROL};
      Resource buffers[3]; Chunk chunks[3]; D3D11_1DDI_VIDEO_DECODER_BUFFER_DESC input[4] = {};
      for (UINT i = 0; i < 3; ++i) {
         chunks[i].cpu = (uint8_t *)data[i]; chunks[i].size = lengths[i];
         buffers[i].dev = &dev; buffers[i].size = UINT(lengths[i]); buffers[i].slice = {&chunks[i], 0, lengths[i]};
         buffers[i].bind = D3D11_DDI_BIND_DECODER;
         input[i].hResource = {&buffers[i]}; input[i].BufferType = types[i]; input[i].DataSize = UINT(lengths[i]);
      }
      D3D10DDI_MAPPED_SUBRESOURCE mapped = {};
      functions.pfnDynamicResourceMapDiscard({&dev}, bitstream, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &mapped);
      CHECK(mapped.pData && stream.size() <= info.Size);
      std::memcpy(mapped.pData, stream.data(), stream.size());
      functions.pfnDynamicResourceUnmap({&dev}, bitstream, 0);
      input[3].hResource = bitstream; input[3].BufferType = info.Type; input[3].DataSize = UINT(stream.size());
      uint8_t *pixels = res->slice.cpu(); std::memset(pixels, 0xa5, res->size);
      if (offer) {
         offered_video(dev, video, decode, begin, res, input[3]);
         std::memset(pixels, 0xa5, res->size);
      }
      state.slices = unsigned(parts.size());
      const unsigned decodes = state.decodes, notifications = state.notifications;
      CHECK(video.pfnVideoDecoderBeginFrame({&dev}, decode, &begin) == S_OK);
      CHECK(video.pfnVideoDecoderSubmitBuffers({&dev}, decode, 4, input) == S_OK);
      program_fail_new_after(allocations);
      video.pfnVideoDecoderEndFrame({&dev}, decode);
      program_fail_new_after(-1);
      const bool arrived = state.notifications == notifications;
      CHECK(arrived || (state.notifications == notifications + 1 && FAILED(state.error)));
      for (size_t i = 0; i < res->size; ++i)
         CHECK(pixels[i] == (!arrived ? 0xa5 : i < hd720.width * hd720.texture_height ? 0x3d : 0x78));
      if (state.decodes != decodes) {
         tg_nvdec_decode_request request; CHECK(state.request.size() == sizeof(request) + sent.size());
         std::memcpy(&request, state.request.data(), sizeof(request));
         CHECK(state.decodes == decodes + 1 && request.version == 1 && request.bitstream_size == offsets.back());
         CHECK(!std::memcmp(state.request.data() + sizeof(request), sent.data(), sent.size()));
      }
      return arrived;
   };
   CHECK(!frame(few, 0) && state.error == E_OUTOFMEMORY && !state.decodes); // no packet, nothing sent
   CHECK(frame(most, -1, true) && state.decodes == 1);
   const void *packet = state.packet;
   CHECK(frame(few, 0) && state.packet == packet);
   state.delivery_error = (LONG)0xc00000b5u;
   CHECK(!frame(few, 0) && state.error == HRESULT_FROM_NT(0xc00000b5u));
   CHECK(!frame(most, 0));
   state.delivery_error = 0; state.decode_error = (LONG)0xc0000185u;
   CHECK(!frame(few, 0) && state.error == HRESULT_FROM_NT(0xc0000185u));
   state.decode_error = 0;
   CHECK(frame(few, 0) && frame(most, 0) && state.packet == packet && state.decodes == 7 && state.notifications == 5);
   video.pfnDestroyVideoDecoder({&dev}, decode);
   CHECK(program_live_allocations() == live && !dev.videoSessions && state.closes == 1);
   functions.pfnDestroyResource({&dev}, bitstream);
   video.pfnDestroyVideoDecoderOutputView({&dev}, begin.hOutputView);
   functions.pfnDestroyResource({&dev}, {res});
   for (const auto *chunk : dev.chunks) CHECK(!chunk->live && !chunk->retiring);
   upload_trim(&dev);
   CHECK(dev.chunks.empty() && !state.buffers && !state.memories && SUCCEEDED(dev.lost));
}
}

void video_contracts()
{
   processor_enumeration();
   decoder_input_buffers();
   retained_cleanup();
   nv12_readback();
   nv12_copy_planes();
   nv12_clear_output_view();
   decode_packets();
   decode_frame(0, false); decode_frame(0, true);
   decode_frame(0, true, hd720, 20);
   decode_frame(0, false, hd720, 20);
   decode_frame(1, false); decode_frame(2, false); decode_frame(3, false);
   decode_frame(4, false);
   decode_frame(0, false, {1920,1088,1088,2048,1088}); // FFmpeg coded descriptor and pool
   decode_frame(0, true,  {1920,1080,1088,2048,1088}); // visible descriptor, padded texture
   decode_frame(0, false, {1920,1080,1080,2048,1088}); // cropped, tightly packed output
   std::puts("PASS: video KMT cleanup failures retain ownership; bounded DXVA buffers, frame errors and NV12 array backing survive view/resource release (CPU substitutes only)");
}
