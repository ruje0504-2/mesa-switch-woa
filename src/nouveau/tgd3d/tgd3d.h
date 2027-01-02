/* SPDX-License-Identifier: MIT
 *
 * tgd3d: Direct3D 10 WDDM user-mode driver that renders with Vulkan (NVK on
 * Tegra GM20B). There is no Gallium, Zink or software rasterizer in this
 * driver: every DDI call maps onto Vulkan commands for one VkDevice.
 */
#ifndef TGD3D_H
#define TGD3D_H

#include <windows.h>
#include <winddk_compat.h>
#define D3D10DDI_MINOR_HEADER_VERSION 2
/* d3d10umddi.h defines D3D10.x constants as globals; d3d10_1.h avoids the
 * duplicate definitions. */
#include <d3d10_1.h>
#include <d3d10umddi.h>

#include "tgd3d_vk.h"
#include "gm20b/commands.h"
#include "gm20b/native_state.h"
#include "tgd3d_trace.h"
#include "tgd3d_frame_pacing.h"
#include "nouveau/vulkan/nvkmd/windows/adapter_abi.h"
#include "nouveau/vulkan/nvkmd/windows/shared_resource_abi.h"
#include "vulkan/util/vk_wsi_win32_runtime.h"

#include <atomic>
#include <cassert>
#include <list>
#include <memory>
#include <new>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace tgd3d {

namespace legacy9 { class ShaderSource; struct ShaderInterface; }

struct Device;
struct Resource;
struct View;
struct Shader;
struct ShaderProgram;
struct ShaderProgramRequest;
struct RuntimeResource;
struct RuntimeQueueState;
struct VideoSession;

/* The runtime owns only this slot. GPU state can outlive a failed final
 * quiesce, while the runtime can immediately reuse its private DDI bytes. */
struct DeviceSlot { Device *state; };

/* ------------------------------------------------------------------ */
/* Adapter                                                             */

struct Adapter {
   SRWLOCK teardownLock = SRWLOCK_INIT;
   Device *undrainedDevices = nullptr;
   Adapter *nextUndrained = nullptr;
   HMODULE umdReference = nullptr;
   HANDLE hRTAdapter = nullptr;
   const D3DDDI_ADAPTERCALLBACKS *callbacks = nullptr;
   tg_gpu_adapter_info info = {};
   uint64_t luid = 0;
   bool videoEnabled = false;
   bool desktopMpo3Ddi = false;
   std::vector<uint8_t> videoFirmware;
   VulkanAdapter vk;
};

HRESULT open_native_adapter(HANDLE, const D3DDDI_ADAPTERCALLBACKS *, Adapter **);
HRESULT close_native_adapter(Adapter *);
constexpr UINT D3D9_RUNTIME_INTERFACE = 9;
// d3d10umddi.h reserves value 6 for legacy triangle fans. Used only by legacy9;
// it is not an additional public D3D10/11 primitive topology.
constexpr auto legacy_triangle_fan = D3D10_DDI_PRIMITIVE_TOPOLOGY(6);
// Private legacy lines select Bresenham rasterization and never strip-cut.
constexpr auto legacy_line_list = D3D10_DDI_PRIMITIVE_TOPOLOGY(7);
constexpr auto legacy_line_strip = D3D10_DDI_PRIMITIVE_TOPOLOGY(8);
HRESULT legacy9_create_device(Adapter *adapter, D3DDDIARG_CREATEDEVICE *args);
UINT native_pipeline_levels(const Adapter *adapter);
void adapter_fill_queries(D3D10_2DDI_ADAPTERFUNCS *table);

/* ------------------------------------------------------------------ */
/* Formats                                                             */

enum FormatFlags : uint16_t {
   FMT_TYPELESS = 1 << 0,
   FMT_DEPTH = 1 << 1,
   FMT_STENCIL = 1 << 2,
   FMT_BC = 1 << 3,
   FMT_SRGB = 1 << 4,
   FMT_UINT = 1 << 5,
   FMT_SINT = 1 << 6,
   FMT_ALPHA_ONE = 1 << 7,     /* X8: alpha reads one and is never written */
   FMT_R_AS_ALPHA = 1 << 8,    /* A8 stored as R8 when VK_FORMAT_A8_UNORM is absent */
   FMT_NO_VIEW = 1 << 9,       /* creation only (XR_BIAS) */
   FMT_NV12 = 1 << 10,        /* linear Y plus interleaved UV; no ordinary image view */
};

struct FormatInfo {
   VkFormat vk;           /* format of a view/typed resource */
   VkFormat depth;        /* format when the resource is a depth-stencil target */
   uint8_t bytes;         /* bytes per texel, or per 4x4 block for BC */
   uint16_t flags;
   uint8_t family;        /* typeless family id; views must stay inside it */
};

/* So many formats a family has at most. */
enum { FAMILY_FORMATS = 8 };

const FormatInfo *format_info(DXGI_FORMAT format);
/* Resource image format for a D3D resource format and bind flags. */
VkFormat resource_vk_format(const Device *dev, DXGI_FORMAT format, UINT bind);
VkSampleCountFlags resource_sample_counts(Device *dev, DXGI_FORMAT format, UINT bind);
/* View format and aspect of `view` on a resource created with `resource`. */
bool view_vk_format(const Device *dev, DXGI_FORMAT resource, UINT bind, DXGI_FORMAT view,
                    VkFormat *format, VkImageAspectFlags *aspect, VkComponentMapping *swizzle);
VkFormat vertex_vk_format(DXGI_FORMAT format);
uint32_t format_numeric_class(DXGI_FORMAT format); /* 0 float/norm, 1 uint, 2 sint */

/* ------------------------------------------------------------------ */
/* Host-visible suballocation                                           */

struct Resource;
struct Chunk;

/* Storage nobody holds any more, but which commands may still use: one slot
 * of a slab, or another chunk as a whole. */
struct Retirement {
   Retirement *next = nullptr;
   Chunk *chunk = nullptr;
};
enum { RETIREMENT_BUCKETS = 64 };
struct RetirementBucket {
   uint64_t seq = 0; /* latest use of any entry */
   Retirement *first = nullptr;
};

enum class ChunkKind : uint8_t {
   Linear,    /* filled once, starts over when every slice is back */
   Dedicated, /* one slice */
   Slab,      /* slots of one size, each reused on its own */
   Image,     /* one image, and the CPU does not reach it */
   Process,   /* one slice of ordinary memory; only the CPU reaches it */
};

/* It has `memory` from NVK, along with `buffer`. Or it is an allocation of
 * tgd3d's own, and then there is a buffer only once NVK needs one, see
 * slice_buffer(). That allocation is `runtime` if the chunk belongs to one
 * resource of the application, which can offer it, and otherwise `backing`. */
struct Chunk {
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   RuntimeResource *runtime = nullptr; // dedicated application backing, modern DDI only
   RuntimeResource *backing = nullptr;
   uint8_t *cpu = nullptr;
   uint64_t address = 0;       /* on the GPU, with direct bindings only */
   VkDeviceSize size = 0;
   VkDeviceSize used = 0;      /* everything behind is free */
   VkDeviceSize charge = 0;    /* what it counts against the limits of idle storage */
   uint32_t index = 0;         /* in Device::chunks */
   uint32_t live = 0;          /* slices held; in a slab also slots which wait for the GPU */
   uint32_t videoWrites = 0;   /* decoder Begin/End holds CPU mapping and residency */
   ChunkKind kind = ChunkKind::Linear;
   uint8_t slabClass = 0;
   uint32_t slotSize = 0;
   uint32_t slotInverse = 0;   /* 2^32 / slotSize, rounded up: see slot_at() */
   std::unique_ptr<Retirement[]> slots;
   Retirement *freeSlots = nullptr; /* below `used` */
   uint64_t idleSince = 0;     /* submission after which a slab had no live slot */
   /* The last use of the slices given back so far, unless this is a slab.
    * `retirement` is queued while `retiring`, for that or an earlier use. */
   uint64_t lastUse = 0;
   Retirement retirement;
   bool retiring = false;
   Chunk *prev = nullptr, *next = nullptr; /* idle chunks, or slabs with free slots */
};

struct SlabList { Chunk *first = nullptr, *last = nullptr; };
/* All slabs with slots of one size. */
struct SlabClass {
   SlabList partial;   /* some slots are live, others free */
   SlabList idle;      /* no slot is live, latest first */
   uint32_t count = 0; /* including full ones */
};

struct Slice {
   Chunk *chunk = nullptr;
   VkDeviceSize offset = 0;
   VkDeviceSize size = 0;
   explicit operator bool() const { return chunk != nullptr; }
   uint8_t *cpu() const { return chunk->cpu + offset; }
   uint64_t address() const { return chunk->address + offset; }
};

/* ------------------------------------------------------------------ */
/* Resources                                                           */

enum class ResKind : uint8_t {
   Buffer,
   Image,
   Staging,   /* CPU-accessible texture: texels live in a host-visible slice */
};

/* What a copy reads or writes: bytes of a buffer, or a box of texels in a
 * subresource of an image. */
struct CopyRange {
   static constexpr uint64_t ANYTHING = ~uint64_t(0);
   uint64_t object = 0; /* Chunk or VkImage */
   uint32_t sub = 0;
   uint32_t begin[3] = {}, end[3] = {};
};

/* Everything that DXGI identity rotation moves between two resources. */
struct ImageStorage {
   VkImage image = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE; /* what NVK has mapped, and otherwise the image is placed */
   RuntimeResource *runtime = nullptr;   /* runtime-owned WDDM allocation */
   Slice slice;                          /* or memory of nobody but the driver */
   uint32_t writtenAllocation = 0;      /* same backing, NVK submitting device's handle */
   VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
   VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL;
   bool win32ColorTarget = false;        /* explicit-pitch NVK image with a tiled color shadow */
   bool layoutReady = false;
   bool preinitialized = false;          /* imported contents must survive the first use */
   bool externalShared = false;         /* optimal runtime-owned shared image */
   uint64_t acquireSeq = 0;             /* ownership acquired for this command sequence */
   uint64_t lastUse = 0;                 /* submit sequence of the last GPU use */
   uint64_t writeSerial = 0;             /* barrier bookkeeping */
   struct BlitView {
      static constexpr UINT ALL = UINT_MAX; /* of the subresources */
      VkImageView handle = VK_NULL_HANDLE;
      VkFormat format = VK_FORMAT_UNDEFINED;
      UINT mip = 0, layer = 0;
      bool sampled = false;
      uint32_t texture = 0;             /* what shaders find one of all with */
   } blitViews[4];                        /* follows backing across identity rotation */
   /* Entries for this image in the caches of `View`. Too many are counted once
    * one was replaced or went without its image, but never too few. */
   uint32_t cachedViews = 0;
   bool viewsDeferred = false;          /* others may wait for their destruction */
   /* What NVK says about the level which was copied last, see tgd3d_copy.cpp. */
   uint32_t copiedLevel = UINT32_MAX;
   nvk_tgd3d_native_level level = {};
};

struct SubLayout {
   VkDeviceSize offset;
   uint32_t rowPitch, depthPitch;
   uint32_t width, height, depth;
};

struct MapState {
   bool mapped = false;
   bool write = false;
   Slice upload;     /* dynamic texture upload storage */
};

