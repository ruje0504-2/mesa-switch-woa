/* SPDX-License-Identifier: MIT */
#pragma once
#include "tgd3d_legacy9_fragment.h"
#include "tgd3d_legacy9_point.h"
#include "tgd3d_legacy9_clip.h"
#include "tgd3d.h"
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_buffer.h"
#include "tgd3d_legacy9_texture.h"
#include "tgd3d_legacy9_formats.h"
#include "tgd3d_legacy9_multisample.h"
#include "tgd3d_legacy9_registry.h"
#include "tgd3d_legacy9_diagnostics.h"
#include <d3d9.h>
#include <cstddef>
#include <memory>
#include <type_traits>
#include <unordered_set>
namespace tgd3d::legacy9 {

HRESULT APIENTRY get_caps(HANDLE adapter, const D3DDDIARG_GETCAPS *query);

constexpr UINT max_vertex_index = 0xfffff;
constexpr UINT max_primitives = 0xfffff;
constexpr UINT max_stream_stride = 0xffff;
constexpr UINT max_vertex_streams = 16;
constexpr UINT max_render_targets = 4;
// SDK d3dnthal.h: _NT_D3DPMISCCAPS_FOGINFVF. This driver/runtime-only
// capability is omitted from the public d3d9caps.h and required for SM2/3.
constexpr UINT caps_fog_in_fvf = 0x00002000u;

struct DrawState;
struct ShaderState;
struct Surface;
struct LegacyQuery;
struct LegacyDevice;
void draw_texture_changed(LegacyDevice *dev, UINT index);
// The values of a buffer are others now, if they do not come from registers.
// Those of a generated shader's Float buffer do not either.
void buffer_changed(LegacyDevice *dev, ShaderStage stage, ShaderBuffer bank);
void generated_floats_changed(LegacyDevice *dev, ShaderStage stage);

inline constexpr D3DDDIQUERYTYPE query_types[] = {
   D3DDDIQUERYTYPE_EVENT, D3DDDIQUERYTYPE_OCCLUSION,
   D3DDDIQUERYTYPE_TIMESTAMP, D3DDDIQUERYTYPE_TIMESTAMPDISJOINT, D3DDDIQUERYTYPE_TIMESTAMPFREQ,
};
inline UINT query_count(const VulkanCaps &caps) { return caps.timestampValidBits ? UINT(std::size(query_types)) : 2u; }

// What the previous draw handed over to the common device and the next one has
// to hand over again. Any DDI call leaves everything stale unless it is one of
// those which say themselves what they change, see marks_changes().
enum : uint32_t {
   STALE_TEXTURE = 1u, // Shifted by the sampler: a texture of the same kind, or its sampler or view.
   STALE_TEXTURES = (STALE_TEXTURE << legacy_sampler_count) - 1,
   STALE_VERTEX_CONSTANTS = 1u << legacy_sampler_count, // A buffer which the stage reads, see buffer_changed().
   STALE_PIXEL_CONSTANTS = STALE_VERTEX_CONSTANTS << 1,
   STALE_CONSTANTS = STALE_VERTEX_CONSTANTS | STALE_PIXEL_CONSTANTS,
   STALE_VERTEX_REGISTERS = STALE_PIXEL_CONSTANTS << 1, // Only what ShaderConstants::changed() tells.
   STALE_PIXEL_REGISTERS = STALE_VERTEX_REGISTERS << 1,
   STALE_REGISTERS = STALE_VERTEX_REGISTERS | STALE_PIXEL_REGISTERS,
   STALE_RASTERIZER = STALE_PIXEL_REGISTERS << 1, // With the scissor, which the viewport limits.
   STALE_DEPTH = STALE_RASTERIZER << 1,           // Depth and stencil.
   STALE_BLEND = STALE_DEPTH << 1,                // With the sample mask.
   STALE_VIEWPORT = STALE_BLEND << 1,             // With the depth range.
   STALE_OUTPUT = STALE_RASTERIZER | STALE_DEPTH | STALE_BLEND | STALE_VIEWPORT,
   STALE_STATE = STALE_TEXTURES | STALE_CONSTANTS | STALE_REGISTERS | STALE_OUTPUT,
   STALE_STREAMS = STALE_VIEWPORT << 1, // The vertex buffers: what they hold for the GPU and how they are bound.
   STALE_INDICES = STALE_STREAMS << 1, // The index buffer, for indexed draws.
   STALE_BUFFERS = STALE_STREAMS | STALE_INDICES,
   STALE_PARTS = STALE_STATE | STALE_BUFFERS,
   STALE_SHADERS = STALE_INDICES << 1, // Which shaders the draw has and what feeds them, see switch_state().
   STALE_ALL = UINT32_MAX, // Also what has no part of its own, like targets and what check_state() looks at.
};
static_assert(STALE_SHADERS != 0 && (STALE_ALL & ~(STALE_PARTS | STALE_SHADERS)) != 0, "STALE_ALL has to be more than all parts");

// The calls between the draws of a frame. Each adds to `stale` what it changes
// for a draw, and nothing if it sets what is set already.
constexpr bool marks_changes(UINT slot)
{
#define TGD3D_SLOT(member) (offsetof(D3DDDI_DEVICEFUNCS, member) / sizeof(void *))
   constexpr size_t known[] = {
      TGD3D_SLOT(pfnDrawPrimitive), TGD3D_SLOT(pfnDrawIndexedPrimitive),
      TGD3D_SLOT(pfnDrawPrimitive2), TGD3D_SLOT(pfnDrawIndexedPrimitive2),
      TGD3D_SLOT(pfnSetStreamSource), TGD3D_SLOT(pfnSetStreamSourceUm), TGD3D_SLOT(pfnSetStreamSourceFreq),
      TGD3D_SLOT(pfnSetIndices), TGD3D_SLOT(pfnSetIndicesUm),
      TGD3D_SLOT(pfnLock), TGD3D_SLOT(pfnUnlock),
      TGD3D_SLOT(pfnSetVertexShaderConst), TGD3D_SLOT(pfnSetVertexShaderConstI), TGD3D_SLOT(pfnSetVertexShaderConstB),
      TGD3D_SLOT(pfnSetPixelShaderConst), TGD3D_SLOT(pfnSetPixelShaderConstI), TGD3D_SLOT(pfnSetPixelShaderConstB),
      TGD3D_SLOT(pfnSetVertexShaderFunc), TGD3D_SLOT(pfnSetPixelShader), TGD3D_SLOT(pfnSetVertexShaderDecl),
      TGD3D_SLOT(pfnSetTexture), TGD3D_SLOT(pfnSetTextureStageState), TGD3D_SLOT(pfnSetRenderState),
      TGD3D_SLOT(pfnSetViewport), TGD3D_SLOT(pfnSetZRange), TGD3D_SLOT(pfnSetScissorRect), TGD3D_SLOT(pfnSetClipPlane),
      TGD3D_SLOT(pfnSetRenderTarget), TGD3D_SLOT(pfnSetDepthStencil), TGD3D_SLOT(pfnUpdateWInfo),
      TGD3D_SLOT(pfnIssueQuery), TGD3D_SLOT(pfnGetQueryData),
   };
#undef TGD3D_SLOT
   for (size_t call : known)
      if (call == slot) return true;
   return false;
}

// How objects with a handle go. Calls in a queue know them by their address, see
// QueuedDevice: as long as one is on its way the memory is kept, so that no other
// object gets that address. This is rare. Nothing in here is private: the device
// must stay a standard-layout type, it is found by its slot.
struct KeptAddresses {
   struct Block { Block *next; };

   bool keep = false;
   Block *first = nullptr;

   KeptAddresses() = default;
   ~KeptAddresses() { release(); }
   KeptAddresses(const KeptAddresses &) = delete;
   KeptAddresses &operator=(const KeptAddresses &) = delete;

   void release()
   {
      while (Block *const block = first) {
         first = block->next;
         ::operator delete(block);
      }
   }
   // Whether the object with this handle is one of those which have gone.
   bool has(HANDLE handle) const
   {
      for (const Block *block = first; block; block = block->next)
         if (block == handle) return true;
      return false;
   }

   template<typename Object> void destroy(Object *object)
   {
      static_assert(sizeof(Object) >= sizeof(Block) && alignof(Object) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);
      if (!keep) {
         delete object;
         return;
      }
      object->~Object();
      first = new (static_cast<void *>(object)) Block{first};
   }
};

struct LegacyDevice {
   DeviceSlot slot{};
   D3D10DDI_DEVICEFUNCS graphics{};
   decltype(&constants_replace) replaceConstants = nullptr; // For shader registers, otherwise mapped like the rest.
   decltype(&texture_replace) replaceTexture = nullptr; // For textures and samplers, otherwise through `graphics`.
   HRESULT error = S_OK;
   bool queued = false; // Calls wait in a queue, see QueuedDevice.
   KeptAddresses addresses;
   uint32_t stale = STALE_ALL;
   PFND3DDDI_PRESENTCB present = nullptr;
   Surface *surfaces = nullptr;
   HandleIndex<Surface> surfaceIndex; // Addresses of `surfaces`, for handle lookup.
   std::array<Surface *, 8> late{}; // Buffers for do_late_chores().
   UINT lateCount = 0;
   std::unordered_set<LegacyQuery *> queries;
   std::array<Surface *, max_render_targets> targets{};
   std::array<UINT, max_render_targets> targetSubresources{};
   Surface *depthTarget = nullptr;
   std::array<Surface *, max_vertex_streams> vertexStreams{};
   Surface *indexStream = nullptr;
   std::array<Surface *, legacy_sampler_count> sampled{}; // PS 0..15, VS 16..19.
   uint32_t samplerBindingDirty[2]{};
   uint32_t projectedSamplers = 0; // D3DTTFF_PROJECTED; consumed by PS 1.1..1.3.
   FragmentParameters fragment;
   BumpParameters bump;
   PointParameters points;
   ClipParameters clip;
   // Projection-derived runtime state, updated even when W buffering is off.
   // Our advertised Z-buffer path does not consume this as a ZRange or fog input.
   D3DDDIARG_WINFO wInfo{1.f, 1.f};
   void bind_texture(UINT index, Surface *texture);
   DrawState *draw = nullptr;
   ShaderState *shaderState = nullptr;
   DiagnosticLog failures, accepted; // Refused DDIs and accepted draws, only while traced.
   UINT refusedLine = 0; // Where the current draw was refused, until reported.
   D3D10DDI_HDEVICE handle() { return {&slot}; }
   void begin() { error = slot.state->lost; }
};

// What a refused call asked for, where that tells its possible causes apart.
inline uint64_t failed_request(const D3DDDIARG_RENDERSTATE *args)
{
   return args ? uint64_t(args->State) << 32 | args->Value : 0;
}
inline uint64_t failed_request(const D3DDDIARG_TEXTURESTAGESTATE *args)
{
   return args ? uint64_t(args->Stage) << 48 | uint64_t(args->State) << 32 | args->Value : 0;
}
inline uint64_t failed_request(UINT stage, HANDLE) { return stage; } // SetTexture
inline uint64_t failed_request(const D3DDDIARG_LOCK *args)
{
   return args ? uint64_t(args->Flags.Value) << 32 | args->SubResourceIndex : 0;
}
template<typename Draw, typename... Rest>
auto failed_request(const Draw *args, Rest...) -> decltype(uint64_t(args->PrimitiveType))
{
   return args ? uint64_t(args->PrimitiveType) : 0;
}

inline Device *legacy_scope_device(HANDLE h)
{
   return h ? static_cast<LegacyDevice *>(h)->slot.state : nullptr;
}

inline uint64_t failed_request(...) { return 0; } // The table slot identifies the call.
void report_failure(HANDLE device, UINT slot, HRESULT result, uint64_t request);

// A runtime may drop a refused call without telling the application, so report
// it here, inside the DDI scope. A successful call costs one comparison.
template<typename Signature, Signature function, UINT slot> struct LegacyDdiEntry;
template<typename Result, typename... Args, Result (APIENTRY *function)(HANDLE, Args...), UINT slot>
struct LegacyDdiEntry<Result (APIENTRY *)(HANDLE, Args...), function, slot> {
   static Result APIENTRY call(HANDLE device, Args... args) {
      if constexpr (!marks_changes(slot))
         if (device) static_cast<LegacyDevice *>(device)->stale = STALE_ALL;
      if constexpr (std::is_void_v<Result>) {
         function(device, args...);
      } else {
         const Result result = function(device, args...);
         if (FAILED(result)) report_failure(device, slot, result, failed_request(args...));
         return result;
      }
   }
};

#define TGD3D_LEGACY9_ENTRY(table, member, function) \
   (table)->member = TGD3D_WRAPPED_FN(table, member, (::tgd3d::legacy9::LegacyDdiEntry<decltype((table)->member), \
      static_cast<decltype((table)->member)>(function), \
      offsetof(std::remove_pointer_t<decltype(table)>, member) / sizeof(void *)>::call), \
      ::tgd3d::legacy9::legacy_scope_device)

struct LegacyQuery {
   D3DDDIQUERYTYPE type;
   alignas(Query) BYTE storage[sizeof(Query)];
   D3D10DDI_HQUERY handle() { return {storage}; }
   Query *common() { return reinterpret_cast<Query *>(storage); }
   uint64_t issued = 0; // CallQueue::here() after the last call of IssueQuery.
};

inline LegacyQuery *find_query(LegacyDevice *dev, HANDLE handle)
{
   const auto found = dev->queries.find(static_cast<LegacyQuery *>(handle));
   return found != dev->queries.end() ? *found : nullptr;
}

struct LegacyColorView { alignas(View) BYTE bytes[sizeof(View)]; };

struct TextureLevel {
   UINT width, height, pitch, depth = 1, slicePitch = 0;
   std::unique_ptr<BYTE[]> owned;
   std::unique_ptr<LegacyColorView> colorView;
   BYTE *bytes = nullptr;
   RECT area{}, pendingUpload{};
   D3D10_DDI_BOX volumeArea{}, pendingVolumeUpload{};
   bool locked = false, write = false, cpuCurrent = true;
};

/* Of a surface with a QueuedDevice: what the application's thread knows of it,
 * while the driver may still have to come to that. */
struct QueuedSurface {
   char apart[64]; // From what the driver writes all the time.
   UINT width = 0;         // Of a buffer that may be locked while calls wait which read it, otherwise zero.
   UINT locks = 0;         // Outstanding ones.
   bool waiting = false;   // There is one, and it went into the queue.
   UINT stores = 0;        // Of a buffer, beyond the first.
   BYTE *newest = nullptr; // The one which it will have when the queue is empty.
   BYTE *spare = nullptr;  // Unused ones. Each begins with the address of the next.
   char apartToo[64];
   std::atomic<BYTE *> returned{nullptr}; // The same, from whoever makes the calls.