struct Resource {
   Device *dev = nullptr;
   Resource *next = nullptr, *previous = nullptr; /* device-owned list; no allocation on creation */
   D3D10DDI_HRTRESOURCE hRT = {};
   D3D10DDIRESOURCE_TYPE dim = D3D10DDIRESOURCE_BUFFER;
   UINT usage = 0, bind = 0, mapFlags = 0, misc = 0, structureStride = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   UINT mips = 1, arraySize = 1;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   bool centeredSamples = false;
   UINT width = 0, height = 1, depth = 1;
   ResKind kind = ResKind::Buffer;
   bool primary = false;
   bool opened = false;
   bool tiledShared = false;
   bool bufferMapped = false;

   /* Buffer and staging storage. Renamed on discard; never written while the
    * previous contents are still referenced by recorded or queued commands. */
   Slice slice;
   Slice soCounter;                   /* byte cursor shared by SO append and DrawAuto */
   uint64_t soCounterLastUse = 0;
   UINT soVertexStride = 0;
   VkDeviceSize size = 0;
   uint64_t sliceLastUse = 0;
   uint64_t sliceLastWrite = 0;   /* last GPU write into the slice (staging readback) */
   bool offered = false;          /* pooled storage; the runtime tracks its own allocations */
   uint16_t cbSlots[STAGE_COUNT] = {}; /* constant-buffer slots which bind this buffer */

   /* Image storage. */
   ImageStorage storage;
   VkFormat vkFormat = VK_FORMAT_UNDEFINED;
   VkImageAspectFlags aspects = 0;
   VkImageType imageType = VK_IMAGE_TYPE_2D;
   bool cube = false;
   uint32_t pitch = 0;            /* row pitch of a runtime-owned linear image */

   std::vector<SubLayout> layout; /* staging texel layout per subresource */
   std::vector<MapState> maps;
   View *views = nullptr;

   UINT subresources() const { return mips * arraySize; }
   UINT mipWidth(UINT mip) const { UINT v = width >> mip; return v ? v : 1; }
   UINT mipHeight(UINT mip) const { UINT v = height >> mip; return v ? v : 1; }
   UINT mipDepth(UINT mip) const { UINT v = depth >> mip; return v ? v : 1; }
};

enum class ViewType : uint8_t { SRV, RTV, DSV, UAV };

struct View {
   Device *dev = nullptr;
   Resource *res = nullptr;
   View *next = nullptr;
   uint32_t index = 0;               /* in Device::views */
   ViewType type = ViewType::SRV;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   uint16_t formatFlags = 0;
   UINT dsvFlags = 0;
   /* An image SRV: what view_get_handle() returned last, and for what. */
   uint8_t handleKind = 0;
   uint32_t handle = 0;
   VkImage handleImage = VK_NULL_HANDLE;
   VkImageViewCreateInfo info = {};
   /* One Vulkan view per backing image: a flip chain settles after one
    * rotation of every buffer and then creates nothing per frame. */
   struct Entry { VkImage image; VkImageView view; bool arrayed; uint32_t handle; } cache[6] = {};
   /* Buffer SRV. Recreated when the buffer is renamed. */
   Slice counter;                    /* structured UAV's optional append/consume counter */
   VkBufferView bufferView = VK_NULL_HANDLE;
   const Chunk *bufferViewChunk = nullptr;
   uint32_t bufferHandle = 0;
   VkDeviceSize bufferViewOffset = 0, bufferOffset = 0, bufferRange = 0;
   VkFormat bufferFormat = VK_FORMAT_UNDEFINED;
   uint32_t width = 0, height = 0, layers = 1, mip = 0;
};

/* ------------------------------------------------------------------ */
/* State objects                                                       */

struct BlendState {
   D3D10_DDI_BLEND_DESC desc;
   VkColorBlendEquationEXT equations[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT];
   bool usesBlendFactor = false;
   bool logicOpEnabled = false;
   bool dualSource = false;
   bool dualSourceEncoded = false;
   VkLogicOp logicOp = VK_LOGIC_OP_COPY;

   void set_target(UINT index, const D3D11_1_DDI_RENDER_TARGET_BLEND_DESC &target);
};

struct DepthStencilState {
   D3D10_DDI_DEPTH_STENCIL_DESC desc;
   // Immutable creation supplies a v1 packet. Legacy9 keeps version zero.
   // Reference and attachment read-only flags are always applied at draw time.
   nvk_tgd3d_depth_stencil_state encoded{};

   static constexpr nvk_tgd3d_depth_stencil_state encode(const D3D10_DDI_DEPTH_STENCIL_DESC &d)
   {
      const auto compare = [](D3D10_DDI_COMPARISON_FUNC f) -> uint32_t {
         return f >= 1 && f <= 8 ? f - 1 : VK_COMPARE_OP_ALWAYS;
      };
      const auto stencil = [](D3D10_DDI_STENCIL_OP op) -> uint32_t {
         return op >= 1 && op <= 8 ? op - 1 : VK_STENCIL_OP_KEEP;
      };
      const D3D10_DDI_DEPTH_STENCILOP_DESC keep = {
         D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_STENCIL_OP_KEEP,
         D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_COMPARISON_ALWAYS};
      const auto &front = d.FrontEnable ? d.FrontFace : keep;
      const auto &back = d.BackEnable ? d.BackFace : keep;
      return {
         NVK_TGD3D_STATE_VERSION, sizeof(nvk_tgd3d_depth_stencil_state), NVK_TGD3D_STATE_DEPTH_STENCIL_BIT,
         d.DepthEnable != 0, d.DepthEnable && d.DepthWriteMask == D3D10_DDI_DEPTH_WRITE_MASK_ALL,
         compare(d.DepthFunc), d.StencilEnable != 0,
         {stencil(front.StencilFailOp), stencil(front.StencilPassOp),
          stencil(front.StencilDepthFailOp), compare(front.StencilFunc)},
         {stencil(back.StencilFailOp), stencil(back.StencilPassOp),
          stencil(back.StencilDepthFailOp), compare(back.StencilFunc)},
         d.StencilReadMask, d.StencilWriteMask, 0,
      };
   }
};

struct RasterizerState {
   D3D10_DDI_RASTERIZER_DESC desc;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   bool forceSampleCount = false;
   // D3D9 can turn antialiasing off without replacing its multisample buffer.
   bool legacyCenterSamples = false;
   bool legacySmoothLine = false;
   // Legacy9 supplies a floating-point absolute offset. The legacy state
   // setter converts it for the bound depth format; D3D10/11 keeps its INT.
   float depthBiasUnorm = 0.0f;
   bool exactUnormBias = false;
   // A nonzero packet version marks an immutable D3D10/11 template. Legacy9
   // leaves this zero and keeps translating its mutable descriptor when dirty.
   nvk_tgd3d_raster_state encoded{};

   static constexpr nvk_tgd3d_raster_state encode(const D3D10_DDI_RASTERIZER_DESC &d)
   {
      return {
         NVK_TGD3D_STATE_VERSION, sizeof(nvk_tgd3d_raster_state), NVK_TGD3D_STATE_RASTER_BIT,
         static_cast<uint32_t>(d.CullMode == D3D10_DDI_CULL_FRONT ? VK_CULL_MODE_FRONT_BIT :
            d.CullMode == D3D10_DDI_CULL_BACK ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE),
         // The viewport is flipped; retain D3D's winding interpretation.
         static_cast<uint32_t>(d.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE :
            VK_FRONT_FACE_CLOCKWISE),
         static_cast<uint32_t>(d.FillMode == D3D10_DDI_FILL_WIREFRAME ? VK_POLYGON_MODE_LINE :
            VK_POLYGON_MODE_FILL),
         d.DepthBias != 0 || d.SlopeScaledDepthBias != 0.0f,
         !d.DepthClipEnable, d.DepthClipEnable != 0,
         (float)d.DepthBias, d.DepthBiasClamp, d.SlopeScaledDepthBias,
      };
   }
};

struct Sampler {
   Device *dev;
   VkSampler sampler;
   uint32_t handle;
};

struct ElementLayout {
   UINT count;
   uint32_t numericClasses;   /* 0 float, 1 uint, 2 sint; legacy-only 3 supplies W=1 */
   uint32_t registerMask;
   D3D10DDIARG_INPUT_ELEMENT_DESC elements[32];
   // Optional native legacy formats, owned for the lifetime of this layout.
   // Public D3D10/11 layouts continue to use their validated DXGI formats.
   const VkFormat *nativeFormats = nullptr;
   VkFormat vkFormat(UINT index) const {
      return nativeFormats ? nativeFormats[index] : vertex_vk_format(elements[index].Format);
   }
};

enum class QueryState : uint8_t { Idle, Active, Ended };

/* Vulkan has at most one query of a type open at a time, and one which begins
 * in a render pass ends there. Direct3D queries overlap as they like and go on
 * from pass to pass and from submission to submission. So one Vulkan query
 * counts for all active Direct3D queries of its type, from a draw until others
 * are active at a draw or the pass ends, and the result of a Direct3D query is
 * the sum of the Vulkan queries which counted for it. The hardware only has one
 * counter, so it is the same where tgd3d records them without Vulkan. */
enum QueryType : uint8_t { QUERY_OCCLUSION, QUERY_STATISTICS, QUERY_TIMESTAMP, QUERY_TYPES };

/* Every pool is an allocation of its own, so the Direct3D queries of a type
 * share them. A pool hands out its queries one after the other and starts over
 * when nobody needs their results any more and the GPU is done with them. */
constexpr uint32_t query_pool_size[QUERY_TYPES] = {256, 32, 64};
struct QueryPool {
   VkQueryPool pool = VK_NULL_HANDLE;
   Slice reports;        /* without Vulkan: a NativeReport for each query */
   uint32_t used = 0;    /* queries handed out since the last reset */
   uint32_t users = 0;   /* how many QueryRange refer to it */
   uint64_t lastUse = 0; /* sequence of the last query handed out */
};
struct QueryRange {
   QueryPool *pool;
   uint32_t first, count;
};
struct Query;

/* What the queries of a type share in a device. */
struct QueryCounter {
   std::vector<QueryPool *> pools; /* always enough for one Vulkan query each */
   QueryPool *current = nullptr;   /* the pool which hands out queries */
   std::vector<Query *> active;    /* has room for all queries */
   uint32_t queries = 0;           /* how many Direct3D queries exist */
   bool counting = false;          /* the last query from `current` is open */
   bool changed = false;           /* and does not count for the active ones */
};

enum : uint32_t { QUERY_COUNTERS = 11 }; /* most numbers one Vulkan query returns */

struct IndirectInvocations {
   Slice counts;
   UINT groupSize;
};

struct Query {
   Device *dev;
   D3D10DDI_QUERY type;
   UINT misc;
   QueryState state = QueryState::Idle;
   uint64_t seq = 0;      /* submit sequence that must complete before data is ready */
   std::vector<QueryRange> ranges; /* Vulkan queries which were not read yet */
   uint64_t sums[QUERY_COUNTERS] = {}; /* of those which were */
   uint64_t explicitInvocations = 0;
   std::vector<IndirectInvocations> indirectInvocations;
   HRESULT error = S_OK;
};

/* ------------------------------------------------------------------ */
/* Shaders                                                             */