   QueuedSurface() = default;
   ~QueuedSurface() { drop(); }
   QueuedSurface(const QueuedSurface &) = delete;
   QueuedSurface &operator=(const QueuedSurface &) = delete;

   static size_t bytes(UINT width) { return std::max<size_t>(width, sizeof(BYTE *)); }
   void give_back(BYTE *store)
   {
      BYTE *next = returned.load(std::memory_order_relaxed);
      do std::memcpy(store, &next, sizeof(next));
      while (!returned.compare_exchange_weak(next, store, std::memory_order_release, std::memory_order_relaxed));
   }
   void keep(BYTE *store)
   {
      std::memcpy(store, &spare, sizeof(spare));
      spare = store;
   }
   BYTE *take()
   {
      if (!spare) spare = returned.exchange(nullptr, std::memory_order_acquire);
      BYTE *const store = spare;
      if (store) std::memcpy(&spare, store, sizeof(spare));
      return store;
   }
   /* All unused ones, while no call waits. */
   void drop()
   {
      while (BYTE *const store = take()) delete[] store;
      stores = 0;
   }
};

struct Surface {
   LegacyDevice *owner;
   Surface *next = nullptr, *previous = nullptr; // In LegacyDevice::surfaces.
   UINT width, height;
   UINT samples = 1;
   DXGI_FORMAT format;
   const ColorFormat *colorFormat = nullptr;
   std::unique_ptr<BYTE[]> ownedBytes;
   std::unique_ptr<TextureLevel[]> texture;
   // Private SRV storage for a draw which samples its own 2D attachment.
   std::unique_ptr<Surface> feedback;
   UINT levels = 0, lockedLevels = 0;
   bool needsTextureUpload = false, cube = false, volume = false, srgbReady = false;
   UINT textureDimension() const { return volume ? 2 : cube ? 1 : 0; }
   UINT subresources() const { return texture ? texture_subresource_count(levels, cube) : 1; }
   UINT indexSize = 0; // Zero for vertex buffers, two or four bytes for index buffers.
   BufferUploadState bufferUpload;
   IndexBoundsCache indexBounds;
   UINT lockedOffset = 0, lockedBytes = 0; // Of a buffer, with all of its locks.
   UINT furtherLocks = 0; // Of a locked buffer, beyond the first.
   bool mightDrawLocked = false, allowLockedDraw = false;
   // The application may write to the store while a draw reads other parts of
   // it, see QueuedDevice. The driver keeps to what the draw needs.
   bool concurrent = false;
   bool late = false; // It is in LegacyDevice::late,
   UINT lateAt = 0;   // and that goes on here.
   QueuedSurface queued;
   bool isBuffer() const { return format == DXGI_FORMAT_UNKNOWN; }
   BYTE *bufferData() const { return external ? external : ownedBytes.get(); }
   bool system, target, lockable, locked = false, write = false, hasShadow = false, shadowCurrent = false;
   bool externallyWritable = false;
   bool depthTarget = false, stencil = false;
   BYTE *external = nullptr;
   UINT externalPitch = 0;
   RECT lockedArea{};
   alignas(Resource) BYTE image[sizeof(Resource)];
   alignas(Resource) BYTE shadow[sizeof(Resource)];
   alignas(View) BYTE view[sizeof(View)], srgbView[sizeof(View)];
   D3D10DDI_HRESOURCE resource() { return {image}; }
   Resource *common() { return reinterpret_cast<Resource *>(image); }
   D3D10DDI_HRESOURCE staging() { return system ? resource() : D3D10DDI_HRESOURCE{shadow}; }
   D3D10DDI_HRENDERTARGETVIEW rtv(UINT sub = 0) { return {texture ? texture[sub].colorView->bytes : view}; }
   D3D10DDI_HDEPTHSTENCILVIEW dsv() { return {view}; }
   UINT pixelBytes() const { return format_info(format)->bytes; }
   UINT blockSize() const { return (format_info(format)->flags & FMT_BC) ? 4 : 1; }
   UINT rowBytes(UINT width) const { return texture_blocks(width, blockSize()) * pixelBytes(); }
   UINT rowCount(UINT height) const { return texture_blocks(height, blockSize()); }
   size_t byteColumn(UINT x) const { return size_t(x / blockSize()) * pixelBytes(); }
   bool alphaOne() const { return (colorFormat && colorFormat->opaque) || (format_info(format)->flags & FMT_ALPHA_ONE); }
   bool sameFormat(const Surface &other) const {
      return format == other.format && (!colorFormat || !other.colorFormat || colorFormat == other.colorFormat);
   }
   UINT subWidth(UINT sub = 0) const { return texture ? texture[sub].width : width; }
   UINT subHeight(UINT sub = 0) const { return texture ? texture[sub].height : height; }
   bool subLocked(UINT sub = 0) const { return texture ? texture[sub].locked : locked; }
   RECT bounds(UINT sub = 0) const { return {0, 0, LONG(subWidth(sub)), LONG(subHeight(sub))}; }
};

// What BufferUploadState wants to know of the GPU.
struct BufferUses {
   Surface *buffer; // Once it has GPU storage.
   uint64_t last() const { return buffer->common()->sliceLastUse; }
   bool done(uint64_t sequence) const { return sequence_done(buffer->owner->slot.state, sequence); }
};

// Runtime handles are compared with registered surfaces before any dereference.
inline Surface *find_surface(LegacyDevice *dev, HANDLE handle)
{
   return find_linked(dev->surfaceIndex, dev->surfaces, handle);
}

inline void register_surface(LegacyDevice *dev, Surface *surface)
{
   link_first(dev->surfaces, surface);
   dev->surfaceIndex.insert(surface);
}

inline void unregister_surface(LegacyDevice *dev, Surface *surface)
{
   dev->surfaceIndex.erase(surface);
   unlink_item(dev->surfaces, surface);
}

inline void LegacyDevice::bind_texture(UINT index, Surface *texture) {
   const auto *previous = sampled[index];
   if (bool(previous) != bool(texture) ||
       (previous && texture && previous->textureDimension() != texture->textureDimension())) {
      // Sampler constants and generated shaders depend on the kind, and what
      // the device has of the texture suits no shader for another one.
      const auto stage = index < pixel_sampler_count ? ShaderStage::Pixel : ShaderStage::Vertex;
      samplerBindingDirty[uint32_t(stage)] |= 1u << (index - shader_sampler_base(stage));
      buffer_changed(this, stage, ShaderBuffer::Sampler);
      draw_texture_changed(this, index);
      stale |= STALE_SHADERS;
   }
   stale |= STALE_TEXTURE << index;
   sampled[index] = texture;
}

HRESULT create_texture(LegacyDevice *dev, D3DDDIARG_CREATERESOURCE *args, bool displayable);
HRESULT open_texture_view(Surface *surface);
HRESULT APIENTRY destroy_resource(HANDLE handle, HANDLE resource);
HRESULT APIENTRY texture_blt(HANDLE handle, const D3DDDIARG_TEXBLT1 *args);
HRESULT APIENTRY volume_blt(HANDLE handle, const D3DDDIARG_VOLUMEBLT1 *args);
HRESULT APIENTRY update_subresource(HANDLE handle, const D3DDDIARG_UPDATESUBRESOURCEUP *args);
HRESULT update_subresource_locked(LegacyDevice *dev, const D3DDDIARG_UPDATESUBRESOURCEUP *args);
HRESULT prepare_texture(Surface *surface);
HRESULT snapshot_target(Surface *surface);
HRESULT prepare_texture_subresource(Surface *surface, UINT subresource);
HRESULT texture_view(Surface *surface, bool srgb, D3D10DDI_HSHADERRESOURCEVIEW *view);
HRESULT texture_target_view(Surface *surface, UINT subresource);
HRESULT sync_texture_level(Surface *surface, UINT subresource, UINT mapFlags = 0);
// Whether surfaces and rectangles are fit for that, and the copy itself.
HRESULT check_copy(const Surface *dst, UINT dstSub, const RECT &dstRect, const Surface *src, UINT srcSub, const RECT &srcRect);
HRESULT copy_color(Surface *dst, UINT dstSub, const RECT &dstRect, Surface *src, UINT srcSub, const RECT &srcRect);
VkSampleCountFlags target_sample_counts(Adapter *adapter, DXGI_FORMAT format, UINT bind);
/* How a draw gets a range of an owned buffer. */
enum class BufferUse {
   Ready, // From the GPU buffer, which holds the range now.
   Again, // The same, but in new storage which may lack what this draw asked
          // for before. Ask again.
   Copy,  // The storage is in use: give this draw a copy from the CPU store
          // and tell bufferUpload.copied(). Asking again changes nothing.
};
// Only a caller which can make that copy passes copyable.
HRESULT use_buffer(Surface *buffer, UINT first, UINT end, bool copyable, BufferUse *use);
// Of a valid primitive type.
inline UINT vertex_count(D3DPRIMITIVETYPE primitive, UINT primitives)
{
   return primitive == D3DPT_POINTLIST ? primitives : primitive == D3DPT_LINELIST ? primitives * 2 :
      primitive == D3DPT_LINESTRIP ? primitives + 1 : primitive == D3DPT_TRIANGLELIST ? primitives * 3 : primitives + 2;
}
// Which streams the vertices of a declaration come from, and up to where the
// elements in stream zero reach.
struct DeclaredStreams {
   uint32_t mask = 0;
   UINT firstBytes = 0;
};
// False if there is no such declaration.
bool declared_streams(LegacyDevice *dev, HANDLE declaration, DeclaredStreams *streams);
// What is bound, once there is a draw state. The buffers are in LegacyDevice;
// this is memory of the application, with the stride or the size of an index.
struct BoundMemory { const void *data; UINT size; };
DeclaredStreams bound_declaration(const LegacyDevice *dev);
BoundMemory bound_vertices(const LegacyDevice *dev, UINT stream);
BoundMemory bound_indices(const LegacyDevice *dev);
// For memory which is only there for one draw: nothing is bound after that.
void forget_vertices(LegacyDevice *dev, UINT stream);
// What draws otherwise create when they need it. False without memory.
bool prepare_draw_state(LegacyDevice *dev);
void install_resource_functions(D3DDDI_DEVICEFUNCS *table);
void install_query_functions(D3DDDI_DEVICEFUNCS *table);
HRESULT lock_texture(Surface *texture, D3DDDIARG_LOCK *args);
HRESULT unlock_texture(Surface *texture, const D3DDDIARG_UNLOCK *args);
void install_draw_functions(D3DDDI_DEVICEFUNCS *table);
void install_shader_functions(D3DDDI_DEVICEFUNCS *table);
bool has_programmable_shaders(const LegacyDevice *dev);
UINT programmable_shader_mask(const LegacyDevice *dev);
bool legacy_pixel_projection(const LegacyDevice *dev);
struct NativeLayout;
// The layout which a vertex shader had last, and what it was found for.
struct LayoutChoice {
   NativeLayout *layout = nullptr;
   uint64_t declaration = 0, rates = 0; // Declaration::id and DrawState::rateVersion; zero for none.
};
struct ShaderObject;
// A shader generated from draw state, kept together with that.
struct GeneratedShader {
   std::shared_ptr<const ShaderSource> source;
   ShaderObject *object = nullptr; // What the first draw with it made of it.
};
struct FixedShader {
   GeneratedShader *shader = nullptr;
   const float *constants = nullptr;
   UINT constantBytes = 0;
   uint64_t constantVersion = 1;
};
// transformed: this draw's declaration carries POSITIONT, so the generated
// vertex stage replaces an application shader that stays bound.
HRESULT prepare_programmable_shaders(LegacyDevice *dev, Shader **vertex, Shader **pixel,
                                    const FixedShader *fixed = nullptr, bool linePerspective = false,
                                    bool transformed = false);
// Other values for the shaders which the call above prepared, in the stages of
// the given STALE_CONSTANTS and STALE_REGISTERS.
HRESULT update_shader_constants(LegacyDevice *dev, const FixedShader *fixed, uint32_t stale);
// The same for STALE_REGISTERS alone, all that changes between most draws.
HRESULT update_registers(LegacyDevice *dev, uint32_t stale);
// Both with STALE_SHADERS: other shaders than those of the previous draw and
// whatever their buffers lack.
HRESULT switch_shaders(LegacyDevice *dev, Shader **vertex, Shader **pixel, const FixedShader *fixed, bool transformed,
                       uint32_t stale);
// Of the vertex shader which one of these calls prepared last.
LayoutChoice &layout_choice(LegacyDevice *dev);
HRESULT prepare_line_shader(LegacyDevice *dev, Shader *vertex, const D3DDDIARG_VIEWPORTINFO &viewport,
                            uint64_t version, bool inclusive, uint32_t lastPrimitive);
void destroy_shader_state(LegacyDevice *dev);
RECT clear_bounds(const LegacyDevice *dev);
void draw_target_changed(LegacyDevice *dev, UINT index = 0);
void draw_depth_changed(LegacyDevice *dev);
UINT white_diffuse_capacity(const LegacyDevice *dev);
void destroy_draw_state(LegacyDevice *dev);
}