struct SoCapture {
   uint8_t reg, mask;
   uint16_t offset;
   bool operator==(const SoCapture &v) const { return reg == v.reg && mask == v.mask && offset == v.offset; }
};

struct StreamOutput {
   std::vector<SoCapture> fields;
   UINT stride = 0;
   bool discardRaster = false;
   bool operator==(const StreamOutput &v) const {
      return stride == v.stride && discardRaster == v.discardRaster && fields == v.fields;
   }
};

struct ShaderVariant {
   uint64_t key;
   VkShaderEXT shader;
   std::shared_ptr<const StreamOutput> capture{};
   ShaderProgram *program = nullptr;
};

/* PS key bits32..35 encode storage samples. Forced1 on an MSRT also needs
 * single-point input coverage, independently of its output sample mask. */
constexpr uint64_t PS_SAMPLES_BITS = UINT64_C(15) << 32;
constexpr uint64_t PS_FORCED_SINGLE_COVERAGE_BIT = UINT64_C(1) << 36;

/* 0b101 -> 0b110011: the two bits of each register in a key of numeric classes. */
static inline uint32_t register_pairs(uint32_t mask)
{
   mask = (mask | mask << 8) & 0x00ff00ff;
   mask = (mask | mask << 4) & 0x0f0f0f0f;
   mask = (mask | mask << 2) & 0x33333333;
   mask = (mask | mask << 1) & 0x55555555;
   return mask * 3;
}

struct ShaderBinding {
   uint32_t binding, slot;
   VkDescriptorType type;
   uint32_t kind;  /* dxbc-spirv resource dimension */
};

struct DescriptorData {
   VkDescriptorBufferInfo buffer{};
   VkDescriptorImageInfo image{};
   VkBufferView texel = VK_NULL_HANDLE;
};

struct Shader {
   Device *dev = nullptr;
   Stage stage = STAGE_VS;
   std::vector<uint32_t> tokens;                     /* SHDR token stream */
   std::shared_ptr<const legacy9::ShaderSource> legacy; /* owned, validated SM1/2/3 snapshot; tokens is empty */
   std::vector<D3D11_1DDIARG_SIGNATURE_ENTRY2> inputs, outputs, patchConstants;
   std::shared_ptr<const StreamOutput> so;
   bool soPassthrough = false;
   VkShaderEXT gm20bBase = VK_NULL_HANDLE; /* Imported base program, owned by variants. */
   /* Whether draws with it can be in the passes of gm20b/native.h. */
   enum class Native : uint8_t { Unknown, Fits, Unfit } native = Native::Unknown;
   uint64_t tessIoMask = 0;             /* low: per-control-point registers, high: per-patch registers */
   UINT inputControlPoints = 0;
   UINT tessDomain = 0;
   /* Reflection of statically used bindings. */
   uint32_t cbMask = 0;
   uint32_t samplerMask = 0;
   uint32_t srvMask[4] = {};
   uint32_t srvBufferMask[4] = {};
   uint8_t srvKind[D3D_SRV_SLOTS] = {};      /* dxbc_spv::ir::ResourceKind per slot */
   uint8_t srvWords = D3D_SRV_SLOTS / 32;    /* those of srvMask behind them are zero */
   uint32_t srvFlat[4] = {};                 /* the slots with plain 2D textures, as nearly all are */
   uint64_t uavMask = 0, uavBufferMask = 0;
   uint32_t inputRegisters = 0;     /* VS: v# registers read */
   uint32_t outputRegisters = 0;    /* PS: o# registers written */
   /* PS: the numeric classes which it declares for them, two bits each. */
   uint32_t outputClasses = 0;
   /* PS: which of PS_SAMPLES_BITS and PS_FORCED_SINGLE_COVERAGE_BIT make a
    * difference. Few shaders ask for the samples or for the coverage. */
   uint64_t sampleKey = 0;
   bool reads_srv(UINT slot) const { return srvMask[slot / 32] >> (slot % 32) & 1; }
   void srvs_known();
   bool reflected = false;
   bool usesTexelBuffers = false;
   UINT groupSize = 0;
   VkDescriptorSetLayout computeSet = VK_NULL_HANDLE;
   VkPipelineLayout computeLayout = VK_NULL_HANDLE;
   std::vector<ShaderBinding> bindings; /* compute descriptors, or graphics UAVs */
   std::vector<ShaderVariant> variants;
   HRESULT error = S_OK;
};

/* ------------------------------------------------------------------ */
/* Device                                                              */

constexpr uint8_t srv_kind_flat = 5; /* ResourceKind::eImage2D */

/* What binding a shader wants to know about srvMask and srvKind. */
inline void Shader::srvs_known()
{
   for (srvWords = D3D_SRV_SLOTS / 32; srvWords && !srvMask[srvWords - 1];)
      --srvWords;
   for (uint32_t slot = 0; slot < D3D_SRV_SLOTS; ++slot) {
      const uint32_t bit = 1u << (slot % 32), flat = reads_srv(slot) && srvKind[slot] == srv_kind_flat ? bit : 0;
      srvFlat[slot / 32] = (srvFlat[slot / 32] & ~bit) | flat;
   }
}

enum Dirty : uint32_t {
   DIRTY_VERTEX_INPUT = 1u << 1,
   DIRTY_VERTEX_BUFFERS = 1u << 2,
   DIRTY_INDEX_BUFFER = 1u << 3,
   DIRTY_TOPOLOGY = 1u << 4,
   DIRTY_RASTERIZER = 1u << 5,
   DIRTY_DEPTH_STENCIL = 1u << 6,
   DIRTY_BLEND = 1u << 7,
   DIRTY_VIEWPORTS = 1u << 8,
   DIRTY_SCISSORS = 1u << 9,
   DIRTY_QUERIES = 1u << 10,      /* the open Vulkan queries may be the wrong ones */
   DIRTY_TEXEL_BUFFERS = 1u << 11, /* only means something for descriptor sets */
   DIRTY_STATIC = 1u << 12,       /* state set once per command buffer */
   DIRTY_GRAPHICS_UAVS = 1u << 13,
   DIRTY_CONSTANTS_SHIFT = 14,    /* a bit for each graphics stage */
   DIRTY_CONSTANTS = 0x1fu << DIRTY_CONSTANTS_SHIFT, /* which slots: StageBindings::cbDirty */
   DIRTY_TEXTURES_SHIFT = 19,     /* likewise, with samplers: srvDirty and samplerDirty */
   DIRTY_TEXTURES = 0x1fu << DIRTY_TEXTURES_SHIFT,
   DIRTY_SHADERS_SHIFT = 24,
   DIRTY_SHADERS = 0x1fu << DIRTY_SHADERS_SHIFT,
   DIRTY_ALL = 0xffffffffu,
};

struct StageBindings {
   Shader *shader = nullptr;
   Resource *cb[D3D_CB_SLOTS] = {};
   VkDeviceSize cbOffset[D3D_CB_SLOTS] = {};
   /* Zero means an empty binding; the legacy DDI supplies a full 64 KiB window. */
   VkDeviceSize cbBytes[D3D_CB_SLOTS] = {};
   View *srv[D3D_SRV_SLOTS] = {};
   Sampler *sampler[D3D_SAMPLER_SLOTS] = {};
   uint32_t cbDirty = 0;
   /* With direct bindings: slots whose handle in the command buffer may not
    * be the one the current shader has to see. That of a view depends on the
    * kind of resource which the shader declares; srvKind has the one of the
    * last draw which read the slot. */
   uint32_t samplerDirty = ~0u, srvDirty[D3D_SRV_SLOTS / 32] = {~0u, ~0u, ~0u, ~0u};
   uint8_t srvKind[D3D_SRV_SLOTS] = {};
   uint32_t srvFlat[D3D_SRV_SLOTS / 32] = {}; /* whose srvKind is srv_kind_flat, unless dirty */
   /* Slots which the draws of the open render pass have looked at, for as
    * long as they are not dirty again: see prepare_reads(). */
   uint32_t srvChecked[D3D_SRV_SLOTS / 32] = {};
   uint32_t srvEnd = 0; /* Of the slots which ever had a view, but for texture_replace(). */
   VkShaderEXT bound = VK_NULL_HANDLE;

   void textures_changed() { samplerDirty = ~0u; for (auto &word : srvDirty) word = ~0u; }
};

struct VertexBinding {
   Resource *buffer = nullptr;
   UINT stride = 0, offset = 0;
   bool operator==(const VertexBinding &v) const
   {
      return buffer == v.buffer && stride == v.stride && offset == v.offset;
   }
};

struct PendingClear {
   View *view;
   VkClearValue value;
   VkImageAspectFlags aspects;
};

/* Those which wait for the render pass of their view. There is always room for
 * a few of them: a call which clears something cannot fail for want of memory,
 * except by giving up the device. */
class PendingClears {
public:
   enum { ROOM = 32 };

   PendingClears() = default;
   PendingClears(const PendingClears &other) : m_count(other.m_count)
   {
      for (uint32_t i = 0; i < m_count; i++) m_clears[i] = other.m_clears[i];
   }
   PendingClears &operator=(const PendingClears &) = delete;

   PendingClear *begin() { return m_clears; }
   PendingClear *end() { return m_clears + m_count; }
   const PendingClear *begin() const { return m_clears; }
   const PendingClear *end() const { return m_clears + m_count; }
   PendingClear &operator[](size_t i) { return m_clears[i]; }
   size_t size() const { return m_count; }
   bool empty() const { return !m_count; }
   bool full() const { return m_count == ROOM; }

   void push_back(const PendingClear &clear)
   {
      assert(!full());
      m_clears[m_count++] = clear;
   }
   void erase(PendingClear *at)
   {
      for (m_count--; at < end(); at++) *at = at[1];
   }
   void clear() { m_count = 0; }

private:
   uint32_t m_count = 0;
   PendingClear m_clears[ROOM];
};

enum class DeferredType : uint8_t {
   Image, Memory, ImageView, BufferView, Sampler, Shader, QueryPool, Runtime, PipelineLayout, SetLayout,
};
struct Deferred {
   DeferredType type;
   uint64_t seq;
   uint64_t handle;
   VkImage image = VK_NULL_HANDLE; /* parent of a deferred ImageView */
};

struct SubmittedCommands {
   VkCommandBuffer cmd;
   uint64_t seq;
   std::vector<VkDescriptorPool> pools;
};

/* Waits a moment for the thread inside a DeviceDdiMutex, for the polls-th time. */
void ddi_lock_poll(unsigned polls);
bool process_is_exiting(); /* and has ended all other threads */
void end_process_if_exiting(); /* for whoever waits for a lock which such a thread may have held */

/* Trim notifications can enter from a runtime worker even for a device
 * created with SINGLETHREADED. Keep its cache/resource walk in the same
 * ownership domain as recording. Recursive entry is needed by the DDI11
 * shims, which call the existing DDI10 table on the calling thread.
 *
 * Every call into the driver takes this lock, and nearly all of them come from
 * the same thread. After some entries in a row the section therefore grants
 * that thread a cheaper way in: it raises a flag, `inside`, which nobody else
 * writes. Another thread takes the section, makes the grant invalid and waits
 * for the flag to fall. A grant belongs to one thread for good, and only that
 * thread makes it valid again, while it holds the section. (A new thread may
 * get the TEB of one which has ended; the system orders the two.)
 *
 * The one writes `inside` and then reads `valid`, the other writes `valid` and
 * then reads `inside`, and they must not miss each other. Only the other one
 * pays for that, with FlushProcessWriteBuffers() between the two. It interrupts
 * all processors which run this process. Whoever has not read `valid` when that
 * happens will see that the grant is gone, and what is written until then can
 * be seen by all when the function returns. The same once more after the flag
 * has fallen shows what that thread wrote while it was inside. So its own way
 * in and out needs nothing but plain loads and stores. The .NET runtime
 * suspends its threads in the same way. */
struct DeviceDdiMutex {
   CRITICAL_SECTION section;
   unsigned depth = 0; /* entries of the thread which holds the section */
   unsigned amortizedThread = 0;
   bool amortizedPending = false;
   bool inAmortized = false;

   /* With INSIDE_FOR_MORE there is more to do on the way out, see leave_slow(). */
   enum : uint8_t { OUTSIDE, INSIDE, INSIDE_FOR_MORE };
   struct Grant {
      std::atomic<void *> thread{nullptr};
      std::atomic<bool> valid{false};
      std::atomic<uint8_t> inside{OUTSIDE};
   };
   enum : unsigned { FIRST_GRANT_ENTRIES = 64, LAST_GRANT_ENTRIES = 4096 };
   Grant nobody;                          /* never lets anyone in */
   std::atomic<Grant *> current{&nobody}; /* the valid one, if any */
   /* What enter() returns if no grant let the thread in. */
   Grant nested{{nullptr}, {false}, {INSIDE_FOR_MORE}}, bySection{{nullptr}, {false}, {INSIDE_FOR_MORE}};
   /* Entries in a row by the last thread which took the section, and how many
    * it takes for a grant: twice as many after each one withdrawn. */
   void *lastThread = nullptr;
   unsigned entries = 0, entriesForGrant = FIRST_GRANT_ENTRIES;
   bool closing = false;
   Grant grants[32]; /* threads beyond that always take the section */

   DeviceDdiMutex() { InitializeCriticalSection(&section); }
   ~DeviceDdiMutex() { DeleteCriticalSection(&section); }
   DeviceDdiMutex(const DeviceDdiMutex &) = delete;
   DeviceDdiMutex &operator=(const DeviceDdiMutex &) = delete;

   /* Returns what leave() needs to know. */
   Grant *enter()
   {
      Grant *const own = enter_by_grant();
      return __builtin_expect(own != nullptr, true) ? own : enter_slow();
   }

   /* The usual way in, which is always the outermost entry. Null: enter(). */
   Grant *enter_by_grant()
   {
      Grant *own = current.load(std::memory_order_relaxed);
      if (__builtin_expect(own->thread.load(std::memory_order_relaxed) == NtCurrentTeb() &&
                           own->inside.load(std::memory_order_relaxed) == OUTSIDE, true)) {
         own->inside.store(INSIDE, std::memory_order_relaxed);
         std::atomic_signal_fence(std::memory_order_seq_cst); /* the compiler keeps the order */
         if (__builtin_expect(own->valid.load(std::memory_order_relaxed), true))
            return own;
         own->inside.store(OUTSIDE, std::memory_order_relaxed);
      }
      return nullptr;
   }

   void leave(Grant *by)
   {
      if (!leave_by_grant(by))
         leave_slow(by);
   }

   /* The usual way out. False for any other, which is leave_slow(). */
   static bool leave_by_grant(Grant *by)
   {
      if (__builtin_expect(by->inside.load(std::memory_order_relaxed) != INSIDE, false))
         return false;
      lower_flag(by);
      return true;
   }

   __attribute__((noinline)) void leave_slow(Grant *by)
   {
      if (by == &nested)
         return;
      if (by != &bySection) {
         lower_flag(by);
         return;
      }
      if (--depth == 0)
         count_entry();
      LeaveCriticalSection(&section);
   }

   /* Whether a thread is inside; what tests ask in a call into the driver. */
   bool held() const
   {
      return depth || current.load(std::memory_order_relaxed)->inside.load(std::memory_order_relaxed) != OUTSIDE;
   }

   /* Of the entries of the thread inside, whether this is the first one. */
   bool outermost(const Grant *by) const { return by == &bySection ? depth == 1 : by != &nested; }

   /* For the thread inside: it leaves by leave_slow(). */
   void more_to_do()
   {
      Grant *own = current.load(std::memory_order_relaxed);
      if (own->inside.load(std::memory_order_relaxed) == INSIDE)
         own->inside.store(INSIDE_FOR_MORE, std::memory_order_relaxed);
   }

   /* For threads which take turns by other means, see legacy9::QueuedDevice:
    * the one which has the turn gets the grant. Nobody else is inside or about
    * to enter, and what it wrote can be seen here already. */
   void grant_to_this_thread()
   {
      Grant *own = current.load(std::memory_order_relaxed);
      if (own == &nobody) {
         own = &grants[0];
         own->valid.store(true, std::memory_order_relaxed);
         current.store(own, std::memory_order_relaxed);
      }
      own->thread.store(NtCurrentTeb(), std::memory_order_relaxed);
   }

   /* Holds the section itself, which waiting on a condition variable needs,
    * and has everyone else take it too from now on. */
   Grant *enter_to_close()
   {
      enter_section();
      closing = true;
      return &bySection;
   }

   /* For an entry which came in by a grant and has left nothing to do. */
   static void lower_flag(Grant *own)
   {
      std::atomic_signal_fence(std::memory_order_seq_cst); /* the compiler keeps the order */
      own->inside.store(OUTSIDE, std::memory_order_relaxed);
   }

private:
   __attribute__((noinline)) Grant *enter_slow()
   {
      Grant *own = current.load(std::memory_order_relaxed);
      if (own->thread.load(std::memory_order_relaxed) == NtCurrentTeb() &&
          own->inside.load(std::memory_order_relaxed) != OUTSIDE)
         return &nested;
      enter_section();
      return &bySection;
   }

   void enter_section()
   {
      EnterCriticalSection(&section);
      /* Nobody for a nested entry: only withdrawn ones get here. */
      Grant *other = current.load(std::memory_order_relaxed);
      if (other != &nobody) {
         other->valid.store(false, std::memory_order_relaxed);
         FlushProcessWriteBuffers();
         for (unsigned polls = 0; other->inside.load(std::memory_order_relaxed) != OUTSIDE; ++polls)
            ddi_lock_poll(polls);
         FlushProcessWriteBuffers();
         current.store(&nobody, std::memory_order_relaxed);
         lastThread = nullptr;
         if (entriesForGrant < LAST_GRANT_ENTRIES)
            entriesForGrant *= 2;
      }
      ++depth;
   }

   void count_entry()
   {
      void *const self = NtCurrentTeb();
      if (lastThread != self) {
         lastThread = self;
         entries = 0;
      }
      if (++entries < entriesForGrant || closing)
         return;
      entries = 0;
      for (Grant &grant : grants) {
         void *const thread = grant.thread.load(std::memory_order_relaxed);
         if (thread && thread != self)
            continue;
         grant.thread.store(self, std::memory_order_relaxed);
         grant.valid.store(true, std::memory_order_relaxed);
         current.store(&grant, std::memory_order_relaxed);
         break;
      }
   }
};

struct FrameCounters {
   uint32_t submits = 0, renderPasses = 0, draws = 0;
   uint32_t sliceAlloc = 0, sliceReuse = 0, chunkCreate = 0, commandBarriers = 0;
   uint32_t vertexBinds = 0, indexBinds = 0;
};

/* The streams as bound in the command buffer. The size is 0 only for those
 * which were not bound yet. */
struct VertexBufferBindings {
   VkBuffer buffers[16]{};
   VkDeviceSize offsets[16]{}, sizes[16]{}, strides[16]{};
};

/* Multisampling of the draws. */
struct SampleState {
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   VkSampleMask mask = 0;
   bool centered = false;
   bool operator==(const SampleState &v) const
   {
      return samples == v.samples && mask == v.mask && centered == v.centered;
   }
};

struct FrameStats {
   uint32_t gm20bDraws = 0, gm20bFallbacks = 0, gm20bPrepared = 0;
   /* Count the draws in each span of identical bindings at its end. No
    * extra work on the stable Draw/DrawIndexed path. */
   uint32_t gm20bStart = 0;
   uint64_t gm20bMask = 0, gm20bTotals = 0;

   uint64_t gm20bUsage() const
   {
      return gm20bTotals + gm20bMask * (draws - gm20bStart);
   }

   void gm20bBound(bool vertex, bool pixel)
   {
      gm20bTotals = gm20bUsage();
      gm20bStart = draws;
      gm20bMask = (uint64_t(vertex) << 32) | uint64_t(pixel);
   }
   uint32_t draws = 0, renderPasses = 0;
   uint32_t nativeDraws = 0, nativePasses = 0; /* of these, without NVK; counted when a pass ends */
   /* Of the native draws, those which are not packed: calls of NVK's macro, too
    * large ones, and nothing at all. The last ones are in the packet of the
    * draw before. */
   uint32_t nativeCalls = 0, nativeLarge = 0, nativeEmpty = 0, nativeJoined = 0;
   uint32_t nativePacked() const { return nativeDraws - nativeCalls - nativeLarge - nativeEmpty; }
   uint32_t nativePackets() const { return nativePacked() - nativeJoined; }
   /* Words in Device::commands, and how often NVK has recorded something in
    * between. */
   uint32_t commandWords = 0, commandGaps = 0;
   uint32_t nativeCopies = 0, otherCopies = 0; /* by the copy engine with words from here, and by NVK; also fills */
   uint32_t nativeMemories = 0, otherMemories = 0; /* allocated and mapped from here, and by NVK; also its buffers */
   uint32_t nativeBlits = 0, otherBlits = 0; /* of images, with filters or other formats: passes from here, and NVK's */
   uint32_t parts = 0, submission = 0; /* submitted without a command buffer, and what NVK did about it */
   enum : uint32_t { NVK = 1, PREPARED = 2, ONE_CONTEXT = 4, PAGING = 8 };
   uint64_t uploadBytes = 0, copyBytes = 0, readbackBytes = 0;
   uint64_t backpressureNs = 0;
};

/* Threads which generate the code of shaders while the application creates the
 * next ones. A draw which cannot wait for them takes a program from the queue
 * and does it itself. Device::shaderProgramsLock guards everything here. */
struct ShaderCompiler {
   CONDITION_VARIABLE work = CONDITION_VARIABLE_INIT; /* something is in the queue, or the end */
   CONDITION_VARIABLE done = CONDITION_VARIABLE_INIT; /* a program is finished */
   ShaderProgram *first = nullptr, *last = nullptr;   /* the queue */
   uint32_t waiting = 0;   /* in the queue */
   uint32_t compiling = 0; /* taken from it by whomever */
   uint32_t limit = 0;     /* on the threads; without any the application waits for its shaders */
   uint32_t threads = 0, idle = 0;
   uint32_t linger = 2000; /* milliseconds after which a thread without work leaves */
};

/* What native_blit() draws with. */
struct BlitPrograms {
   struct Program {
      VkShaderEXT handle = VK_NULL_HANDLE;
      const nvk_tgd3d_native_shader *native = nullptr; /* none if only NVK can bind it */
   } vertex[4], pixel;
   VkSampler linear = VK_NULL_HANDLE;
   Slice whole; /* constants of a draw which reads all of a level */
};

struct Device : DeviceSlot {
   Device();
   Device(const Device &) = delete;
   Device &operator=(const Device &) = delete;
   DeviceDdiMutex ddiMutex;
   CONDITION_VARIABLE amortizedCv = CONDITION_VARIABLE_INIT;
   LONG ddiRefs = 1;
   bool destroying = false;
   Device *nextUndrained = nullptr;
   RuntimeResource *parkedImages = nullptr;
   SRWLOCK runtimeOwnersLock = SRWLOCK_INIT;
   RuntimeResource *runtimeOwners = nullptr;
   Adapter *adapter = nullptr;
   D3D10DDI_HRTDEVICE hRTDevice = {};
   D3D10DDI_HRTCORELAYER hRTCoreLayer = {};
   D3DDDI_DEVICECALLBACKS kt = {};
   D3D10DDI_CORELAYER_DEVICECALLBACKS um = {};
   PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB performAmortizedProcessing = nullptr;
   PFND3DWDDM2_0DDI_CREATECONTEXTVIRTUAL_CB createContextVirtual = nullptr;
   const DXGI_DDI_BASE_CALLBACKS *dxgi = nullptr;
   /* The context with which the runtime presents and synchronizes. It can also
    * be that of NVK's queue: then all that the GPU does for this device is in
    * one order, which takes no fences, and runtimeQueue destroys it. */
   HANDLE hContext = nullptr;
   bool shareContext = false;           /* NVK's queue may have it, */
   bool oneContext = false;             /* and does */
   UINT interfaceVersion = 0;
   HRESULT lost = S_OK;
   FramePacer framePacer;
   bool removalOnlyErrors = false; /* Draw and DestroyResource DDI error contract. */
   VideoSession *videoSessions = nullptr; /* includes failed closes retained for retry */

   /* Vulkan */
   VkDevice vkdev = VK_NULL_HANDLE;
   VkQueue queue = VK_NULL_HANDLE;
   VkDeviceApi vk;
   const VulkanCaps *caps = nullptr;
   bool nvk = false;
   /* Each table belongs to this VkDevice lifetime. Only referenced programs
    * are indexed; zero-reference objects wait on the ordinary retire fence. */
   std::shared_ptr<struct GmCompiler> gmCompiler;
   /* Compilation may run on a worker. Only record categories, not code. */
   std::atomic<uint32_t> gm20bCompileFlags{0};
   SRWLOCK shaderProgramsLock = SRWLOCK_INIT;
   std::unordered_multimap<uint64_t, ShaderProgram *> shaderPrograms;
   ShaderProgram *retiredShaderPrograms = nullptr;
   bool shaderProgramsClosed = false;
   ShaderCompiler shaderCompiler;
   RuntimeQueueState *runtimeQueue = nullptr;
   wsi_win32_runtime runtimeTransport = {};
   bool runtimeQueueAccepted = false;
   wsi_win32_runtime_fence runtimeFenceOwners[2] = {};
   bool hasA8 = false;                  /* VK_FORMAT_A8_UNORM is usable */
   VkCommandPool cmdPool = VK_NULL_HANDLE;
   VkCommandBuffer cmd = VK_NULL_HANDLE;
   nvk_tgd3d_gm20b_writer gmWriter = {};
   NativeState native;
   CommandMemory commands; /* of what NVK does not record, if there is any */
   /* Where that goes if NVK has not recorded anything. Without a context it
    * still does so with a command buffer, by vkQueueSubmit2(). */
   nvk_tgd3d_native_queue nativeQueue = {};
   uint64_t queueWork = 0; /* what NVK has done for the last such submission */
   bool cmdHasWork = false;
   bool barrierDedup = true;
   bool workSinceBarrier = true; // Preserve the first dependency in each recording.
   bool rendering = false;
   /* The open render pass has a complete draw in it, and its shaders write
    * nothing but the targets and read none of them. Until the pass ends, the
    * next draws depend on nothing except the state which is dirty. */
   bool passReady = false;
   /* What the draws of the open render pass may have done with the depth and
    * stencil target so far. Shaders may read it as long as none writes it. */
   bool depthWritten = false, depthSampled = false;
   std::vector<VkCommandBuffer> freeCommands;
   std::list<SubmittedCommands> submittedCommands;
   std::vector<VkDescriptorPool> framePools, freePools;
   /* Immediate-context host scratch only. Descriptor sets/pools retain their
    * existing per-submission ownership; none of these arrays is GPU backing. */
   std::vector<VkWriteDescriptorSet> descriptorWrites;
   std::vector<DescriptorData> shaderDescriptorData;
   std::vector<VkDescriptorImageInfo> descriptorImages;
   std::vector<VkBufferView> descriptorBuffers;
   VkDescriptorSetLayout setLayouts[SET_GRAPHICS_UAV + 1] = {};
   VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
   /* SRV slots of each stage whose view shaders find through a handle in the
    * root table, like all samplers. Zero if only descriptor sets are used. */
   uint32_t directSrvs = 0;
   uint32_t handles[NVK_TGD3D_MAX_HANDLES] = {}; /* of the current command buffer; ~0 is unknown */
   VkShaderEXT blitVertex[4] = {}, blitFragment = VK_NULL_HANDLE;
   VkDescriptorSetLayout blitSetLayout = VK_NULL_HANDLE; /* with direct bindings only */
   VkPipelineLayout blitPipelineLayout = VK_NULL_HANDLE;
   VkSampler blitPointSampler = VK_NULL_HANDLE;
   BlitPrograms blitPrograms;

   /* Queue fence. `submitted` is the value the last submission signals;
    * `gated` is the last value queued as a GPU wait on the runtime context.
    * There is no such wait, and no `ingress` in the other direction, if that
    * context is also the one which does the work. */
   VkSemaphore fence = VK_NULL_HANDLE;
   VkSemaphore ingress = VK_NULL_HANDLE;
   D3DKMT_HANDLE runtimeIngress = 0;
   uint64_t submitted = 0, completedCache = 0;
   uint64_t presentSeq[4]{};
   unsigned presentCursor = 0, presentLatency = 2;
   bool uncertainSubmit = false; /* a failed submission may have issued work */
   uint64_t gated = 0;
   D3DKMT_HANDLE runtimeFence = 0;
   const volatile UINT64 *runtimeFenceValue = nullptr;
   D3DKMT_HANDLE pagingQueue = 0, pagingFence = 0;
   const volatile UINT64 *pagingFenceValue = nullptr;
   /* If all work comes after what is in the runtime's context, a wait there is
    * enough for memory which has just been mapped or made resident. This is
    * the value it has to wait for, zero if it has done so: gate_paging(). */
   bool pagingOnGpu = false;
   uint64_t pagingWanted = 0;
   /* Set with the first runtime allocation evicted or offered: from then on
    * every use looks whether its allocation is one of those, see buffer_use()
    * and image_use(). `usedAbsent` lists the ones the recording uses. */
   bool residencyChanged = false;
   RuntimeResource *usedAbsent = nullptr;
   bool ownMemory = false; /* runtime_memory_create() does it */

   /* Host-visible storage, and images of the driver's own */
   std::vector<Chunk *> chunks;
   Chunk *currentChunk = nullptr;       // transient and driver-internal uploads
   Chunk *currentStaticChunk = nullptr; // DEFAULT/IMMUTABLE buffer storage
   Chunk *idleChunks = nullptr;
   uint32_t idleChunkCount = 0; // Free pooled chunks, excluding the current reserve.
   Chunk *idleDedicated[29]{}; // Four size classes per doubling, 256 KiB through 32 MiB
   VkDeviceSize idleDedicatedBytes = 0;
   SlabClass slabs[36]; // By slot size, four per doubling, 256 bytes through 256 KiB
   VkDeviceSize slabBytes = 0, idleSlabBytes = 0, peakSlabBytes = 0;
   int resourceSliceReusePolicy = -1; /* process-scoped A/B control, read once */
   uint64_t renames = 0, renameAllocations = 0; /* new storage for buffers; slabs created for it */
   RetirementBucket retirements[RETIREMENT_BUCKETS]; /* by sequence */
   uint64_t retiredSeq = 0; /* the buckets of all sequences up to here were visited */
   std::list<Deferred> deferred;
   std::list<Deferred> freeDeferred;
   size_t deferredReserved = 0;
   bool unqueuedDeferredHandles = false;
   std::vector<View *> views; /* includes views caching rotated swapchain images */
   Resource *resources = nullptr;
   uint64_t periodicTrimSequence = 0;
   std::vector<VkImage> sharedImages; /* acquired this recording; release before submission */
   uint32_t writtenAllocations[16] = {};
   UINT writtenCount = 0;

   /* Bound state */
   StageBindings stage[STAGE_COUNT];
   View *computeUav[D3D_UAV_SLOTS] = {};
   View *graphicsUav[D3D_UAV_SLOTS] = {};
   ElementLayout *inputLayout = nullptr;
   VertexBinding vb[16];
   uint32_t vertexSlots = 0; /* streams the emitted input layout reads */
   VertexBufferBindings emittedVB;
   VkBuffer emittedIB = VK_NULL_HANDLE;
   VkDeviceSize emittedIBOffset = 0;
   VkIndexType emittedIBType = VK_INDEX_TYPE_UINT16;
   Resource *soTargets[4] = {};
   Resource *indexBuffer = nullptr;
   DXGI_FORMAT indexFormat = DXGI_FORMAT_R16_UINT;
   UINT indexOffset = 0;
   D3D10_DDI_PRIMITIVE_TOPOLOGY topology = D3D10_DDI_PRIMITIVE_TOPOLOGY_UNDEFINED;
   BlendState *blend = nullptr;
   float blendFactor[4] = {1, 1, 1, 1};
   UINT sampleMask = 0xffffffff;
   DepthStencilState *depthStencil = nullptr;
   UINT stencilRef = 0;
   RasterizerState *rasterizer = nullptr;
   View *rtv[D3D10_DDI_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
   View *dsv = nullptr;
   UINT viewportCount = 0;
   D3D10_DDI_VIEWPORT viewports[16] = {};
   UINT scissorCount = 0;
   D3D10_DDI_RECT scissors[16] = {};
   uint32_t dirty = DIRTY_ALL;
   uint64_t vsKey = 0, psKey = 0; /* of the variants which are bound */
   SampleState emittedSamples;
   uint32_t renderWidth = 0, renderHeight = 0;
   uint32_t boundColorCount = 0;
   VkSampleCountFlagBits renderSamples = VK_SAMPLE_COUNT_1_BIT;
   bool renderCenteredSamples = false;
   VkDescriptorSet textureSet = VK_NULL_HANDLE, texelBufferSet = VK_NULL_HANDLE;
   PendingClears pendingClears;
   QueryCounter queries[QUERY_TYPES];
   VkSampler defaultSampler = VK_NULL_HANDLE;
   uint32_t defaultSamplerHandle = 0;
   uint64_t writeSerial = 1, barrierSerial = 0, bufferWriteSerial = 0;

   FrameStats stats;
   FrameCounters frame;
   uint64_t firstCommandQpc = 0;

   /* Unless there was other work since the last barrier: what the copies
    * behind it write and read, see tgd3d_copy.cpp. */
   uint32_t copiesSinceBarrier = 0;
   bool copiesHere = false; /* NVK has recorded none of them */
   CopyRange copiesTo[12], copiesFrom[12];

   NativeHardware hardware{};

   /* Has a recording begun? It is in one of these, or partly in each. */
   bool recording() const { return cmd || commands.next; }
   /* Sequence the command buffer being recorded will signal. */
   uint64_t recordingSeq() const { return submitted + 1; }
   uint64_t lastSeq() const { return cmdHasWork ? recordingSeq() : submitted; }
   uint64_t completed();
   void setError(HRESULT hr, const char *file, int line);
};

#define TG_ERROR(dev, hr) (dev)->setError((hr), __FILE__, __LINE__)

struct RemovalOnlyErrorScope {
   Device *dev;
   bool previous;
   explicit RemovalOnlyErrorScope(Device *dev)
      : dev(dev), previous(dev->removalOnlyErrors) { dev->removalOnlyErrors = true; }
   ~RemovalOnlyErrorScope() { dev->removalOnlyErrors = previous; }
   RemovalOnlyErrorScope(const RemovalOnlyErrorScope &) = delete;
   RemovalOnlyErrorScope &operator=(const RemovalOnlyErrorScope &) = delete;
};

static inline Device *D(D3D10DDI_HDEVICE h) { return static_cast<DeviceSlot *>(h.pDrvPrivate)->state; }
static inline Device *DD(DXGI_DDI_HDEVICE h) { return reinterpret_cast<DeviceSlot *>(h)->state; }

struct AmortizedToken {
   PFND3D11DDI_PERFORM_AMORTIZED_PROCESSING_CB callback = nullptr;
   D3D10DDI_HRTCORELAYER coreLayer = {};
};

AmortizedToken amortized_begin(Device *dev, const DeviceDdiMutex::Grant *by);
void amortized_finish(Device *dev, AmortizedToken token);

/* Holds the lock of the device during a call into the driver, if there is one. */
inline DeviceDdiMutex::Grant no_device_grant{{nullptr}, {false}, {DeviceDdiMutex::INSIDE_FOR_MORE}};
void ddi_leave_slow(Device *dev, DeviceDdiMutex::Grant *by);
struct DeviceDdiScope {
   Device *dev;
   DeviceDdiMutex::Grant *by;
   explicit DeviceDdiScope(Device *value) : dev(value), by(value ? value->ddiMutex.enter() : &no_device_grant) {}
   DeviceDdiScope(Device *value, DeviceDdiMutex::Grant *entered) : dev(value), by(entered) {}
   ~DeviceDdiScope()
   {
      if (!DeviceDdiMutex::leave_by_grant(by))
         ddi_leave_slow(dev, by);
   }
   DeviceDdiScope(const DeviceDdiScope &) = delete;
   DeviceDdiScope &operator=(const DeviceDdiScope &) = delete;
};

inline Device *ddi_scope_device(D3D10DDI_HDEVICE h)
{
   return h.pDrvPrivate ? D(h) : nullptr;
}

template<typename Args> inline auto ddi_scope_device(Args *args) -> decltype(DD(args->hDevice))
{
   return args && args->hDevice ? DD(args->hDevice) : nullptr;
}

template<typename Signature, Signature function> struct DeviceDdiEntry;
template<typename Result, typename First, typename... Rest,
         Result (APIENTRY *function)(First, Rest...)>
struct DeviceDdiEntry<Result (APIENTRY *)(First, Rest...), function> {
   template<Device *(*resolve)(First)> static Result APIENTRY call(First first, Rest... rest) {
      DeviceDdiScope scope(resolve(first));
      return function(first, rest...);
   }
};

/* Leave CalcPrivate* free-threaded. Device destruction owns its lock inside
 * release_device so the scope ends before the mutex itself is destroyed. */
#define TGD3D_WRAPPED_FN(table, member, function, resolve) \
   DeviceDdiEntry<decltype((table)->member), static_cast<decltype((table)->member)>(function)>::template call<resolve>
#define TGD3D_DEVICE_ENTRY(table, member, function) \
   (table)->member = TGD3D_WRAPPED_FN(table, member, function, ddi_scope_device)

/* Who calls the functions of a table: the runtime, or the Direct3D 9 layer and
 * the DDI11 shims, which hold the lock already. */
enum class CommonDdi { Runtime, Locked };
#define TGD3D_COMMON_ENTRY(table, member, function, mode) \
   (table)->member = (mode) == CommonDdi::Locked ? (function) : TGD3D_WRAPPED_FN(table, member, function, ddi_scope_device)
static inline Resource *R(D3D10DDI_HRESOURCE h) { return static_cast<Resource *>(h.pDrvPrivate); }
static inline bool runtime_private_allocations(const Device *dev)
{
   return dev->nvk && dev->interfaceVersion >= D3D11_1_DDI_INTERFACE_VERSION;
}

/* How graphics shaders find their resources, a part of their identity. */
static inline uint32_t binding_model(const Device *dev)
{
   return dev->vk.Binding.owner ? 1 + dev->directSrvs : 0;
}
/* Handles of a stage: the samplers, last one first, then the SRVs, so that
 * the slots used most are neighbours and get written together. */
static inline uint32_t direct_sampler_binding(const Device *dev, uint32_t stage, uint32_t slot)
{
   return stage * (D3D_SAMPLER_SLOTS + dev->directSrvs) + D3D_SAMPLER_SLOTS - 1 - slot;
}
static inline uint32_t direct_srv_binding(const Device *dev, uint32_t stage, uint32_t slot)
{
   return stage * (D3D_SAMPLER_SLOTS + dev->directSrvs) + D3D_SAMPLER_SLOTS + slot;
}
/* Binding of an SRV slot without a handle in SET_TBUF. */
static inline uint32_t indirect_srv_binding(uint32_t stage, uint32_t slot, bool buffer)
{
   return (2 * stage + !buffer) * D3D_SRV_SLOTS + slot;
}
static constexpr uint32_t dirty_shader(uint32_t stage)
{
   static_assert(DIRTY_SHADERS >> DIRTY_SHADERS_SHIFT == (1u << GRAPHICS_STAGE_COUNT) - 1);
   return 1u << (DIRTY_SHADERS_SHIFT + stage);
}
static constexpr uint32_t dirty_constants(uint32_t stage)
{
   static_assert(DIRTY_CONSTANTS >> DIRTY_CONSTANTS_SHIFT == (1u << GRAPHICS_STAGE_COUNT) - 1);
   return 1u << (DIRTY_CONSTANTS_SHIFT + stage);
}
static constexpr uint32_t dirty_textures(uint32_t stage)
{
   static_assert(DIRTY_TEXTURES >> DIRTY_TEXTURES_SHIFT == (1u << GRAPHICS_STAGE_COUNT) - 1);
   return 1u << (DIRTY_TEXTURES_SHIFT + stage);
}
/* Slots of a stage hold other constant buffers or other storage of them. */
static inline void constants_changed(Device *dev, uint32_t stage, uint32_t slots)
{
   StageBindings &s = dev->stage[stage];
   s.cbDirty |= slots;
   /* Other slots matter once a shader which reads them gets bound. */
   if (stage < GRAPHICS_STAGE_COUNT && s.shader && (s.shader->cbMask & slots))
      dev->dirty |= dirty_constants(stage);
}
/* All views and samplers have to be looked at again before the next draw. */
static inline void textures_changed(Device *dev)
{
   for (auto &stage : dev->stage)
      stage.textures_changed();
   dev->dirty |= DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS;
}

/* tgd3d_device.cpp */
void device_fill_table(D3D10DDI_DEVICEFUNCS *table);
/* Typed bridge under development; not advertised until all required modern
 * device and DXGI operations have been implemented and checked. */
void device_fill_table11(D3D11_1DDI_DEVICEFUNCS *table);
void device_fill_table13(D3DWDDM1_3DDI_DEVICEFUNCS *table);
void device_fill_table20(D3DWDDM2_0DDI_DEVICEFUNCS *table);
SIZE_T APIENTRY CalcPrivateDeviceSize(D3D10DDI_HADAPTER, const D3D10DDIARG_CALCPRIVATEDEVICESIZE *);
HRESULT initialize_graphics_device(Device *dev, bool use_runtime_queue, bool allow_independent);
void release_device(DeviceSlot *slot);
void release_device(DeviceSlot *slot, void (*releaseChildren)(void *), void *owner);
HRESULT APIENTRY CreateDevice(D3D10DDI_HADAPTER, D3D10DDIARG_CREATEDEVICE *);
void mark_amortized_processing(Device *dev);

/* tgd3d_cmd.cpp: command recording, submission and the queue fence */
/* Begins a recording if there is none. False if nothing can be recorded. With
 * `nvk` its command buffer is the first to get something. */
bool open_recording(Device *dev, bool nvk = false);
VkCommandBuffer cmd_begin(Device *dev, ImageStorage *write = nullptr);
bool prepare_image_writes(Device *dev, const ImageStorage *const *images, UINT count);
VkCommandBuffer cmd_draw(Device *dev);        /* mark subsequent recording without inserting another barrier */
bool cmd_mark(Device *dev);                   /* the same if it is not settled that NVK records what comes next */
VkCommandBuffer cmd_nvk(Device *dev);         /* NVK's command buffer behind everything which is recorded so far */
void end_rendering(Device *dev);
void bindings_reset(Device *dev); /* the command buffer has none of the state for draws */
HRESULT flush(Device *dev, bool waitForSpace);
HRESULT flush_present(Device *dev, uint64_t *submitEnd = nullptr);
void trace_frame(Device *dev, HRESULT result);
void command_barrier(Device *dev);
HRESULT wait_sequence(Device *dev, uint64_t seq, tgd3d_wait_reason reason);
bool cleanup_idle(Device *dev);
bool sequence_done(Device *dev, uint64_t seq);
HRESULT memory_result(Device *dev, VkResult result); /* resource_result() for memory and mappings */
void retire(Device *dev, bool force = false);
HRESULT sync_create(Device *dev);
void sync_destroy(Device *dev);
HRESULT cmd_create(Device *dev);
void cmd_destroy(Device *dev);
bool reserve_deferred(Device *dev, size_t count = 1);
void unreserve_deferred(Device *dev, size_t count = 1);
struct DeferredReserveScope {
   Device *dev = nullptr;
   size_t count = 0;
   bool reserved = false;
   DeferredReserveScope(Device *d, size_t n = 1)
      : dev(d), count(n), reserved(d && (!n || reserve_deferred(d, n))) {}
   ~DeferredReserveScope() {
      if (reserved && count)
         unreserve_deferred(dev, count);
   }
   DeferredReserveScope(const DeferredReserveScope &) = delete;
   DeferredReserveScope &operator=(const DeferredReserveScope &) = delete;
   bool ok() const { return reserved; }
   void commit() { reserved = false; }
};
void defer(Device *dev, DeferredType type, uint64_t handle, uint64_t seq,
           VkImage image = VK_NULL_HANDLE);
void image_use(Device *dev, ImageStorage &storage, bool write);
void buffer_written(Device *dev);
void barrier_for_read(Device *dev, uint64_t writeSerial);
void flush_pending_clears(Device *dev, const View *except_bound);
/* What a pass of its own needs, whoever records it: everything before is over,
 * it can write one image, and read another if there is one. */
bool prepare_own_pass(Device *dev, ImageStorage &write, ImageStorage *read = nullptr);

/* Clears a view before whatever is next: in the open pass, or as what the next
 * one begins with. */
void clear_view(Device *dev, View *view, VkImageAspectFlags aspects, const VkClearValue &value);
/* The same for these rectangles of it, or for everything without any. False,
 * and nothing has happened, unless the open pass draws into all of that. */
bool clear_in_pass(Device *dev, View *view, VkImageAspectFlags aspects, const VkClearValue &value,
                   const D3D10_DDI_RECT *rects, UINT count);
/* The open pass is going to write its depth buffer. False if it is over now,
 * since draws have read that. */
bool depth_written(Device *dev);
void APIENTRY ClearView11(D3D10DDI_HDEVICE, D3D11DDI_HANDLETYPE, void *,
                          const FLOAT[4], const D3D10_DDI_RECT *, UINT);
void clear_depth_stencil_rects(Device *, View *, UINT, FLOAT, UINT8, const D3D10_DDI_RECT *, UINT);

/* tgd3d_copy.cpp: each of them waits for what it depends on. False if it is not
 * recorded, which only the loss of the device or of memory is a reason for.
 * What an image is copied to and from has to be given twice, since other images
 * can have the same memory. The offsets of a region count from the beginning of
 * the buffer. */
CopyRange bytes_of(const Slice &slice, VkDeviceSize begin, VkDeviceSize bytes);
CopyRange texels_of(const Resource *res, UINT sub, const VkOffset3D &at, const VkExtent3D &size);
bool copy_bytes(Device *dev, const Slice &to, VkDeviceSize at, const Slice &from, VkDeviceSize source, VkDeviceSize bytes);
bool fill_bytes(Device *dev, const Slice &slice, VkDeviceSize at, VkDeviceSize bytes, uint32_t value);
bool copy_to_image(Device *dev, ImageStorage &image, const Slice &slice, const VkBufferImageCopy &region, const CopyRange &to,
                   const CopyRange &from);
bool copy_from_image(Device *dev, const Slice &slice, ImageStorage &image, const VkBufferImageCopy &region, const CopyRange &to,
                     const CopyRange &from);
bool copy_image(Device *dev, ImageStorage &target, ImageStorage &source, const VkImageCopy &region, const CopyRange &to,
                const CopyRange &from);

/* tgd3d_upload.cpp */
HRESULT slice_alloc(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *slice);
HRESULT slice_alloc_lasting(Device *dev, VkDeviceSize size, VkDeviceSize alignment, Slice *slice);
HRESULT resource_slice_alloc(Resource *res, Slice *slice);
HRESULT process_slice_alloc(Device *dev, VkDeviceSize size, Slice *slice);
/* For an image which needs this much. S_FALSE if NVK has to allocate it. */
HRESULT image_slice_alloc(Device *dev, const nvk_tgd3d_native_memory &need, Slice *slice);
bool slab_exchange(Device *dev, Slice *slice, uint64_t lastUse);
HRESULT slice_map(Device *dev, Slice slice);
void slice_unmap(Device *dev, Slice slice);
void slice_hold(Slice slice); /* one more owner; each releases it */
void slice_release(Device *dev, Slice slice, uint64_t lastUse);
void slices_retire(Device *dev, uint64_t done);
void upload_destroy(Device *dev);
void upload_trim(Device *dev);
/* What NVK calls the memory of a slice, for those of its commands which want a
 * buffer. Null if there cannot be one: then the device is lost. */
VkBuffer chunk_buffer(Device *dev, Chunk *chunk);
static inline VkBuffer slice_buffer(Device *dev, const Slice &slice)
{
   return slice.chunk->buffer ? slice.chunk->buffer : chunk_buffer(dev, slice.chunk);
}

/* tgd3d_resource.cpp */
HRESULT resource_result(VkResult result);
void resource_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
/* `flags` are those of D3D11_1DDI_COPY_FLAGS. */
void update_subresource(Device *dev, Resource *res, UINT sub, const D3D10_DDI_BOX *box, const void *data,
                        UINT row_pitch, UINT depth_pitch, UINT flags);
void create_resource_with_stride(D3D10DDI_HDEVICE, const D3D10DDIARG_CREATERESOURCE *,
                                 D3D10DDI_HRESOURCE, D3D10DDI_HRTRESOURCE, UINT stride);
void resource_creation_error(Device *dev, HRESULT hr, DXGI_DDI_PRIMARY_DESC *primary = nullptr);
VkImageView view_get(View *view, bool arrayed = false);
VkBufferView view_get_buffer(View *view);
/* The handle of an SRV for a shader which declares this kind of resource. An
 * empty or mismatched slot reads zero, as Direct3D defines. False on failure. */
bool view_find_handle(View *view, uint8_t kind, uint32_t *handle);
static inline bool view_get_handle(View *view, uint8_t kind, uint32_t *handle)
{
   if (view && view->handle && view->handleKind == kind && view->handleImage == view->res->storage.image) {
      *handle = view->handle;
      return true;
   }
   return view_find_handle(view, kind, handle);
}
void create_depth_stencil_view(Device *dev, const D3D10DDIARG_CREATEDEPTHSTENCILVIEW *args,
                               void *memory, UINT flags);
void resource_unbind(Device *dev, Resource *res);
RuntimeResource *resource_runtime(const Resource *res);
bool resource_is_offered(const Resource *res);
void buffer_use(Device *dev, Resource *res, bool write = false);
HRESULT image_create(Device *dev, Resource *res);
void storage_destroy(Device *dev, ImageStorage &storage, bool immediate);

/* tgd3d_state.cpp */
void state_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
void set_constant_buffers(Device *dev, Stage stage, UINT start, UINT count,
                          const D3D10DDI_HRESOURCE *buffers,
                          const UINT *first = nullptr, const UINT *sizes = nullptr);
UINT srvs_extend(Device *, Stage, UINT start, UINT count, const D3D10DDI_HSHADERRESOURCEVIEW *);
void set_shader_resources(Device *, Stage, UINT, UINT, const D3D10DDI_HSHADERRESOURCEVIEW *);
void set_samplers(Device *, Stage, UINT, UINT, const D3D10DDI_HSAMPLER *);
bool blend_uses_dual_source_slow(const BlendState &state);
inline bool blend_uses_dual_source(const BlendState *state)
{
   return state && (state->dualSourceEncoded ? state->dualSource : blend_uses_dual_source_slow(*state));
}

/* tgd3d_shader.cpp */
void shader_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
// Constructs at caller-owned storage on success; failure leaves no live Shader.
HRESULT create_legacy9_shader(Device *dev, const std::shared_ptr<const legacy9::ShaderSource> &source, Shader *storage);
VkShaderEXT shader_variant(Shader *shader, uint64_t key, const std::shared_ptr<const StreamOutput> &capture = {});
/* The same without capture, faster for the variant which nearly always is the one. */
static inline VkShaderEXT first_shader_variant(Shader *shader, uint64_t key)
{
   if (!shader->variants.empty() && shader->variants[0].key == key && !shader->variants[0].capture &&
       shader->variants[0].shader && SUCCEEDED(shader->error) && SUCCEEDED(shader->dev->lost))
      return shader->variants[0].shader;
   return shader_variant(shader, key);
}
void create_shader11(D3D10DDI_HDEVICE, const UINT *, D3D10DDI_HSHADER, Stage,
                     const D3D11_1DDIARG_STAGE_IO_SIGNATURES *, const D3D11_1DDIARG_SIGNATURE_ENTRY2 *patch = nullptr,
                     UINT patchCount = 0, const D3D11DDIARG_CREATEGEOMETRYSHADERWITHSTREAMOUTPUT *so = nullptr);
void set_graphics_shader(D3D10DDI_HDEVICE, D3D10DDI_HSHADER, Stage);
struct GraphicsShaderShortcut;
VkResult create_shader_cached(Device *dev, const VkShaderCreateInfoEXT &info, VkShaderEXT *shader,
                              const Shader *compute = nullptr, const GraphicsShaderShortcut *shortcut = nullptr,
                              ShaderProgramRequest *program = nullptr);
/* How many threads may compile for a device; 0 if none can or shall. `allowed`
 * tells whether application and runtime let the driver have threads. */
uint32_t shader_compiler_threads(const Adapter *adapter, bool allowed);
/* The handle of a program which has none yet. Compiles it unless a thread is
 * already about to finish it. */
VkResult finish_shader_program(Device *dev, ShaderProgram *program, VkShaderEXT *shader);
/* Before the layouts go with which the program was created. */
void detach_shader_program(Device *dev, ShaderProgram *program);
void release_shader_program(Device *dev, ShaderProgram *program, uint64_t sequence);
void retire_shader_programs(Device *dev, uint64_t completed);
/* No thread is inside the Vulkan driver any more. False if one never comes out
 * because the process is ending. */
bool seal_shader_programs(Device *dev);
void destroy_shader_programs(Device *dev); /* only after the existing idle proof */

/* tgd3d_draw.cpp */
void draw_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
bool gm_draw_entries(const Device *dev, D3D10DDI_DEVICEFUNCS *table, CommonDdi mode);

/* The common tables in ddi11 are cached across devices. Only modify the
 * final per-device copy, after negotiation and under the same DDI lock. */
template<class Table>
inline void select_gm_draws(const Device *dev, Table *out, CommonDdi mode = CommonDdi::Runtime)
{
   D3D10DDI_DEVICEFUNCS gm = {};
   if (gm_draw_entries(dev, &gm, mode)) {
      out->pfnDraw = gm.pfnDraw;
      out->pfnDrawIndexed = gm.pfnDrawIndexed;
      out->pfnDrawInstanced = gm.pfnDrawInstanced;
      out->pfnDrawIndexedInstanced = gm.pfnDrawIndexedInstanced;
   }
}
HRESULT constants_replace(Device *dev, uint32_t stage, uint32_t slot, Resource *res, const void *data, uint32_t bytes);
void texture_replace(Device *dev, uint32_t stage, uint32_t slot, View *view, uint32_t samplerSlot, Sampler *sampler);
void APIENTRY DrawIndirect11(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE args, UINT offset);
void APIENTRY DrawIndexedIndirect11(D3D10DDI_HDEVICE device, D3D10DDI_HRESOURCE args, UINT offset);
HRESULT device_layouts_create(Device *dev);
void device_layouts_destroy(Device *dev);
VkDescriptorSet descriptor_set_alloc(Device *dev, uint32_t set);
VkDescriptorSet alloc_descriptor_snapshot(Device *dev, VkDescriptorSetLayout layout);
bool srv_matches(uint8_t kind, const View *view);
static inline bool srv_arrayed(uint8_t kind)
{
   return kind == 4 || kind == 6 || kind == 8 || kind == 10;
}
void APIENTRY CreateComputeShader(D3D10DDI_HDEVICE, const UINT *, D3D10DDI_HSHADER, D3D10DDI_HRTSHADER);
void APIENTRY CsSetShader(D3D10DDI_HDEVICE, D3D10DDI_HSHADER);
void APIENTRY CsSetShaderResources(D3D10DDI_HDEVICE, UINT, UINT, const D3D10DDI_HSHADERRESOURCEVIEW *);
void APIENTRY CsSetSamplers(D3D10DDI_HDEVICE, UINT, UINT, const D3D10DDI_HSAMPLER *);
void APIENTRY CsSetUavs(D3D10DDI_HDEVICE, UINT, UINT, const D3D11DDI_HUNORDEREDACCESSVIEW *, const UINT *);
bool set_uavs(Device *, View **slots, UINT start, UINT count, const D3D11DDI_HUNORDEREDACCESSVIEW *, const UINT *);
bool bind_graphics_uavs(Device *, VkCommandBuffer);
void APIENTRY Dispatch11(D3D10DDI_HDEVICE, UINT, UINT, UINT);
void APIENTRY DispatchIndirect11(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, UINT);
void APIENTRY ClearUavUint11(D3D10DDI_HDEVICE, D3D11DDI_HUNORDEREDACCESSVIEW, const UINT[4]);
void APIENTRY CopyStructureCount11(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, UINT, D3D11DDI_HUNORDEREDACCESSVIEW);
void APIENTRY CreateUav11(D3D10DDI_HDEVICE, const D3D11DDIARG_CREATEUNORDEREDACCESSVIEW *,
                          D3D11DDI_HUNORDEREDACCESSVIEW, D3D11DDI_HRTUNORDEREDACCESSVIEW);
void APIENTRY DestroyUav11(D3D10DDI_HDEVICE, D3D11DDI_HUNORDEREDACCESSVIEW);
void create_buffer_srv11(Device *, Resource *, void *memory, UINT first, UINT count, DXGI_FORMAT, UINT flags);

/* tgd3d_query.cpp */
void query_fill_table(D3D10DDI_DEVICEFUNCS *table, CommonDdi mode = CommonDdi::Runtime);
void queries_trim(Device *dev);
void queries_destroy(Device *dev);
/* Has the right Vulkan queries open for a draw in the open render pass. */
void queries_update(Device *dev);
/* Before the render pass ends. */
void queries_stop(Device *dev);
/* Around a dispatch, which is outside of render passes. */
void queries_dispatch(Device *dev, bool begin);
bool capture_indirect_invocations(Device *, VkCommandBuffer, Resource *arguments, UINT offset, UINT groupSize);

/* tgd3d_dxgi.cpp */
void dxgi_fill_table(DXGI1_1_DDI_BASE_FUNCTIONS *table, bool has_resolve);
/* Video integration is not advertised until its runtime/resources are ready. */
void video_fill_table(D3D11_1DDI_VIDEODEVICEFUNCS *table);
HRESULT video_clear_output_view(Device *dev, void *handle, const FLOAT color[4],
                               const D3D10_DDI_RECT *rects, UINT count);
void video_adapter_init(Adapter *adapter);
bool video_device_supported(const Device *dev);
bool video_device_destroy(Device *dev);
/* Versioned presentation tables, paired with the matching device ABI. */
void dxgi_fill_presentation13(DXGI1_3_DDI_BASE_FUNCTIONS *table);
void dxgi_fill_presentation12(DXGI1_2_DDI_BASE_FUNCTIONS *table, bool has_mpo);
void dxgi_fill_presentation14(DXGI1_4_DDI_BASE_FUNCTIONS *table);
void dxgi_fill_residency13(DXGI1_3_DDI_BASE_FUNCTIONS *table);
void dxgi_fill_residency12(DXGI1_2_DDI_BASE_FUNCTIONS *table);
HRESULT APIENTRY TrimResidencySet(DXGI_DDI_ARG_TRIMRESIDENCYSET *args);
HRESULT trim_memory(Device *dev);
uint64_t resource_last_use(const Resource *res);
bool direct_flip_compatible(Device *dev, const Resource *source, const Resource *target);
HRESULT rotated_blit(Device *dev, const DXGI_DDI_ARG_BLT *args, const RECT *source = nullptr);
/* These two are passes which tgd3d records itself. S_FALSE if NVK has to do it;
 * then no texel has changed. The first one filters if the size changes. */
HRESULT native_color_blit(Device *dev, Resource *dst, UINT dstSub, const RECT &target,
                          Resource *src, UINT srcSub, const RECT &source);
HRESULT native_mips(Device *dev, const View *view);
HRESULT blit_bgra_targets(Device *dev, Resource *dst, UINT dstSub, const RECT &target,
                          Resource *src, UINT srcSub, const RECT &source);
void blit_destroy(Device *dev);
#ifdef TGD3D_RED_PRIMARY_CONTROL
HRESULT red_primary_clear(Device *dev, Resource *res, UINT subresource);
#endif

/* tgd3d_runtime.cpp: runtime-owned WDDM allocations */
using RuntimeSharedDescription = tg_gpu_shared_description;
HRESULT runtime_shared_tiled_validate(Device *dev, const Resource *res);
HRESULT runtime_shared_tiled_create(Device *dev, const Resource *res,
   const VkImageCreateInfo &image, const VkMemoryRequirements &requirements, RuntimeResource **out);
HRESULT runtime_shared_tiled_check(Device *dev, const RuntimeResource *owner,
   const VkImageCreateInfo &image, const VkMemoryRequirements &requirements);
bool runtime_is_tiled_shared(const RuntimeResource *owner);
UINT runtime_shared_layers(const RuntimeResource *owner);
HRESULT runtime_device_create(Device *dev);
void runtime_copy_callbacks(D3DDDI_DEVICECALLBACKS *out, const D3DDDI_DEVICECALLBACKS *in);
void runtime_device_destroy(Device *dev);
HRESULT runtime_private_create(Device *dev, D3D10DDI_HRTRESOURCE resource,
                                uint64_t bytes, RuntimeResource **out);
/* An allocation at an address of its own, resident, for page table entries of
 * this kind. The GPU can use it from the next submission on, and the CPU after
 * runtime_memory_map(). NVK has nothing to do with it. S_FALSE if it is to do
 * that instead: always if runtime_memory_usable() was false for
 * Device::ownMemory, and from the first time on that the system refuses to do
 * it like this. */
bool runtime_memory_usable(const Device *dev);
HRESULT runtime_memory_create(Device *dev, uint64_t bytes, uint64_t alignment, uint32_t kind, RuntimeResource **out);
uint64_t runtime_memory_address(const RuntimeResource *resource);
HRESULT runtime_memory_map(RuntimeResource *resource, uint8_t **cpu);
bool runtime_requires_resource_lifetime(const RuntimeResource *resource);
bool runtime_is_offered(const RuntimeResource *resource);
HRESULT runtime_make_resident(Device *dev, RuntimeResource *resource);
HRESULT runtime_evict(RuntimeResource *resource, uint64_t *bytes, uint64_t *remaining_budget = nullptr);
/* The recording uses the allocation, which was evicted or offered before if it
 * is absent now. prepare_resource_residency() restores all of those before the
 * recording is submitted; it fails for one which is still offered. */
void runtime_use(Device *dev, RuntimeResource *resource);
struct ResidencyRestore {
   uint64_t allocations = 0;
   uint64_t ticks = 0;
};
HRESULT prepare_resource_residency(Device *dev, ResidencyRestore *restore = nullptr);
/* Lets the GPU wait for Device::pagingWanted before anything which comes next,
 * in particular the submission or Present which is about to follow. */
HRESULT gate_paging(Device *dev);
HRESULT trim_residency_for_allocation(Device *dev, RuntimeResource *exclude,
                                     uint64_t requested, uint64_t *released);
HRESULT runtime_offer(Device *dev, RuntimeResource *const *resources, UINT count,
                       D3DDDI_OFFER_PRIORITY priority);
HRESULT runtime_reclaim(Device *dev, RuntimeResource *const *resources, UINT count, BOOL *discarded);
HRESULT runtime_primary_create(Device *dev, const D3D10DDIARG_CREATERESOURCE *desc,
                               D3D10DDI_HRTRESOURCE runtime, RuntimeResource **out,
                               UINT *width, UINT *height, UINT *pitch);
bool runtime_linear_back_buffer(const Device *dev, const D3D10DDIARG_CREATERESOURCE *desc);
HRESULT runtime_shared_create(Device *dev, const D3D10DDIARG_CREATERESOURCE *desc,
                              D3D10DDI_HRTRESOURCE runtime, RuntimeResource **out, UINT *pitch);
HRESULT runtime_shared_open(Device *dev, const D3D10DDIARG_OPENRESOURCE *args,
                            D3D10DDI_HRTRESOURCE runtime, RuntimeResource **out,
                            RuntimeSharedDescription *description);
/* Releases GPU mappings, then the runtime allocation. The caller has already
 * destroyed every Vulkan object that referenced the backing. */
HRESULT runtime_destroy(RuntimeResource *resource);
void park_image(Device *dev, ImageStorage &storage);
void release_parked_images(Device *dev);
void seal_runtime_owners(Device *dev);
HRESULT runtime_queue_prepare(Device *dev, wsi_win32_runtime *transport);
HRESULT runtime_queue_quiesce(Device *dev);
/* Words from Device::commands with room in front of them, as one submission to
 * the queue. They may change again when this has returned. */
VkResult runtime_queue_submit(Device *dev, uint32_t *words, uint32_t count);
HRESULT runtime_queue_finish(Device *dev);
HRESULT runtime_set_display_mode(RuntimeResource *resource, Device *dev, UINT subresource);
bool runtime_is_primary(const RuntimeResource *resource);
/* Immutable allocation geometry distinguishes DP identity from the panel's
 * 1280x720 column scan. No board-name inference in the common user-mode DLL. */
bool runtime_primary_external(const RuntimeResource *resource);
bool runtime_is_displayable(const RuntimeResource *resource);
bool runtime_primary_compatible(const RuntimeResource *source, const RuntimeResource *target);
D3DKMT_HANDLE runtime_allocation(const RuntimeResource *resource);
void runtime_rebind(RuntimeResource *resource, D3D10DDI_HRTRESOURCE runtime);
/* Binds `image` to the runtime allocation: NVK owner import, or a host
 * pointer in the test build. No pixels are copied on either path. */
HRESULT runtime_bind_image(Device *dev, RuntimeResource *resource, VkImage image,
                           VkDeviceMemory *memory, uint32_t *written_allocation = nullptr);
HRESULT runtime_bind_buffer(Device *dev, RuntimeResource *resource, VkBuffer buffer,
                            VkDeviceMemory *memory);

/* The recording uses the storage which the buffer or staging texture has now.
 * Every such use goes through here, and through image_use() for images: both
 * the lifetime of the storage and its residency depend on it. */
inline void buffer_use(Device *dev, Resource *res, bool write)
{
   res->sliceLastUse = dev->recordingSeq();
   if (write)
      res->sliceLastWrite = res->sliceLastUse;
   if (dev->residencyChanged)
      runtime_use(dev, resource_runtime(res));
}

/* image_use() for reading, which rarely has anything else to do. */
inline void image_read(Device *dev, ImageStorage &storage)
{
   if (storage.layoutReady && !storage.externalShared && !dev->residencyChanged)
      storage.lastUse = dev->recordingSeq();
   else
      image_use(dev, storage, false);
}

}

#endif
