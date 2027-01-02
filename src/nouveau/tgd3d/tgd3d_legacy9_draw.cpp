/* SPDX-License-Identifier: MIT
 * Native D3D9 vertex fetch, generated fixed stages and application shaders.
 */
#include "tgd3d_legacy9.h"
#include "tgd3d_legacy9_blend.h"
#include "tgd3d_legacy9_depth.h"
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_sampler.h"
#include "tgd3d_legacy9_fixed.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <functional>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <new>
#include <utility>

namespace tgd3d::legacy9 {

struct NativeLayout {
   ElementLayout layout{};
   VkFormat formats[16]{};
   std::shared_ptr<const ShaderInterface> signature;
   uint32_t liveMask = 0;
   uint32_t unmatchedMask = 0;
   UINT whiteSlot = UINT_MAX;
   UINT nullSlot = UINT_MAX;
   uint32_t bindingMask = 0;
   uint32_t streamMask = 0;
   std::array<UINT, max_vertex_streams> extent{};
   std::array<UINT, max_vertex_streams> uploadExtent{};
   std::array<UINT, 16> sourceOffset{}, elementBytes{};
   uint32_t packedStreams = 0;
   std::array<UINT, max_vertex_streams> divisors{};
   uint64_t rateVersion = 0;
   // Buffers to bind, up to the last one in use.
   UINT bindings() const { return bindingMask ? 32u - __builtin_clz(bindingMask) : 0u; }
};

struct Declaration {
   LegacyDevice *owner = nullptr;
   Declaration *next = nullptr;
   uint64_t id = 0; // No other one ever gets the same, unlike the address.
   std::array<UINT, max_vertex_streams> extent{};
   UINT elementCount = 0;
   bool positionT = false;
   FixedTransformedKey fixedVertex;
   std::array<D3DDDIVERTEXELEMENT, MAXD3DDECLLENGTH> elements{};
   std::vector<std::unique_ptr<NativeLayout>> layouts;
};

static_assert(D3DTADDRESS_WRAP == 1 && D3DTADDRESS_MIRROR == 2 && D3DTADDRESS_CLAMP == 3 &&
              D3DTADDRESS_BORDER == 4 && D3DTADDRESS_MIRRORONCE == 5);
static_assert(D3DTEXF_NONE == 0 && D3DTEXF_POINT == 1 && D3DTEXF_LINEAR == 2 && D3DTEXF_ANISOTROPIC == 3);
static_assert(D3D10_DDI_FILTER_MIN_MAG_MIP_LINEAR == 0x15 && D3D10_DDI_FILTER_ANISOTROPIC == 0x55);

struct SamplingState : SamplerParameters {
   Sampler *sampler = nullptr;
   bool dirty = true;
};

struct SamplerHash {
   size_t operator()(const SamplerDescription &d) const {
      size_t key = d.filter;
      auto mix = [&key](size_t x) { key = (key ^ x) * 16777619u; };
      mix(d.addressU); mix(d.addressV); mix(d.addressW); mix(d.maxAnisotropy);
      std::hash<float> hash; // Equal +0/-0 values must hash identically.
      mix(hash(d.bias)); mix(hash(d.minLOD)); mix(hash(d.maxLOD));
      for (float channel : d.border) mix(hash(channel));
      return key;
   }
};

struct VertexStream {
   const BYTE *stream = nullptr;
   UINT stride = 0, streamOffset = 0;
   alignas(Resource) BYTE vertices[sizeof(Resource)];
   UINT capacity = 0;
};

// Generated shaders by the state they are for. Titles go through the same few
// combinations many times per frame, so each is generated once, and those used
// last are found without going through the hash of a whole key.
template<typename Key> struct GeneratedShaders {
   std::unordered_map<Key, GeneratedShader, FixedKeyHash> all;
   std::array<typename decltype(all)::value_type *, 4> recent{};
   uint32_t oldest = 0;
};

constexpr UINT vertex_ring_bytes = 2 * 1024 * 1024;
// Larger windows of a buffer in use get new storage instead of a private copy.
constexpr UINT buffer_copy_limit = vertex_ring_bytes / 8;

struct DrawState {
   UINT copiedTargets = 0; // Per draw, shared by all sampler slots and both stages.
   Declaration *declarations = nullptr;
   HandleIndex<Declaration> declarationIndex; // The same, for lookup.
   Declaration *decl = nullptr;
   uint64_t declarationIds = 0;
   std::array<VertexStream, max_vertex_streams> streams{};
   VertexStream whiteDiffuse{}, vertexRing{}, indexRing{}, largeIndices{};
   UINT ringCursor = 0, indexCursor = 0;
   std::array<UINT, max_vertex_streams> divisors{};
   uint32_t instanceMask = 0;
   uint64_t rateVersion = 1;
   UINT instances = 1;
   bool indexedInstances = false;
   bool lastPixel = true;
   bool antialiasedLine = false;
   const BYTE *userIndices = nullptr;
   UINT indexSize = 0;
   D3DDDIARG_VIEWPORTINFO viewport{};
   D3DDDIARG_ZRANGE depthRange{0, 1};
   RECT scissor{};
   RasterizerState raster{}, nativeRaster{};
   DepthStencilState depth{};
   DepthParameters depthParameters{};
   float depthBias = 0.0f, slopeDepthBias = 0.0f;
   BlendParameters blendParameters{};
   BlendState blend{};
   uint32_t blendColor = 0xffffffff;  // BlendParameters::constant, of which this
   float blendConstant[4]{1, 1, 1, 1}; // is what the common device takes.
   UINT sampleMask = UINT_MAX;
   bool depthEncoded = false, blendEncoded = false; // Else `depth` and `blend` are out of date.
   std::array<SamplingState, legacy_sampler_count> samplers{};
   std::array<uint64_t, 2> handedTextures{}; // By stage, see texture_bits().
   std::unordered_map<SamplerDescription, Sampler, SamplerHash> samplerCache;
   FixedPixelKey fixedPixel;          // Apart from what complete_stages() adds.
   GeneratedShaders<FixedTransformedKey> vertexShaders;
   GeneratedShaders<FixedPixelKey> pixelShaders;
   std::array<std::array<float, 256 * 4>, 2> fixedConstants{};
   FixedShader fixedShaders[2]{{nullptr, fixedConstants[0].data(), sizeof(fixedConstants[0])},
                               {nullptr, fixedConstants[1].data(), sizeof(fixedConstants[1])}};
   bool fixedPixelDirty = true, fixedVertexDirty = true;
   std::array<UINT, fixed_texture_stages> coordinateIndex{0,1,2,3,4,5,6,7};
   std::array<UINT, fixed_texture_stages> textureTransforms{};
   UINT previousFixedMask = UINT_MAX;
   bool previousLegacyProjection = false;
   // Of the previous draw, while LegacyDevice::stale has no more than parts.
   Shader *vertex = nullptr, *pixel = nullptr;
   NativeLayout *native = nullptr;
   // What a draw may read in place, see draw_in_place(), while neither
   // STALE_STREAMS nor STALE_INDICES says otherwise.
   UINT vertices = 0;            // Held by every stream in use; zero if one needs a closer look.
   uint32_t writtenStreams = 0;  // Streams whose buffers are not settled.
   UINT indices = 0;
};

static UINT active_shader_mask(const LegacyDevice *dev, const DrawState &s);

void draw_texture_changed(LegacyDevice *dev, UINT index)
{
   if (dev->draw && index < fixed_texture_stages) dev->draw->fixedPixelDirty = true;
}

// For state which only selects a generated pixel shader. It means nothing to
// the application's.
static void fixed_pixel_changed(LegacyDevice *dev)
{
   dev->draw->fixedPixelDirty = true;
   if (!(programmable_shader_mask(dev) & 2)) dev->stale |= STALE_SHADERS;
}

static void fixed_viewport_constants(LegacyDevice *dev)
{
   auto &s = *dev->draw;
   const auto &v = s.viewport;
   if (!v.Width || !v.Height) return;
   const float interval = s.depthRange.MaxZ - s.depthRange.MinZ;
   const float data[]{2.0f / v.Width, -2.0f / v.Height, interval > 0 ? 1.0f / interval : 0.0f, 0,
                      -1.0f - 2.0f * v.X / v.Width, 1.0f + 2.0f * v.Y / v.Height,
                      interval > 0 ? -s.depthRange.MinZ / interval : 0.0f, 0};
   if (std::memcmp(data, s.fixedConstants[0].data(), sizeof(data))) {
      std::memcpy(s.fixedConstants[0].data(), data, sizeof(data));
      ++s.fixedShaders[0].constantVersion;
      generated_floats_changed(dev, ShaderStage::Vertex);
   }
}

static void fixed_color_constant(LegacyDevice *dev, UINT index, UINT argb)
{
   auto &s = *dev->draw;
   const float color[]{float((argb >> 16) & 255) / 255.0f, float((argb >> 8) & 255) / 255.0f,
                       float(argb & 255) / 255.0f, float(argb >> 24) / 255.0f};
   auto *stored = s.fixedConstants[1].data() + index * 4;
   if (std::memcmp(color, stored, sizeof(color))) {
      std::memcpy(stored, color, sizeof(color));
      ++s.fixedShaders[1].constantVersion;
      generated_floats_changed(dev, ShaderStage::Pixel);
   }
}

static void encode_depth_bias(LegacyDevice *dev, DrawState &s)
{
   // FORCE_UNORM + exact gives r=2^-n. D32F has 23 mantissa bits plus
   // the implicit leading bit; unlike ordinary float depth bias, r is constant.
   const float factor = !dev->depthTarget ? 0.0f : s.depthBias *
      (dev->depthTarget->format == DXGI_FORMAT_D16_UNORM ? 65536.0f : 16777216.0f);
   const float slope = dev->depthTarget ? s.slopeDepthBias : 0.0f;
   if (s.raster.depthBiasUnorm == factor && s.raster.desc.SlopeScaledDepthBias == slope) return;
   s.raster.depthBiasUnorm = factor;
   s.raster.exactUnormBias = factor != 0.0f;
   s.raster.desc.SlopeScaledDepthBias = slope;
   dev->slot.state->dirty |= DIRTY_RASTERIZER;
}

void draw_depth_changed(LegacyDevice *dev)
{
   if (!dev->draw) return;
   dev->stale = STALE_ALL;
   dev->draw->depthEncoded = false;
   encode_depth_bias(dev, *dev->draw);
}

void draw_target_changed(LegacyDevice *dev, UINT index)
{
   dev->stale = STALE_ALL;
   if (dev->draw) dev->draw->blendEncoded = false;
   if (!index && dev->draw && dev->targets[0]) {
      dev->draw->viewport = {0, 0, dev->targets[0]->subWidth(dev->targetSubresources[0]), dev->targets[0]->subHeight(dev->targetSubresources[0])};
      dev->draw->scissor = dev->targets[0]->bounds(dev->targetSubresources[0]);
      dev->draw->depthRange = {0, 1};
      fixed_viewport_constants(dev);
   }
}

RECT clear_bounds(const LegacyDevice *dev)
{
   const DrawState *s = dev->draw;
   if (!s)
      return dev->targets[0] ? dev->targets[0]->bounds(dev->targetSubresources[0]) : dev->depthTarget ? dev->depthTarget->bounds() : RECT{};
   const auto &v = s->viewport;
   RECT bounds{LONG(v.X), LONG(v.Y), LONG(v.X + v.Width), LONG(v.Y + v.Height)};
   if (s->raster.desc.ScissorEnable) {
      RECT clipped{};
      IntersectRect(&clipped, &bounds, &s->scissor);
      return clipped;
   }
   return bounds;
}

[[gnu::noinline]]
static DrawState *create_draw_state(LegacyDevice *dev)
{
   dev->draw = new (std::nothrow) DrawState{};
   if (!dev->draw)
      return nullptr;
   auto &s = *dev->draw;
   s.fixedPixel.stages[0].color[0] = D3DTOP_MODULATE;
   s.fixedPixel.stages[0].alpha[0] = D3DTOP_SELECTARG1;
   std::fill_n(s.fixedConstants[1].data(), 4, 1.0f);
   s.raster.desc.FillMode = D3D10_DDI_FILL_SOLID;
   s.raster.desc.CullMode = D3D10_DDI_CULL_BACK; // D3D9 defaults to culling counter-clockwise triangles
   s.raster.desc.DepthClipEnable = TRUE;
   draw_depth_changed(dev);
   draw_target_changed(dev);
   return &s;
}

static inline DrawState *draw_state(LegacyDevice *dev) { return dev->draw ? dev->draw : create_draw_state(dev); }

struct DeclarationFormat {
   DXGI_FORMAT dxgi;
   VkFormat vk;
   UINT bytes;
   bool wOne = false;
};

static DeclarationFormat declaration_format(UINT type)
{
   const auto known = [](DXGI_FORMAT format, UINT bytes) {
      return DeclarationFormat{format, vertex_vk_format(format), bytes};
   };
   switch (type) {
   case D3DDECLTYPE_FLOAT1: return known(DXGI_FORMAT_R32_FLOAT, 4);
   case D3DDECLTYPE_FLOAT2: return known(DXGI_FORMAT_R32G32_FLOAT, 8);
   case D3DDECLTYPE_FLOAT3: return known(DXGI_FORMAT_R32G32B32_FLOAT, 12);
   case D3DDECLTYPE_FLOAT4: return known(DXGI_FORMAT_R32G32B32A32_FLOAT, 16);
   case D3DDECLTYPE_D3DCOLOR: return known(DXGI_FORMAT_B8G8R8A8_UNORM, 4);
   case D3DDECLTYPE_UBYTE4: return {DXGI_FORMAT_UNKNOWN, VK_FORMAT_R8G8B8A8_USCALED, 4};
   case D3DDECLTYPE_SHORT2: return {DXGI_FORMAT_UNKNOWN, VK_FORMAT_R16G16_SSCALED, 4};
   case D3DDECLTYPE_SHORT4: return {DXGI_FORMAT_UNKNOWN, VK_FORMAT_R16G16B16A16_SSCALED, 8};
   case D3DDECLTYPE_UBYTE4N: return known(DXGI_FORMAT_R8G8B8A8_UNORM, 4);
   case D3DDECLTYPE_SHORT2N: return known(DXGI_FORMAT_R16G16_SNORM, 4);
   case D3DDECLTYPE_SHORT4N: return known(DXGI_FORMAT_R16G16B16A16_SNORM, 8);
   case D3DDECLTYPE_USHORT2N: return known(DXGI_FORMAT_R16G16_UNORM, 4);
   case D3DDECLTYPE_USHORT4N: return known(DXGI_FORMAT_R16G16B16A16_UNORM, 8);
   case D3DDECLTYPE_UDEC3: return {DXGI_FORMAT_UNKNOWN, VK_FORMAT_A2B10G10R10_USCALED_PACK32, 4, true};
   case D3DDECLTYPE_DEC3N: return {DXGI_FORMAT_UNKNOWN, VK_FORMAT_A2B10G10R10_SNORM_PACK32, 4, true};
   case D3DDECLTYPE_FLOAT16_2: return known(DXGI_FORMAT_R16G16_FLOAT, 4);
   case D3DDECLTYPE_FLOAT16_4: return known(DXGI_FORMAT_R16G16B16A16_FLOAT, 8);
   default: return {};
   }
}

// The line of the return statement, because few codes cover many refusals.
struct DrawResult {
   HRESULT value;
   UINT line;
   constexpr DrawResult(HRESULT value, UINT line = __builtin_LINE()) : value(value), line(line) {}
};

static HRESULT programmable_layout(Declaration &decl, Shader *vertex, const DrawState &state, NativeLayout **out)
{
   try {
      const auto signature = vertex->legacy->reflection();
      if (!signature) return D3DERR_NOTAVAILABLE;
      const bool requiresAllSemantics = vertex->legacy->major() < 2;
      for (const auto &cached : decl.layouts) {
         if (cached->liveMask != vertex->inputRegisters) continue;
         if (cached->rateVersion != state.rateVersion) {
            bool sameRates = true;
            for (uint32_t mask = cached->streamMask; mask; mask &= mask - 1) {
               const UINT slot = __builtin_ctz(mask);
               sameRates &= cached->divisors[slot] == state.divisors[slot];
            }
            if (!sameRates) continue;
         }
         if (cached->signature == signature || (cached->signature->attributeCount == signature->attributeCount &&
             cached->signature->attributes == signature->attributes)) {
            if (requiresAllSemantics && cached->unmatchedMask) return D3DERR_INVALIDCALL;
            cached->rateVersion = state.rateVersion;
            *out = cached.get();
            return S_OK;
         }
      }
      auto next = std::make_unique<NativeLayout>();
      next->layout.nativeFormats = next->formats;
      next->signature = signature;
      next->liveMask = vertex->inputRegisters;
      next->divisors = state.divisors;
      next->rateVersion = state.rateVersion;
      uint32_t usedSlots = 0;
      uint32_t diffuseMask = 0;
      for (UINT i = 0; i < signature->attributeCount; ++i) {
         const auto &input = signature->attributes[i];
         const D3DDDIVERTEXELEMENT *element = nullptr;
         for (UINT j = 0; j < decl.elementCount; ++j) {
            const auto &candidate = decl.elements[j];
            if (UINT(candidate.Usage) == input.usage && candidate.UsageIndex == input.index) { element = &candidate; break; }
         }
         if (!element) {
            next->unmatchedMask |= 1u << input.location;
            if (input.usage == D3DDECLUSAGE_COLOR && input.index == 0)
               diffuseMask |= 1u << input.location;
            if (requiresAllSemantics) return D3DERR_INVALIDCALL;
            continue;
         }
         if (!(vertex->inputRegisters & (1u << input.location))) continue;
         const auto format = declaration_format(element->Type);
         if (!format.bytes) return D3DERR_NOTAVAILABLE;
         auto &layout = next->layout;
         next->sourceOffset[layout.count] = element->Offset;
         next->elementBytes[layout.count] = format.bytes;
         next->formats[layout.count] = format.vk;
         const UINT divisor = state.divisors[element->Stream];
         layout.elements[layout.count++] = {element->Stream, element->Offset, format.dxgi,
            divisor ? D3D10_DDI_INPUT_PER_INSTANCE_DATA : D3D10_DDI_INPUT_PER_VERTEX_DATA, divisor, input.location};
         if (format.wOne) layout.numericClasses |= 3u << (2 * input.location);
         layout.registerMask |= 1u << input.location;
         usedSlots |= 1u << element->Stream;
         next->extent[element->Stream] = std::max(next->extent[element->Stream], UINT(element->Offset) + format.bytes);
      }
      next->bindingMask = usedSlots;
      UINT whiteSlot = UINT_MAX, nullSlot = UINT_MAX;
      for (uint32_t mask = next->unmatchedMask & vertex->inputRegisters; mask; mask &= mask - 1) {
         const UINT location = __builtin_ctz(mask);
         const bool diffuse = (diffuseMask & (1u << location)) != 0;
         UINT &slot = diffuse ? whiteSlot : nullSlot;
         if (slot == UINT_MAX) {
            const UINT freeSlots = ~next->bindingMask & 0xffffu;
            if (!freeSlots) return D3DERR_NOTAVAILABLE;
            slot = __builtin_ctz(freeSlots);
            next->bindingMask |= 1u << slot;
         }
         const auto format = declaration_format(diffuse ? D3DDECLTYPE_D3DCOLOR : D3DDECLTYPE_FLOAT3);
         auto &layout = next->layout;
         next->formats[layout.count] = format.vk;
         layout.elements[layout.count++] = {slot, 0, format.dxgi, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, location};
         layout.registerMask |= 1u << location;
      }
      if (next->layout.registerMask != vertex->inputRegisters) return D3DERR_NOTAVAILABLE;
      next->whiteSlot = whiteSlot;
      next->nullSlot = nullSlot;
      next->streamMask = usedSlots;
      next->uploadExtent = next->extent;
      for (UINT slot = 0; slot < max_vertex_streams; ++slot) {
         if (next->extent[slot] <= 2048) continue;
         next->packedStreams |= 1u << slot;
         UINT offset = 0;
         for (UINT i = 0; i < next->layout.count; ++i) {
            auto &element = next->layout.elements[i];
            if (element.InputSlot != slot) continue;
            element.AlignedByteOffset = offset;
            offset += next->elementBytes[i];
         }
         next->uploadExtent[slot] = offset;
      }
      auto *created = next.get();
      decl.layouts.push_back(std::move(next));
      *out = created;
      return S_OK;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

// How the streams feed the vertex shader which was just prepared.
static DrawResult choose_layout(LegacyDevice *dev, DrawState &s)
{
   auto &choice = layout_choice(dev);
   if (choice.declaration != s.decl->id || choice.rates != s.rateVersion) {
      NativeLayout *layout;
      const HRESULT hr = programmable_layout(*s.decl, s.vertex, s, &layout);
      if (FAILED(hr)) return hr;
      choice = {layout, s.decl->id, s.rateVersion};
   }
   s.native = choice.layout;
   if ((s.native->streamMask & s.instanceMask) && !s.indexedInstances) return D3DERR_INVALIDCALL;
   return S_OK;
}

static HRESULT APIENTRY create_decl(HANDLE handle, D3DDDIARG_CREATEVERTEXSHADERDECL *args,
                                    const D3DDDIVERTEXELEMENT *elems)
{
   if (!handle || !args || !elems || !args->NumVertexElements || args->NumVertexElements > MAXD3DDECLLENGTH + 1)
      return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   Declaration input{};
   for (UINT i = 0; i < args->NumVertexElements; ++i) {
      const auto &e = elems[i];
      if (e.Stream == 0xff && e.Type == D3DDECLTYPE_UNUSED && i + 1 == args->NumVertexElements) break;
      if (e.Stream >= max_vertex_streams) return E_INVALIDARG;
      if (e.Method != D3DDECLMETHOD_DEFAULT) return D3DERR_NOTAVAILABLE;
      if (e.Usage > D3DDECLUSAGE_SAMPLE || e.UsageIndex > 15 || input.elementCount == MAXD3DDECLLENGTH) return E_INVALIDARG;
      const auto format = declaration_format(e.Type);
      if (!format.bytes) return D3DERR_NOTAVAILABLE;
      for (UINT j = 0; j < input.elementCount; ++j)
         if (input.elements[j].Usage == e.Usage && input.elements[j].UsageIndex == e.UsageIndex) return E_INVALIDARG;
      input.elements[input.elementCount++] = e;
      input.extent[e.Stream] = std::max(input.extent[e.Stream], UINT(e.Offset) + format.bytes);
      if (e.Usage == D3DDECLUSAGE_POSITIONT && !e.UsageIndex && e.Type == D3DDECLTYPE_FLOAT4) input.positionT = true;
      if (e.Usage == D3DDECLUSAGE_COLOR && e.UsageIndex < 2) input.fixedVertex.colors |= 1u << e.UsageIndex;
      if (e.Usage == D3DDECLUSAGE_TEXCOORD && e.UsageIndex < 8) input.fixedVertex.coordinates |= 1u << e.UsageIndex;
      if (e.Usage == D3DDECLUSAGE_PSIZE && !e.UsageIndex) input.fixedVertex.pointSize = true;
      if (e.Usage == D3DDECLUSAGE_FOG && !e.UsageIndex) input.fixedVertex.fog = true;

   }
   if (!input.elementCount) return E_INVALIDARG;
   auto *s = draw_state(dev);
   if (!s)
      return E_OUTOFMEMORY;
   input.owner = dev;
   input.next = s->declarations;
   input.id = ++s->declarationIds;
   auto *decl = new (std::nothrow) Declaration(std::move(input));
   if (!decl)
      return E_OUTOFMEMORY;
   s->declarations = decl;
   s->declarationIndex.insert(decl);
   args->ShaderHandle = decl;
   return S_OK;
}

static HRESULT APIENTRY bind_decl(HANDLE handle, HANDLE object)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev) return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   if (dev->draw && dev->draw->decl == object) return S_OK;
   Declaration *decl = dev->draw ? find_linked(dev->draw->declarationIndex, dev->draw->declarations, object) : nullptr;
   if (object && !decl) return E_INVALIDARG;
   if (dev->draw) {
      auto &s = *dev->draw;
      // Whether there is one and a vertex shader for it is for check_state().
      const bool refusable = !decl || !s.decl || s.decl->positionT != decl->positionT;
      s.decl = decl;
      s.fixedVertexDirty = true;
      dev->stale |= refusable ? STALE_ALL : STALE_SHADERS;
   }
   return S_OK;
}

static DeclaredStreams streams_of(const Declaration *decl)
{
   DeclaredStreams streams;
   if (!decl) return streams;
   streams.firstBytes = decl->extent[0];
   for (UINT i = 0; i < max_vertex_streams; ++i) streams.mask |= uint32_t(decl->extent[i] != 0) << i;
   return streams;
}

bool declared_streams(LegacyDevice *dev, HANDLE declaration, DeclaredStreams *streams)
{
   const Declaration *decl = declaration ? find_linked(dev->draw->declarationIndex, dev->draw->declarations, declaration) : nullptr;
   *streams = streams_of(decl);
   return decl || !declaration;
}

DeclaredStreams bound_declaration(const LegacyDevice *dev) { return streams_of(dev->draw->decl); }

BoundMemory bound_vertices(const LegacyDevice *dev, UINT stream)
{
   const auto &bound = dev->draw->streams[stream];
   return {bound.stream, bound.stride};
}

BoundMemory bound_indices(const LegacyDevice *dev) { return {dev->draw->userIndices, dev->draw->indexSize}; }

void forget_vertices(LegacyDevice *dev, UINT stream)
{
   dev->draw->streams[stream].stream = nullptr;
   dev->stale |= STALE_STREAMS;
}

bool prepare_draw_state(LegacyDevice *dev) { return draw_state(dev); }

static HRESULT APIENTRY delete_decl(HANDLE handle, HANDLE object)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev || !object) return E_INVALIDARG;
   if (!dev->draw) return E_INVALIDARG;
   auto &s = *dev->draw;
   Declaration **prev = &s.declarations;
   while (*prev && *prev != object) prev = &(*prev)->next;
   if (!*prev) return E_INVALIDARG;
   Declaration *decl = *prev;
   if (s.decl == decl) s.decl = nullptr;
   for (const auto &layout : decl->layouts)
      if (dev->slot.state->inputLayout == &layout->layout) dev->graphics.pfnIaSetInputLayout(dev->handle(), {});
   *prev = decl->next;
   s.declarationIndex.erase(decl);
   dev->addresses.destroy(decl);
   return S_OK;
}

static HRESULT APIENTRY set_stream(HANDLE handle, const D3DDDIARG_SETSTREAMSOURCEUM *args, const void *data)
{
   if (!handle || !args)
      return E_INVALIDARG;
   if (args->Stream >= max_vertex_streams) return E_INVALIDARG;
   if (args->Stride > max_stream_stride) return D3DERR_NOTAVAILABLE;
   auto *dev = static_cast<LegacyDevice *>(handle);
   auto *s = draw_state(dev);
   if (!s)
      return E_OUTOFMEMORY;
   dev->stale |= STALE_STREAMS;
   dev->vertexStreams[args->Stream] = nullptr;
   auto &stream = s->streams[args->Stream];
   stream.streamOffset = 0;
   stream.stream = static_cast<const BYTE *>(data);
   stream.stride = args->Stride;
   return S_OK;
}

// The caller holds the DDI scope. Compare handles before any dereference.
static Surface *registered_draw_resource(LegacyDevice *dev, HANDLE handle, Surface *bound = nullptr)
{
   if (!handle) return nullptr;
   // DestroyResource clears both references under this same scope. Rebinding
   // a current buffer (including only changing its offset) needs no list scan.
   if (handle == bound) return bound;
   if (handle == dev->indexStream) return dev->indexStream;
   return find_surface(dev, handle);
}

static HRESULT APIENTRY set_buffer_stream(HANDLE handle, const D3DDDIARG_SETSTREAMSOURCE *args)
{
   if (!handle || !args) return E_INVALIDARG;
   if (args->Stream >= max_vertex_streams) return E_INVALIDARG;
   if (args->Stride > max_stream_stride) return D3DERR_NOTAVAILABLE;
   auto *dev = static_cast<LegacyDevice *>(handle);
   auto *buffer = registered_draw_resource(dev, args->hVertexBuffer, dev->vertexStreams[args->Stream]);
   if (args->hVertexBuffer && (!buffer || !buffer->isBuffer() || buffer->indexSize || args->Offset > buffer->width))
      return E_INVALIDARG;
   auto *s = draw_state(dev);
   if (!s) return E_OUTOFMEMORY;
   auto &stream = s->streams[args->Stream];
   if (dev->vertexStreams[args->Stream] == buffer && !stream.stream && stream.streamOffset == args->Offset &&
       stream.stride == args->Stride) return S_OK;
   dev->stale |= STALE_STREAMS;
   dev->vertexStreams[args->Stream] = buffer;
   stream.stream = nullptr;
   stream.streamOffset = args->Offset;
   stream.stride = args->Stride;
   return S_OK;
}

static HRESULT APIENTRY set_stream_frequency(HANDLE handle, const D3DDDIARG_SETSTREAMSOURCEFREQ *args)
{
   if (!handle || !args || args->Stream >= max_vertex_streams) return E_INVALIDARG;
   const UINT flags = args->Divider & (D3DSTREAMSOURCE_INDEXEDDATA | D3DSTREAMSOURCE_INSTANCEDATA);
   const UINT value = args->Divider & ~(D3DSTREAMSOURCE_INDEXEDDATA | D3DSTREAMSOURCE_INSTANCEDATA);
   if (!value || flags == (D3DSTREAMSOURCE_INDEXEDDATA | D3DSTREAMSOURCE_INSTANCEDATA) ||
       (flags == D3DSTREAMSOURCE_INDEXEDDATA && args->Stream) ||
       (flags == D3DSTREAMSOURCE_INSTANCEDATA && !args->Stream)) return E_INVALIDARG;
   // Unflagged divisors greater than one are the separate software-VP path.
   if (!flags && value != 1) return D3DERR_NOTAVAILABLE;
   auto *dev = static_cast<LegacyDevice *>(handle);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   if (flags == D3DSTREAMSOURCE_INSTANCEDATA && value != 1 && !dev->slot.state->caps->instanceDivisor)
      return D3DERR_NOTAVAILABLE;
   auto *s = draw_state(dev);
   if (!s) return E_OUTOFMEMORY;
   if (!args->Stream) {
      // Instance count changes do not change vertex fetch or shader identity.
      const bool indexed = flags == D3DSTREAMSOURCE_INDEXEDDATA;
      s->instances = indexed ? value : 1;
      if (s->indexedInstances != indexed) {
         s->indexedInstances = indexed;
         // check_state() has to refuse instances without a vertex shader.
         dev->stale |= active_shader_mask(dev, *s) & 1 ? STALE_SHADERS | STALE_STREAMS : STALE_ALL;
      }
   } else {
      const UINT divisor = flags == D3DSTREAMSOURCE_INSTANCEDATA ? value : 0;
      if (s->divisors[args->Stream] != divisor) {
         s->divisors[args->Stream] = divisor;
         const uint32_t bit = 1u << args->Stream;
         if (divisor) s->instanceMask |= bit; else s->instanceMask &= ~bit;
         ++s->rateVersion;
         dev->stale |= STALE_SHADERS | STALE_STREAMS;
      }
   }
   return S_OK;
}

static HRESULT APIENTRY set_indices(HANDLE handle, const D3DDDIARG_SETINDICES *args)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev || !args)
      return E_INVALIDARG;
   auto *buffer = registered_draw_resource(dev, args->hIndexBuffer);
   if (args->hIndexBuffer && (!buffer || !buffer->isBuffer() || !buffer->indexSize || buffer->indexSize != args->Stride))
      return E_INVALIDARG;
   auto *s = draw_state(dev);
   if (!s)
      return E_OUTOFMEMORY;
   const UINT size = buffer ? args->Stride : 0;
   if (dev->indexStream == buffer && !s->userIndices && s->indexSize == size) return S_OK;
   dev->stale |= STALE_INDICES;
   dev->indexStream = buffer;
   s->userIndices = nullptr;
   s->indexSize = size;
   return S_OK;
}

static HRESULT APIENTRY set_indices_um(HANDLE handle, UINT size, const void *indices)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev || (indices && size != 2 && size != 4))
      return E_INVALIDARG;
   auto *s = draw_state(dev);
   if (!s)
      return E_OUTOFMEMORY;
   dev->stale |= STALE_INDICES;
   dev->indexStream = nullptr;
   s->userIndices = static_cast<const BYTE *>(indices);
   s->indexSize = size;
   return S_OK;
}

static HRESULT APIENTRY update_w_info(HANDLE handle, const D3DDDIARG_WINFO *info)
{
   if (!handle || !info) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   // The runtime calls this during state initialization, including WNear ==
   // WFar == 1 for the identity projection. Preserve the supplied range bits;
   // infinite/reversed projections do not require W buffering. W buffering
   // stays unadvertised and D3DZB_USEW is rejected by the existing depth state.
   std::memcpy(&dev->wInfo, info, sizeof(*info));
   return S_OK;
}

static HRESULT APIENTRY set_viewport(HANDLE handle, const D3DDDIARG_VIEWPORTINFO *viewport)
{
   if (!handle || !viewport || !viewport->Width || !viewport->Height)
      return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   auto *target = dev->targets[0];
   if (target && (viewport->Width > target->subWidth(dev->targetSubresources[0]) || viewport->X > target->subWidth(dev->targetSubresources[0]) - viewport->Width ||
                  viewport->Height > target->subHeight(dev->targetSubresources[0]) || viewport->Y > target->subHeight(dev->targetSubresources[0]) - viewport->Height))
      return D3DERR_INVALIDCALL;
   auto *s = draw_state(dev);
   if (!s)
      return E_OUTOFMEMORY;
   if (!std::memcmp(&s->viewport, viewport, sizeof(*viewport))) return S_OK;
   s->viewport = *viewport;
   dev->stale |= STALE_VIEWPORT | STALE_RASTERIZER;
   fixed_viewport_constants(dev);
   return S_OK;
}

static HRESULT APIENTRY set_scissor(HANDLE handle, const RECT *rect)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev || !rect)
      return E_INVALIDARG;
   if (rect->left < 0 || rect->top < 0 || rect->left > rect->right || rect->top > rect->bottom)
      return D3DERR_INVALIDCALL;
   // The system D3D9 runtime initializes rasterizer state before binding RT0.
   if (dev->targets[0] && (UINT(rect->right) > dev->targets[0]->subWidth(dev->targetSubresources[0]) || UINT(rect->bottom) > dev->targets[0]->subHeight(dev->targetSubresources[0])))
      return D3DERR_INVALIDCALL;
   auto *s = draw_state(dev);
   if (!s)
      return E_OUTOFMEMORY;
   if (!std::memcmp(&s->scissor, rect, sizeof(*rect))) return S_OK;
   s->scissor = *rect;
   if (s->raster.desc.ScissorEnable) dev->stale |= STALE_RASTERIZER;
   return S_OK;
}

static HRESULT APIENTRY set_depth_range(HANDLE handle, const D3DDDIARG_ZRANGE *range)
{
   if (!handle || !range || !(range->MinZ >= 0 && range->MaxZ <= 1 && range->MinZ <= range->MaxZ))
      return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   auto *s = draw_state(dev);
   if (!s)
      return E_OUTOFMEMORY;
   if (s->depthRange.MinZ == range->MinZ && s->depthRange.MaxZ == range->MaxZ) return S_OK;
   s->depthRange = *range;
   dev->stale |= STALE_VIEWPORT;
   fixed_viewport_constants(dev);
   return S_OK;
}

// D3D9 initializes old DDI state slots even for a device exposing only
// transformed triangles, one color target, and no depth/stencil formats.
static HRESULT fixed_state(D3DDDIRENDERSTATETYPE state, DWORD value)
{
   // The 22621 x86 runtime submits these two reserved slots at device initialization.
   // Neither is a public D3D9 render state. Accept only the observed initialization value.
   if (UINT(state) == 196 || UINT(state) == 197)
      return value == UINT32_MAX ? S_OK : D3DERR_NOTAVAILABLE;
   if ((state >= D3DDDIRS_WRAP0 && state <= D3DDDIRS_WRAP7) ||
       (state >= D3DDDIRS_WRAP8 && state <= D3DDDIRS_WRAP15))
      return value == 0 ? S_OK : D3DERR_NOTAVAILABLE;
   if (state >= D3DDDIRS_STIPPLEPATTERN00 && state <= D3DDDIRS_STIPPLEPATTERN31)
      return value == 0 || value == UINT32_MAX ? S_OK : D3DERR_NOTAVAILABLE;
   switch (state) {
   case D3DDDIRS_LINEPATTERN: case D3DDDIRS_SPECULARENABLE:
   case D3DDDIRS_ZVISIBLE: case D3DDDIRS_EDGEANTIALIAS: case D3DDDIRS_COLORKEYENABLE:
   case D3DDDIRS_OLDALPHABLENDENABLE: case D3DDDIRS_ZBIAS:
   case D3DDDIRS_COLORKEYBLENDENABLE: case D3DDDIRS_CLIPPLANEENABLE:
   case D3DDDIRS_ENABLEADAPTIVETESSELLATION: case D3DDDIRS_TWOSIDEDSTENCILMODE:
   case D3DDDIRS_SRGBWRITEENABLE:
      return value == 0 ? S_OK : D3DERR_NOTAVAILABLE;
   case D3DDDIRS_TEXTUREFACTOR:
      return value == UINT32_MAX ? S_OK : D3DERR_NOTAVAILABLE;
   // FALSE promises that no primitive needs clipping. It does not ask for
   // different output: the native clip volume leaves such primitives unchanged
   // and stays enabled for both values. User planes have their own state.
   case D3DDDIRS_CLIPPING:
      return S_OK;
   // These values are only consumed by stages that the current caps exclude,
   // or by system vertex processing before POSITIONT vertices reach this DDI.
   // Range fog selects how that processing derives the per-vertex fog factor.
   case D3DDDIRS_FOGVERTEXMODE: case D3DDDIRS_RANGEFOGENABLE:
   case D3DDDIRS_STENCILFAIL: case D3DDDIRS_STENCILZFAIL: case D3DDDIRS_STENCILPASS:
   case D3DDDIRS_STENCILFUNC: case D3DDDIRS_STENCILREF: case D3DDDIRS_STENCILMASK:
   case D3DDDIRS_STENCILWRITEMASK: case D3DDDIRS_CCW_STENCILFAIL: case D3DDDIRS_CCW_STENCILZFAIL:
   case D3DDDIRS_CCW_STENCILPASS: case D3DDDIRS_CCW_STENCILFUNC: case D3DDDIRS_LIGHTING:
   case D3DDDIRS_AMBIENT: case D3DDDIRS_COLORVERTEX: case D3DDDIRS_LOCALVIEWER:
   case D3DDDIRS_NORMALIZENORMALS: case D3DDDIRS_DIFFUSEMATERIALSOURCE:
   case D3DDDIRS_SPECULARMATERIALSOURCE: case D3DDDIRS_AMBIENTMATERIALSOURCE:
   case D3DDDIRS_EMISSIVEMATERIALSOURCE: case D3DDDIRS_SOFTWAREVERTEXPROCESSING:
   case D3DDDIRS_VERTEXBLEND: case D3DDDIRS_INDEXEDVERTEXBLENDENABLE: // System vertex converter consumes these.
   case D3DDDIRS_POINTSCALEENABLE: // Converted by system T&L; POSITIONT sizes are already in pixels.
   case D3DDDIRS_POINTSCALE_A: case D3DDDIRS_POINTSCALE_B: case D3DDDIRS_POINTSCALE_C:
   case D3DDDIRS_PATCHEDGESTYLE: case D3DDDIRS_PATCHSEGMENTS: case D3DDDIRS_TWEENFACTOR:
   case D3DDDIRS_POSITIONDEGREE: case D3DDDIRS_NORMALDEGREE: case D3DDDIRS_MINTESSELLATIONLEVEL:
   case D3DDDIRS_MAXTESSELLATIONLEVEL: case D3DDDIRS_ADAPTIVETESS_X: case D3DDDIRS_ADAPTIVETESS_Y:
   case D3DDDIRS_ADAPTIVETESS_Z: case D3DDDIRS_ADAPTIVETESS_W:
      return S_OK;
   default: return D3DERR_NOTAVAILABLE;
   }
}

static void parameters_changed(LegacyDevice *dev, ShaderBuffer bank)
{
   buffer_changed(dev, ShaderStage::Vertex, bank);
   buffer_changed(dev, ShaderStage::Pixel, bank);
}

static HRESULT APIENTRY set_clip_plane(HANDLE handle, const D3DDDIARG_SETCLIPPLANE *args)
{
   if (!handle || !args) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   const ClipUpdate update = dev->clip.set(args->Index, args->Plane);
   if (update == ClipUpdate::Changed) parameters_changed(dev, ShaderBuffer::ClipPlanes);
   return update == ClipUpdate::Invalid ? E_INVALIDARG : S_OK;
}

// Dithering is unadvertised. Accept the runtime's enable hint on RGB8
// targets and during state initialization, before any target is bound.
static bool rgb8_dither_targets(const LegacyDevice *dev)
{
   for (auto *target : dev->targets) {
      if (!target) continue;
      switch (target->format) {
      case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: break;
      default: return false;
      }
   }
   return true;
}

// Which of the parameters a render state belongs to.
enum class StateGroup : uint8_t { Other, Fragment, Point, Depth, Blend };
static constexpr auto state_groups = [] {
   std::array<StateGroup, 256> groups{};
   for (const uint8_t state : FragmentParameters::states) groups[state] = StateGroup::Fragment;
   for (const uint8_t state : PointParameters::states) groups[state] = StateGroup::Point;
   for (const uint8_t state : DepthParameters::states) groups[state] = StateGroup::Depth;
   for (const uint8_t state : BlendParameters::states) groups[state] = StateGroup::Blend;
   return groups;
}();
static StateGroup state_group(UINT state)
{
   return state < state_groups.size() ? state_groups[state] : StateGroup::Other;
}

static HRESULT APIENTRY set_render_state(HANDLE handle, const D3DDDIARG_RENDERSTATE *args)
{
   if (!handle || !args)
      return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   // BeginScene/EndScene reach the DDI as SCENECAPTURE notifications. Draws
   // already capture their state/resources into the common command stream;
   // scene boundaries do not discard that work, alter raster state, or require
   // a GPU wait. Present/readback/Flush retain their existing submission rules.
   // Pairing is validated by the API runtime, not by private DDI draw callers.
   if (args->State == D3DDDIRS_SCENECAPTURE) return S_OK;
   auto *s = draw_state(dev);
   if (!s)
      return E_OUTOFMEMORY;
   switch (state_group(UINT(args->State))) {
   case StateGroup::Fragment:
      switch (dev->fragment.update(UINT(args->State), args->Value)) {
      case FragmentUpdate::Changed:
         parameters_changed(dev, FragmentParameters::is_alpha(UINT(args->State)) ? ShaderBuffer::AlphaTest : ShaderBuffer::Fog);
         return S_OK;
      case FragmentUpdate::Unchanged: return S_OK;
      default: return E_INVALIDARG;
      }
   case StateGroup::Point:
      switch (dev->points.update(UINT(args->State), args->Value)) {
      case PointUpdate::Changed: parameters_changed(dev, ShaderBuffer::Point); return S_OK;
      case PointUpdate::Unchanged: return S_OK;
      default: return E_INVALIDARG;
      }
   // The objects of the next two are encoded and bound by the next draw: most
   // often several states of a group change at a time.
   case StateGroup::Depth:
      switch (s->depthParameters.update(UINT(args->State), args->Value)) {
      case DepthUpdate::Changed:
         s->depthEncoded = false;
         dev->stale |= STALE_DEPTH;
         return S_OK;
      case DepthUpdate::Unchanged: return S_OK;
      case DepthUpdate::Unsupported: return D3DERR_NOTAVAILABLE;
      default: return E_INVALIDARG;
      }
   case StateGroup::Blend:
      switch (s->blendParameters.update(UINT(args->State), args->Value)) {
      case BlendUpdate::Changed:
         s->blendEncoded = false;
         dev->stale |= STALE_BLEND;
         return S_OK;
      case BlendUpdate::Unchanged: return S_OK;
      case BlendUpdate::Unsupported: return D3DERR_NOTAVAILABLE;
      default: return E_INVALIDARG;
      }
   case StateGroup::Other: break;
   }
   switch (static_cast<D3DRENDERSTATETYPE>(args->State)) {
   case D3DRS_DITHERENABLE:
      return !args->Value || (args->Value == 1 && rgb8_dither_targets(dev)) ? S_OK : D3DERR_NOTAVAILABLE;
   case D3DRS_CLIPPLANEENABLE: {
      const ClipUpdate update = dev->clip.enable(args->Value);
      if (update == ClipUpdate::Changed) parameters_changed(dev, ShaderBuffer::ClipPlanes);
      return update == ClipUpdate::Invalid ? E_INVALIDARG : S_OK;
   }
   case D3DRS_TEXTUREFACTOR:
      fixed_color_constant(dev, fixed_factor_register, args->Value);
      return S_OK;
   case D3DRS_SPECULARENABLE:
      if (s->fixedPixel.specular != bool(args->Value)) {
         s->fixedPixel.specular = args->Value != 0;
         fixed_pixel_changed(dev);
      }
      return S_OK;
   case D3DRS_MULTISAMPLEMASK:
      if (s->sampleMask != args->Value) {
         s->sampleMask = args->Value;
         dev->stale |= STALE_BLEND;
      }
      return S_OK;
   case D3DRS_LASTPIXEL: // Lines never rely on the previous draw.
      s->lastPixel = args->Value != FALSE;
      return S_OK;
   case D3DRS_ANTIALIASEDLINEENABLE:
      s->antialiasedLine = args->Value != FALSE;
      return S_OK;
   case D3DRS_MULTISAMPLEANTIALIAS: {
      const bool centered = args->Value == FALSE;
      if (s->raster.legacyCenterSamples != centered) {
         if (dev->slot.state->renderSamples > VK_SAMPLE_COUNT_1_BIT) end_rendering(dev->slot.state);
         s->raster.legacyCenterSamples = centered;
         dev->slot.state->dirty |= DIRTY_RASTERIZER;
         dev->stale |= STALE_RASTERIZER;
      }
      return S_OK;
   }
   case D3DRS_DEPTHBIAS: case D3DRS_SLOPESCALEDEPTHBIAS: {
      float value;
      std::memcpy(&value, &args->Value, sizeof(value));
      if (!std::isfinite(value)) return E_INVALIDARG;
      const bool constant = UINT(args->State) == D3DRS_DEPTHBIAS;
      if (constant && !std::isfinite(value * 16777216.0f)) return D3DERR_NOTAVAILABLE;
      if (constant && value != 0.0f && !dev->slot.state->caps->exactUnormDepthBias)
         return D3DERR_NOTAVAILABLE;
      float &stored = constant ? s->depthBias : s->slopeDepthBias;
      if (stored == value) return S_OK;
      stored = value;
      encode_depth_bias(dev, *s);
      dev->stale |= STALE_RASTERIZER;
      return S_OK;
   }
   case D3DRS_CULLMODE: {
      D3D10_DDI_CULL_MODE mode;
      switch (args->Value) {
      case D3DCULL_NONE: mode = D3D10_DDI_CULL_NONE; break;
      case D3DCULL_CW: mode = D3D10_DDI_CULL_FRONT; break;
      case D3DCULL_CCW: mode = D3D10_DDI_CULL_BACK; break;
      default: return E_INVALIDARG;
      }
      if (s->raster.desc.CullMode == mode) return S_OK;
      s->raster.desc.CullMode = mode;
      // D3D9 mutates these objects in place. D3D10 state rebinding can
      // otherwise reuse an unchanged object pointer without emitting state.
      dev->slot.state->dirty |= DIRTY_RASTERIZER;
      dev->stale |= STALE_RASTERIZER;
      return S_OK;
   }
   case D3DRS_FILLMODE: return args->Value == D3DFILL_SOLID ? S_OK : D3DERR_NOTAVAILABLE;
   case D3DRS_SHADEMODE: return args->Value == D3DSHADE_GOURAUD ? S_OK : D3DERR_NOTAVAILABLE;
   case D3DRS_SCISSORTESTENABLE: // The rectangle always reaches the hardware, see bind_rasterizer().
      if (bool(s->raster.desc.ScissorEnable) == bool(args->Value)) return S_OK;
      s->raster.desc.ScissorEnable = args->Value != FALSE;
      dev->stale |= STALE_RASTERIZER;
      return S_OK;
   default: return fixed_state(args->State, args->Value);
   }
}

static_assert(D3DDMAPSAMPLER == api_displacement_sampler && D3DVERTEXTEXTURESAMPLER0 == api_vertex_sampler_first);
static_assert(D3DVERTEXTEXTURESAMPLER3 == api_vertex_sampler_first + vertex_sampler_count - 1);

static HRESULT APIENTRY set_texture(HANDLE handle, UINT stage, HANDLE resource)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev) return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   if (legacy_displacement_sampler(stage)) return resource ? D3DERR_NOTAVAILABLE : S_OK;
   const UINT index = legacy_sampler_index(stage);
   if (index == legacy_sampler_count) return E_INVALIDARG;
   if (dev->sampled[index] == resource) return S_OK;
   Surface *surface = find_surface(dev, resource);
   if (resource && (!surface || !surface->texture || surface->system))
      return D3DERR_INVALIDCALL;
   if (surface && surface->cube && !dev->slot.state->caps->nonSeamlessCubeMap)
      return D3DERR_NOTAVAILABLE;
   dev->bind_texture(index, surface);
   return S_OK;
}

static HRESULT APIENTRY set_texture_state(HANDLE handle, const D3DDDIARG_TEXTURESTAGESTATE *args)
{
   if (!handle || !args) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   const UINT index = legacy_sampler_index(args->Stage);
   if (index == legacy_sampler_count)
      return legacy_displacement_sampler(args->Stage) ? D3DERR_NOTAVAILABLE : E_INVALIDARG;
   auto *s = draw_state(dev);
   if (!s) return E_OUTOFMEMORY;
   auto &sampling = s->samplers[index];
   const UINT value = args->Value;
   UINT *field = nullptr;
   bool fixedField = false;
   switch (args->State) {
   case D3DDDITSS_COLOROP: case D3DDDITSS_ALPHAOP:
      if (!fixed_operation_valid(value, args->State == D3DDDITSS_ALPHAOP)) return D3DERR_NOTAVAILABLE;
      // Slots above the eight combiners are programmable samplers only. Keep
      // their inert alpha-state initialization compatible with the old path.
      if (args->Stage >= fixed_texture_stages)
         return args->State == D3DDDITSS_ALPHAOP || value == D3DTOP_DISABLE ? S_OK : D3DERR_NOTAVAILABLE;
      field = args->State == D3DDDITSS_COLOROP ? s->fixedPixel.stages[index].color.data() : s->fixedPixel.stages[index].alpha.data();
      fixedField = true;
      break;
   case D3DDDITSS_COLORARG1: case D3DDDITSS_COLORARG2: case D3DDDITSS_ALPHAARG1: case D3DDDITSS_ALPHAARG2:
      if (!fixed_argument_valid(value)) return E_INVALIDARG;
      if (args->Stage >= fixed_texture_stages) return (value & D3DTA_SELECTMASK) <= D3DTA_TEXTURE ? S_OK : D3DERR_NOTAVAILABLE;
      field = args->State <= D3DDDITSS_COLORARG2 ? &s->fixedPixel.stages[index].color[1 + args->State - D3DDDITSS_COLORARG1]
                                                 : &s->fixedPixel.stages[index].alpha[1 + args->State - D3DDDITSS_ALPHAARG1];
      fixedField = true;
      break;
   case D3DDDITSS_ADDRESSU: case D3DDDITSS_ADDRESSV: case D3DDDITSS_ADDRESSW:
      if (!sampler_address_valid(value)) return E_INVALIDARG;
      field = args->State == D3DDDITSS_ADDRESSU ? &sampling.addressU :
              args->State == D3DDDITSS_ADDRESSV ? &sampling.addressV : &sampling.addressW;
      break;
   case D3DDDITSS_MINFILTER: case D3DDDITSS_MAGFILTER: case D3DDDITSS_MIPFILTER:
      if (!sampler_filter_valid(value, args->State == D3DDDITSS_MIPFILTER)) return D3DERR_NOTAVAILABLE;
      field = args->State == D3DDDITSS_MINFILTER ? &sampling.minFilter :
              args->State == D3DDDITSS_MAGFILTER ? &sampling.magFilter : &sampling.mipFilter;
      break;
   case D3DDDITSS_BORDERCOLOR: field = &sampling.borderColor; break;
   case D3DDDITSS_MIPMAPLODBIAS:
      if (!sampler_bias_valid(value)) return E_INVALIDARG;
      field = &sampling.lodBias;
      break;
   case D3DDDITSS_BUMPENVMAT00: case D3DDDITSS_BUMPENVMAT01:
   case D3DDDITSS_BUMPENVMAT10: case D3DDDITSS_BUMPENVMAT11:
   case D3DDDITSS_BUMPENVLSCALE: case D3DDDITSS_BUMPENVLOFFSET: {
      if (args->Stage >= fixed_texture_stages) return value == 0 ? S_OK : D3DERR_NOTAVAILABLE;
      const float number = sampler_float(value);
      if (!std::isfinite(number)) return E_INVALIDARG;
      const bool matrix = args->State <= D3DDDITSS_BUMPENVMAT11;
      const UINT field = UINT(args->State - (matrix ? D3DDDITSS_BUMPENVMAT00 : D3DDDITSS_BUMPENVLSCALE));
      if (dev->bump.set(index, matrix ? field : 4 + field, number)) {
         // Pixel shaders of the application read the stages, generated ones constants.
         buffer_changed(dev, ShaderStage::Pixel, ShaderBuffer::TextureStage);
         s->fixedConstants[1][4 * ((matrix ? fixed_bump_register : fixed_luminance_register) + index) + field] = number;
         ++s->fixedShaders[1].constantVersion;
         generated_floats_changed(dev, ShaderStage::Pixel);
      }
      return S_OK;
   }
   case D3DDDITSS_CONSTANT:
      if (args->Stage >= fixed_texture_stages) return value == 0 ? S_OK : D3DERR_NOTAVAILABLE;
      fixed_color_constant(dev, fixed_stage_register + index, value);
      return S_OK;
   case D3DDDITSS_DMAPOFFSET: case D3DDDITSS_ELEMENTINDEX:
      return value == 0 ? S_OK : D3DERR_NOTAVAILABLE;
   case D3DDDITSS_COLORARG0: case D3DDDITSS_ALPHAARG0:
      if (!fixed_argument_valid(value)) return E_INVALIDARG;
      if (args->Stage >= fixed_texture_stages) return value == D3DTA_CURRENT ? S_OK : D3DERR_NOTAVAILABLE;
      field = args->State == D3DDDITSS_COLORARG0 ? &s->fixedPixel.stages[index].color[3] : &s->fixedPixel.stages[index].alpha[3];
      fixedField = true;
      break;
   case D3DDDITSS_MAXANISOTROPY:
      if (!value || value > std::max(1u, UINT(dev->slot.state->caps->maxSamplerAnisotropy))) return E_INVALIDARG;
      field = &sampling.maxAnisotropy;
      break;
   case D3DDDITSS_MAXMIPLEVEL: field = &sampling.maxMip; break;
   case D3DDDITSS_SRGBTEXTURE: // View choice, not a different VkSampler.
      if (sampling.srgb != bool(value)) {
         sampling.srgb = value != 0;
         dev->stale |= STALE_TEXTURE << index;
      }
      return S_OK;
   case D3DDDITSS_TEXCOORDINDEX: {
      if (args->Stage >= fixed_texture_stages) return value == 0 ? S_OK : D3DERR_NOTAVAILABLE;
      const UINT coordinate = value & 0xffffu;
      if (coordinate >= fixed_texture_stages || (value >> 16) > 4) return D3DERR_NOTAVAILABLE;
      // The system vertex converter emits camera/reflection/sphere texgen.
      // Application vertex shaders and POSITIONT inputs ignore those flags;
      // only the coordinate-set index is needed by our transformed fallback.
      if (s->coordinateIndex[index] != coordinate) {
         s->coordinateIndex[index] = coordinate;
         s->fixedVertexDirty = true;
         if (!(active_shader_mask(dev, *s) & 1)) dev->stale |= STALE_SHADERS;
      }
      return S_OK;
   }
   case D3DDDITSS_TEXTURETRANSFORMFLAGS:
      if (args->Stage >= fixed_texture_stages) return value == 0 ? S_OK : D3DERR_NOTAVAILABLE;
      if ((value & ~0x107u) || (value & 7) > 4 ||
          ((value & D3DTTFF_PROJECTED) && (value & 7) == 1)) return D3DERR_NOTAVAILABLE;
      if (s->textureTransforms[index] != value) {
         s->textureTransforms[index] = value;
         s->fixedPixelDirty = true;
         s->fixedVertexDirty = true;
         if (active_shader_mask(dev, *s) != 3) dev->stale |= STALE_SHADERS;
         const uint32_t mask = 1u << index;
         const uint32_t projected = (value & D3DTTFF_PROJECTED) ? mask : 0u;
         if ((dev->projectedSamplers & mask) != projected) {
            dev->projectedSamplers = (dev->projectedSamplers & ~mask) | projected;
            dev->samplerBindingDirty[uint32_t(ShaderStage::Pixel)] |= mask;
            buffer_changed(dev, ShaderStage::Pixel, ShaderBuffer::Sampler);
         }
      }
      return S_OK;
   case D3DDDITSS_RESULTARG:
      if (args->Stage >= fixed_texture_stages) return value == D3DTA_CURRENT ? S_OK : D3DERR_NOTAVAILABLE;
      if (value != D3DTA_CURRENT && value != D3DTA_TEMP) return D3DERR_NOTAVAILABLE;
      field = &s->fixedPixel.stages[index].result;
      fixedField = true;
      break;
   default: return D3DERR_NOTAVAILABLE;
   }
   if (*field != value) {
      *field = value;
      if (fixedField) {
         fixed_pixel_changed(dev);
      } else {
         sampling.dirty = true;
         dev->stale |= STALE_TEXTURE << index;
      }
   }
   return S_OK;
}

static HRESULT cached_sampler(LegacyDevice *dev, const SamplerDescription &key, Sampler **out)
{
   auto &state = *dev->draw;
   auto &cache = state.samplerCache;
   auto found = cache.find(key);
   if (found != cache.end()) { *out = &found->second; return S_OK; }

   // At most twenty sampler slots can be bound. Keep ample room for the
   // device's other samplers and for GPU retirement of evicted entries.
   constexpr size_t limit = 128;
   static_assert(legacy_sampler_count < limit);
   if (cache.size() == limit) {
      auto victim = std::find_if(cache.begin(), cache.end(), [&](const auto &entry) {
         return std::none_of(state.samplers.begin(), state.samplers.end(),
            [&](const SamplingState &slot) { return slot.sampler == &entry.second; });
      });
      assert(victim != cache.end());
      dev->graphics.pfnDestroySampler(dev->handle(), {&victim->second});
      cache.erase(victim);
      if (FAILED(dev->error)) return dev->error;
   }
   try {
      found = cache.try_emplace(key).first;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
   D3D10_DDI_SAMPLER_DESC desc{};
   desc.Filter = static_cast<D3D10_DDI_FILTER>(key.filter);
   desc.AddressU = static_cast<D3D10_DDI_TEXTURE_ADDRESS_MODE>(key.addressU);
   desc.AddressV = static_cast<D3D10_DDI_TEXTURE_ADDRESS_MODE>(key.addressV);
   desc.AddressW = static_cast<D3D10_DDI_TEXTURE_ADDRESS_MODE>(key.addressW);
   desc.MipLODBias = key.bias;
   desc.MinLOD = key.minLOD;
   desc.MaxLOD = key.maxLOD;
   desc.MaxAnisotropy = key.maxAnisotropy;
   desc.ComparisonFunc = D3D10_DDI_COMPARISON_ALWAYS;
   std::copy(key.border.begin(), key.border.end(), desc.BorderColor);
   dev->graphics.pfnCreateSampler(dev->handle(), &desc, {&found->second}, {});
   if (FAILED(dev->error)) { cache.erase(found); return dev->error; }
   *out = &found->second;
   return S_OK;
}

// Shared binding only: never bind the fixed-function shaders or their CB0 here.
static HRESULT texture_sampler(LegacyDevice *dev, SamplingState &s, Surface *texture, Stage stage, UINT index,
                               UINT dimension = 0, bool dynamic = false)
{
   if (texture && texture->textureDimension() != dimension) return D3DERR_INVALIDCALL;
   D3D10DDI_HSHADERRESOURCEVIEW srv{};
   if (texture) {
      HRESULT hr = prepare_texture(texture);
      if (FAILED(hr)) return hr;
      if (texture->target) {
         for (UINT i = 0; i < max_render_targets; ++i) {
            if (dev->targets[i] != texture) continue;
            if (!(dev->draw->copiedTargets & (1u << i))) {
               hr = snapshot_target(texture);
               if (FAILED(hr)) return hr;
               dev->draw->copiedTargets |= 1u << i;
            }
            texture = texture->feedback.get();
            break;
         }
      }
      if (SUCCEEDED(hr) && s.srgb && !texture->srgbReady) hr = texture_view(texture, true, &srv);
      if (FAILED(hr)) return hr;
      srv = {s.srgb ? texture->srgbView : texture->view};
   }
   auto &table = dev->graphics;
   const auto h = dev->handle();
   if (s.dirty) {
      const auto &caps = *dev->slot.state->caps;
      // The flag only affects cube views, so changing texture dimensions does
      // not need a different sampler or a new per-draw qualification pass.
      const auto effective = s.description(UINT(caps.maxSamplerAnisotropy), caps.maxSamplerLodBias, caps.nonSeamlessCubeMap);
      const HRESULT hr = cached_sampler(dev, effective, &s.sampler);
      if (FAILED(hr)) {
         const D3D10DDI_HSAMPLER empty{};
         const auto set = stage == STAGE_VS ? table.pfnVsSetSamplers : table.pfnPsSetSamplers;
         set(h, index, 1, &empty);
         s.sampler = nullptr;
         return hr;
      }
      s.dirty = false;
   }
   if (dev->replaceTexture) {
      auto *view = static_cast<View *>(srv.pDrvPrivate);
      if (!dynamic) {
         dev->replaceTexture(dev->slot.state, stage, shader_texture_slot(index, dimension), view, index, s.sampler);
      } else for (UINT i = 0; i < 3; ++i) {
         dev->replaceTexture(dev->slot.state, stage, shader_texture_slot(index, i), i == dimension ? view : nullptr, index, s.sampler);
      }
      return S_OK;
   }
   D3D10DDI_HSAMPLER sampler{s.sampler};
   const auto resources = stage == STAGE_VS ? table.pfnVsSetShaderResources : table.pfnPsSetShaderResources;
   const auto samplers = stage == STAGE_VS ? table.pfnVsSetSamplers : table.pfnPsSetSamplers;
   if (dynamic) {
      D3D10DDI_HSHADERRESOURCEVIEW views[3]{};
      views[dimension] = srv;
      resources(h, shader_texture_slot(index, 0), 3, views);
   } else resources(h, shader_texture_slot(index, dimension), 1, &srv);
   samplers(h, index, 1, &sampler);
   return dev->error;
}

// What the common device has of the textures of a stage, for shaders bound
// later: a bit for each shader_texture_slot() which is as a shader needs it
// that declares this dimension, and one for each sampler of a pixel shader
// whose three slots are as one needs them that declares none.
constexpr uint64_t dynamic_texture_bit(UINT index) { return uint64_t(1) << (3 * pixel_sampler_count + index); }
constexpr uint64_t texture_bits(UINT index)
{
   return uint64_t(7) << shader_texture_slot(index, 0) | dynamic_texture_bit(index);
}

// The samplers whose textures the device lacks for this shader.
static uint32_t missing_textures(const Shader &shader, uint64_t handed)
{
   uint32_t samplers = 0;
   for (uint64_t slots = (uint64_t(shader.srvMask[1]) << 32 | shader.srvMask[0]) & ~handed; slots;) {
      const UINT index = UINT(__builtin_ctzll(slots)) / 3;
      slots &= ~texture_bits(index);
      const bool dynamic = shader_texture_dimension(index, shader.srvMask) == dynamic_texture_dimension;
      if (!dynamic || !(handed & dynamic_texture_bit(index))) samplers |= 1u << index;
   }
   return samplers;
}

// Those of the given STALE_TEXTURES which the shaders read, and with
// STALE_SHADERS all others which the device lacks for them. Without it they
// are the shaders of the previous draw: it left the same bits for textures of
// the same kinds.
template<ShaderStage legacyStage>
[[gnu::noinline]]
static HRESULT hand_textures(LegacyDevice *dev, DrawState &s, const Shader &shader, uint32_t samplers, bool switched)
{
   auto &handed = s.handedTextures[UINT(legacyStage)];
   for (; samplers; samplers &= samplers - 1) {
      const UINT index = __builtin_ctz(samplers);
      UINT dimension = shader_texture_dimension(index, shader.srvMask);
      if (dimension == 3) continue;
      const UINT slot = shader_sampler_base(legacyStage) + index;
      auto *texture = dev->sampled[slot];
      const bool dynamic = dimension == dynamic_texture_dimension;
      if (dynamic) dimension = texture ? texture->textureDimension() : 0;
      const HRESULT hr = texture_sampler(dev, s.samplers[slot], texture,
         legacyStage == ShaderStage::Vertex ? STAGE_VS : STAGE_PS, index, dimension, dynamic);
      if (FAILED(hr)) return hr;
      if (!switched) continue;
      handed &= ~texture_bits(index);
      handed |= uint64_t(1) << shader_texture_slot(index, dimension);
      if (dynamic) handed |= texture ? dynamic_texture_bit(index) : texture_bits(index);
   }
   return S_OK;
}

// Mostly there is nothing to hand over for a stage, so only finding that out
// happens in line.
template<ShaderStage legacyStage>
[[gnu::always_inline]]
static inline HRESULT stage_textures(LegacyDevice *dev, DrawState &s, const Shader &shader, uint32_t stale)
{
   auto &handed = s.handedTextures[UINT(legacyStage)];
   const uint32_t changed = stale >> shader_sampler_base(legacyStage) & shader_sampler_mask(legacyStage);
   for (uint32_t unread = changed & ~shader.samplerMask; unread; unread &= unread - 1)
      handed &= ~texture_bits(__builtin_ctz(unread));
   uint32_t samplers = changed & shader.samplerMask;
   const bool switched = stale & STALE_SHADERS;
   if (switched && (shader.samplerMask & ~changed)) samplers |= missing_textures(shader, handed);
   return samplers ? hand_textures<legacyStage>(dev, s, shader, samplers, switched) : S_OK;
}

static inline HRESULT programmable_textures(LegacyDevice *dev, DrawState &s, uint32_t stale)
{
   const HRESULT hr = stage_textures<ShaderStage::Vertex>(dev, s, *s.vertex, stale);
   return FAILED(hr) ? hr : stage_textures<ShaderStage::Pixel>(dev, s, *s.pixel, stale);
}

static HRESULT vertex_buffer(LegacyDevice *dev, VertexStream &s, UINT bytes, uint32_t *initial = nullptr,
                             UINT bind = D3D10_DDI_BIND_VERTEX_BUFFER)
{
   if (initial && bytes != sizeof(*initial)) return E_INVALIDARG;
   if (bytes <= s.capacity)
      return S_OK;
   if (s.capacity) {
      dev->graphics.pfnDestroyResource(dev->handle(), {s.vertices});
      s.capacity = 0;
      if (FAILED(dev->error))
         return dev->error;
   }
   D3D10DDI_MIPINFO mip{bytes, 1, 1, bytes, 1, 1};
   const D3D10_DDIARG_SUBRESOURCE_UP data{initial, bytes, bytes};
   D3D10DDIARG_CREATERESOURCE desc{};
   desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
   desc.Usage = initial ? D3D10_DDI_USAGE_IMMUTABLE : D3D10_DDI_USAGE_DYNAMIC;
   desc.BindFlags = bind;
   desc.MapFlags = initial ? 0 : D3D10_DDI_CPU_ACCESS_WRITE;
   desc.pInitialDataUP = initial ? &data : nullptr;
   desc.pMipInfoList = &mip;
   desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
   dev->graphics.pfnCreateResource(dev->handle(), &desc, {s.vertices}, {});
   if (SUCCEEDED(dev->error))
      s.capacity = bytes;
   return dev->error;
}

static inline HRESULT bind_vertex_buffers(LegacyDevice *dev, NativeLayout &layout, D3D10DDI_HRESOURCE *vertices,
                                   UINT *strides, UINT *starts)
{
   if (FAILED(dev->error)) return dev->error;
   if (layout.whiteSlot != UINT_MAX) {
      uint32_t white = 0xffffffffu;
      auto &buffer = dev->draw->whiteDiffuse;
      const HRESULT hr = vertex_buffer(dev, buffer, sizeof(white), &white);
      if (FAILED(hr)) return hr;
      vertices[layout.whiteSlot] = {buffer.vertices};
      strides[layout.whiteSlot] = 0;
      starts[layout.whiteSlot] = 0;
   }
   if (layout.nullSlot != UINT_MAX) {
      vertices[layout.nullSlot] = {};
      strides[layout.nullSlot] = 0;
      starts[layout.nullSlot] = 0;
   }
   const auto h = dev->handle();
   dev->graphics.pfnIaSetInputLayout(h, {&layout.layout});
   if (layout.bindingMask)
      dev->graphics.pfnIaSetVertexBuffers(h, 0, layout.bindings(), vertices, strides, starts);
   return dev->error;
}

struct IndexSpan {
   const BYTE *data;
   uint64_t start;
   uint64_t bytes;
   UINT size, minimum, vertices;
   Surface *buffer = nullptr; // Only owned resource indices can reuse GPU storage.
};

// The bounds of a window in a buffer of ours which is not locked, scanned
// once after every write.
[[gnu::noinline]]
static IndexBounds scan_index_bounds(Surface *buffer, UINT start, UINT count)
{
   const IndexBoundsCache::Window key{buffer->bufferUpload.contentVersion, start, count};
   const auto *known = buffer->indexBounds.find_displaced(key);
#ifndef TGD3D_VERIFY_INDEX_CACHE
   if (known) return *known;
#else
   if (!known) known = buffer->indexBounds.find(key);
#endif
   const auto bounds = index_bounds(buffer->bufferData() + start, count, buffer->indexSize);
   if (!known) buffer->indexBounds.store(key, bounds, buffer->width / buffer->indexSize);
   else if (known->low != bounds.low || known->high != bounds.high) std::abort();
   return bounds;
}

// Mostly a draw of a mesh asks again for what an earlier one had scanned.
[[gnu::always_inline]]
static inline IndexBounds buffer_index_bounds(Surface *buffer, UINT start, UINT count)
{
#ifndef TGD3D_VERIFY_INDEX_CACHE
   if (const auto *known = buffer->indexBounds.find({buffer->bufferUpload.contentVersion, start, count})) return *known;
#endif
   return scan_index_bounds(buffer, start, count);
}

static IndexValidation validate_indices(const IndexSpan &span, UINT count, D3DPRIMITIVETYPE primitive,
                                        BYTE *upload = nullptr)
{
   const IndexWindow window{count, span.size, span.minimum, span.vertices, primitive == D3DPT_TRIANGLESTRIP};
   const BYTE *values = span.data + size_t(span.start);
   // Borrowed memory and an outstanding writable Lock have no observable write epoch.
   Surface *owner = span.buffer && !span.buffer->external && !span.buffer->locked ? span.buffer : nullptr;
   if (!owner) return upload ? copy_index_window(upload, values, window) :
                               check_index_window(index_bounds(values, count, span.size), window);
   const auto result = check_index_window(buffer_index_bounds(owner, UINT(span.start), count), window);
   if (upload && result.valid) std::memcpy(upload, values, size_t(count) * span.size);
   return result;
}

static HRESULT upload_indices(LegacyDevice *dev, DrawState &s, const IndexSpan &indices, UINT count,
                              D3D10DDI_HRESOURCE *binding, UINT *offset, D3DPRIMITIVETYPE primitive, IndexValidation *validation)
{
   const UINT bytes = count * indices.size; // count is bounded by max_primitives.
   // A small borrowed strip fits in one snapshot. A cut can gather without
   // allocating an IB; a clean snapshot stays valid across the Map callback.
   constexpr UINT snapshotCount = 256;
   alignas(UINT) BYTE stripSnapshot[snapshotCount * sizeof(UINT)];
   const bool smallStrip = primitive == D3DPT_TRIANGLESTRIP && count <= snapshotCount &&
      (!indices.buffer || indices.buffer->external || indices.buffer->locked);
   if (smallStrip) {
      std::memcpy(stripSnapshot, indices.data + size_t(indices.start), bytes);
      IndexSpan snapshot{stripSnapshot, 0, bytes, indices.size, indices.minimum, indices.vertices};
      *validation = validate_indices(snapshot, count, primitive);
      if (!validation->valid || validation->stripCut) return S_OK;
   }
   const bool pooled = bytes <= vertex_ring_bytes / 2;
   VertexStream &storage = pooled ? s.indexRing : s.largeIndices;
   HRESULT hr = vertex_buffer(dev, storage, pooled ? vertex_ring_bytes : bytes, nullptr, D3D10_DDI_BIND_INDEX_BUFFER);
   if (FAILED(hr)) return hr;
   *binding = {storage.vertices};
   const UINT aligned = (bytes + 15u) & ~15u;
   const bool append = pooled && s.indexCursor && aligned <= vertex_ring_bytes - s.indexCursor;
   *offset = append ? s.indexCursor : 0;
   auto &table = dev->graphics;
   D3D10DDI_MAPPED_SUBRESOURCE map{};
   if (append)
      table.pfnDynamicIABufferMapNoOverwrite(dev->handle(), *binding, 0, D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &map);
   else
      table.pfnDynamicIABufferMapDiscard(dev->handle(), *binding, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &map);
   if (FAILED(dev->error)) return dev->error;
   BYTE *dst = static_cast<BYTE *>(map.pData) + *offset;
   if (smallStrip) std::memcpy(dst, stripSnapshot, bytes);
   else *validation = validate_indices(indices, count, primitive, dst);
   table.pfnDynamicIABufferUnmap(dev->handle(), *binding, 0);
   if (pooled && SUCCEEDED(dev->error)) s.indexCursor = *offset + aligned;
   return dev->error;
}

// The programmable stages this draw executes, not merely the API bindings.
// D3DDECLUSAGE_POSITIONT disables vertex processing, including a vertex shader
// that stays bound and takes effect again with the next untransformed declaration.
static UINT active_shader_mask(const LegacyDevice *dev, const DrawState &s)
{
   const UINT bound = programmable_shader_mask(dev);
   return s.decl && s.decl->positionT ? bound & ~1u : bound;
}

// The rest of the key of a generated pixel shader. What it says about stages
// behind the last active one means nothing.
static void complete_stages(const LegacyDevice *dev, const DrawState &s, UINT shaderMask, FixedPixelKey &key)
{
   for (UINT i = 0; i < fixed_texture_stages; ++i) {
      const auto *texture = dev->sampled[i];
      key.stages[i].dimension = texture ? texture->textureDimension() + 2 : 0;
      const UINT count = s.textureTransforms[i] & 7u;
      key.stages[i].projected = (s.textureTransforms[i] & D3DTTFF_PROJECTED) ?
         ((shaderMask & 1) || !count ? 4u : count) : 0;
      if (!key.active(i)) break;
   }
}

static HRESULT APIENTRY validate_device(HANDLE handle, D3DDDIARG_VALIDATETEXTURESTAGESTATE *result)
{
   if (!handle || !result) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   auto *s = draw_state(dev);
   if (!s) return E_OUTOFMEMORY;
   try {
      const UINT mask = active_shader_mask(dev, *s);
      // Every accepted combiner is lowered to one pixel shader by the same
      // generator used for drawing. Validate without requiring a vertex buffer,
      // compiling a GPU shader, changing bindings or submitting work.
      if (!(mask & 2)) {
         auto key = s->fixedPixel;
         complete_stages(dev, *s, mask, key);
         if (fixed_pixel_code(key).empty()) return D3DERR_NOTAVAILABLE;
      }
      result->NumPasses = 1;
      return S_OK;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

template<typename Key>
static HRESULT choose_generated(GeneratedShaders<Key> &shaders, const Key &key, std::vector<uint32_t> (*generate)(const Key &),
                                ShaderStage stage, FixedShader &fixed)
{
   for (auto *known : shaders.recent)
      if (known && known->first == key) { fixed.shader = &known->second; return S_OK; }
   auto found = shaders.all.find(key);
   if (found == shaders.all.end()) {
      const std::vector<uint32_t> code = generate(key);
      GeneratedShader shader;
      for (const auto &known : shaders.all) // Another combination may come to the same program: share it.
         if (known.second.source->code() == code) { shader = known.second; break; }
      if (!shader.source) {
         ShaderError error;
         shader.source = ShaderSource::snapshot(code.data(), code.size() * sizeof(uint32_t), stage, error);
         if (!shader.source) return D3DERR_NOTAVAILABLE;
      }
      found = shaders.all.emplace(key, std::move(shader)).first;
   }
   shaders.recent[shaders.oldest++ % shaders.recent.size()] = &*found;
   fixed.shader = &found->second;
   return S_OK;
}

// Chooses the shaders for the stages where a draw has none of the application's.
static HRESULT prepare_generated(LegacyDevice *dev, DrawState &s, UINT shaderMask)
{
   try {
      s.fixedPixelDirty |= ((s.previousFixedMask ^ shaderMask) & 1u) != 0;
      s.previousFixedMask = shaderMask;
      const bool legacyProjection = legacy_pixel_projection(dev);
      s.fixedVertexDirty |= s.previousLegacyProjection != legacyProjection;
      s.previousLegacyProjection = legacyProjection;
      if (!(shaderMask & 1) && s.fixedVertexDirty) {
         auto key = s.decl->fixedVertex;
         key.coordinateIndex = s.coordinateIndex;
         if (legacyProjection)
            for (UINT i = 0; i < fixed_texture_stages; ++i)
               if (s.textureTransforms[i] & D3DTTFF_PROJECTED)
                  key.projected[i] = (s.textureTransforms[i] & 7u) ? s.textureTransforms[i] & 7u : 4u;
         const HRESULT hr = choose_generated(s.vertexShaders, key, fixed_transformed_vertex_code, ShaderStage::Vertex, s.fixedShaders[0]);
         if (FAILED(hr)) return hr;
         s.fixedVertexDirty = false;
      }
      if (!(shaderMask & 2) && s.fixedPixelDirty) {
         complete_stages(dev, s, shaderMask, s.fixedPixel);
         const HRESULT hr = choose_generated(s.pixelShaders, s.fixedPixel, fixed_pixel_code, ShaderStage::Pixel, s.fixedShaders[1]);
         if (FAILED(hr)) return hr;
         s.fixedPixelDirty = false;
      }
      return S_OK;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

static bool valid_span(const BYTE *data, uint64_t bytes, uint64_t start, uint64_t length)
{
   if (!data || !length || start > bytes || length > bytes - start)
      return false;
   const uint64_t addressRoom = UINTPTR_MAX - reinterpret_cast<uintptr_t>(data);
   return start <= addressRoom && length - 1 <= addressRoom - start;
}

struct LineStyle { bool smooth = false, inclusive = false; };

static LineStyle line_style(const LegacyDevice *dev, const DrawState &s, D3DPRIMITIVETYPE primitive)
{
   if (primitive != D3DPT_LINELIST && primitive != D3DPT_LINESTRIP) return {};
   // D3D9 ignores this state for multisample targets: their lines are aliased.
   const bool smooth = s.antialiasedLine && dev->targets[0]->samples == VK_SAMPLE_COUNT_1_BIT;
   // Last-pixel inclusion applies to diamond lines. Alpha-antialiased lines
   // keep their native rectangular coverage, including both end caps.
   return {smooth, !smooth && s.lastPixel};
}

// Whether the bound state allows this kind of draw.
static DrawResult check_state(const LegacyDevice *dev, const DrawState *s, D3DPRIMITIVETYPE primitive, bool indices)
{
   if (!dev->targets[0] || dev->targets[0]->subLocked(dev->targetSubresources[0]) || !s || !s->decl) return D3DERR_INVALIDCALL;
   const bool nativeVertex = (active_shader_mask(dev, *s) & 1) != 0;
   // Bindings may be changed one at a time; validate the assembled draw set.
   for (UINT i = 1; i < max_render_targets; ++i) {
      const auto *target = dev->targets[i];
      if (target && (target->subLocked(dev->targetSubresources[i]) || target->subWidth(dev->targetSubresources[i]) != dev->targets[0]->subWidth(dev->targetSubresources[0]) ||
                     target->subHeight(dev->targetSubresources[i]) != dev->targets[0]->subHeight(dev->targetSubresources[0]) ||
                     target->samples != dev->targets[0]->samples)) return D3DERR_INVALIDCALL;
   }
   if (dev->depthTarget && (dev->depthTarget->locked || dev->depthTarget->width < dev->targets[0]->subWidth(dev->targetSubresources[0]) ||
       dev->depthTarget->height < dev->targets[0]->subHeight(dev->targetSubresources[0]) ||
       dev->depthTarget->samples != dev->targets[0]->samples)) return D3DERR_INVALIDCALL;
   if (s->indexedInstances && (!nativeVertex || !indices)) return D3DERR_NOTAVAILABLE;
   // Untransformed vertices need a vertex shader: the system converter supplies
   // one for hardware fixed function, and software processing emits POSITIONT.
   if (!s->decl->positionT && !nativeVertex)
      return D3DERR_NOTAVAILABLE;
   const bool line = primitive == D3DPT_LINELIST || primitive == D3DPT_LINESTRIP;
   if (!line && primitive != D3DPT_POINTLIST && primitive != D3DPT_TRIANGLELIST && primitive != D3DPT_TRIANGLESTRIP && primitive != D3DPT_TRIANGLEFAN)
      return D3DERR_NOTAVAILABLE;
   const LineStyle style = line_style(dev, *s, primitive);
   const auto &caps = *dev->slot.state->caps;
   if (line && !style.smooth && !caps.bresenhamLines) return D3DERR_NOTAVAILABLE;
   if (style.inclusive && (!caps.geometryShader || !caps.depthClamp)) return D3DERR_NOTAVAILABLE;
   if (style.smooth && !caps.smoothLines) return D3DERR_NOTAVAILABLE;
   if (primitive == D3DPT_POINTLIST && indices) return D3DERR_INVALIDCALL;
   if (primitive == D3DPT_POINTLIST && !caps.pointClippingUserOnly) return D3DERR_NOTAVAILABLE;
   return S_OK;
}

// These objects change in place. Binding the same one again tells the common
// device nothing, so who changes one also marks what depends on it as dirty.
static void bind_rasterizer(LegacyDevice *dev, DrawState &s)
{
   const auto h = dev->handle();
   const auto &v = s.viewport;
   // Preserve integer viewport bounds even when API scissoring is disabled;
   // the shifted Vulkan viewport must not cover an extra edge pixel.
   RECT area = {LONG(v.X), LONG(v.Y), LONG(v.X + v.Width), LONG(v.Y + v.Height)};
   if (s.raster.desc.ScissorEnable) { RECT clipped{}; IntersectRect(&clipped, &area, &s.scissor); area = clipped; }
   s.nativeRaster = s.raster;
   s.nativeRaster.desc.ScissorEnable = TRUE;
   const D3D10_DDI_RECT scissor{area.left, area.top, area.right, area.bottom};
   dev->graphics.pfnSetScissorRects(h, 1, 0, &scissor);
   dev->graphics.pfnSetRasterizerState(h, {&s.nativeRaster});
}

static void bind_depth(LegacyDevice *dev, DrawState &s)
{
   if (!s.depthEncoded) {
      s.depth.desc = s.depthParameters.description(dev->depthTarget != nullptr, dev->depthTarget && dev->depthTarget->stencil);
      dev->slot.state->dirty |= DIRTY_DEPTH_STENCIL;
      s.depthEncoded = true;
   }
   dev->graphics.pfnSetDepthStencilState(dev->handle(), {&s.depth}, s.depthParameters.reference);
}

static void bind_blend(LegacyDevice *dev, DrawState &s)
{
   if (!s.blendEncoded) {
      const auto &p = s.blendParameters;
      const VkColorBlendEquationEXT equation = p.equation();
      for (UINT i = 0; i < max_render_targets; ++i) {
         s.blend.desc.BlendEnable[i] = p.enabled;
         s.blend.desc.RenderTargetWriteMask[i] = p.writeMask[i];
         s.blend.equations[i] = dev->targets[i] && dev->targets[i]->alphaOne() ? p.opaque(equation) : equation;
      }
      s.blend.usesBlendFactor = p.uses_constant(equation);
      s.blend.dualSource = false;
      s.blend.dualSourceEncoded = true;
      if (s.blendColor != p.constant) {
         s.blendColor = p.constant;
         p.constants(s.blendConstant);
      }
      dev->slot.state->dirty |= DIRTY_BLEND;
      s.blendEncoded = true;
   }
   dev->graphics.pfnSetBlendState(dev->handle(), {&s.blend}, s.blendConstant,
                                  dev->targets[0]->samples > 1 ? s.sampleMask : UINT_MAX);
}

static void bind_viewport(LegacyDevice *dev, DrawState &s, bool inclusiveLine)
{
   const auto &v = s.viewport;
   // D3D9 pixel centers differ by half a pixel. Shift the viewport, not every
   // vertex shader: no correction instructions, private CBV, or VS recompile.
   // Generated POSITIONT shaders undo the viewport without another half-pixel shift.
   const float center = 0.5f;
   D3D10_DDI_VIEWPORT viewport{float(v.X) + center, float(v.Y) + center, float(v.Width), float(v.Height),
                               s.depthRange.MinZ, s.depthRange.MaxZ};
   if (inclusiveLine) {
      viewport.TopLeftX -= 1.f;viewport.TopLeftY -= 1.f;
      viewport.Width += 2.f;viewport.Height += 2.f;
   }
   dev->graphics.pfnSetViewports(dev->handle(), 1, 0, &viewport);
}

// The given ones of STALE_OUTPUT.
static void update_output_state(LegacyDevice *dev, DrawState &s, uint32_t stale, bool inclusiveLine = false)
{
   if (stale & STALE_VIEWPORT) bind_viewport(dev, s, inclusiveLine);
   if (stale & STALE_RASTERIZER) bind_rasterizer(dev, s);
   if (stale & STALE_DEPTH) bind_depth(dev, s);
   if (stale & STALE_BLEND) bind_blend(dev, s);
}

// Hands everything but vertices and indices to the common device.
static DrawResult prepare_state(LegacyDevice *dev, DrawState &s, D3DPRIMITIVETYPE primitive, UINT primitives)
{
   const UINT shaderMask = active_shader_mask(dev, s);
   const LineStyle style = line_style(dev, s, primitive);
   dev->points.topology(primitive == D3DPT_POINTLIST);
   if (s.raster.legacySmoothLine != style.smooth) {
      s.raster.legacySmoothLine = style.smooth;
      dev->slot.state->dirty |= DIRTY_RASTERIZER;
   }
   if (bool(s.raster.desc.DepthClipEnable) == style.inclusive) {
      s.raster.desc.DepthClipEnable = !style.inclusive;
      dev->slot.state->dirty |= DIRTY_RASTERIZER;
   }
   if (shaderMask != 3) {
      const HRESULT hr = prepare_generated(dev, s, shaderMask);
      if (FAILED(hr)) return hr;
   }
   HRESULT hr = prepare_programmable_shaders(dev, &s.vertex, &s.pixel, shaderMask == 3 ? nullptr : s.fixedShaders, style.inclusive,
                                             s.decl->positionT);
   if (SUCCEEDED(hr)) hr = prepare_line_shader(dev, s.vertex, s.viewport, s.fixedShaders[0].constantVersion, style.inclusive,
      primitive == D3DPT_LINESTRIP ? primitives - 1 : ~0u);
   if (FAILED(hr)) return hr;
   const DrawResult chosen = choose_layout(dev, s);
   if (FAILED(chosen.value)) return chosen;
   s.handedTextures = {};
   hr = programmable_textures(dev, s, STALE_TEXTURES | STALE_SHADERS);
   if (FAILED(hr)) return hr;
   update_output_state(dev, s, STALE_OUTPUT, style.inclusive);
   for (auto *target : dev->targets)
      if (target) target->shadowCurrent = false;
   if (dev->depthTarget) dev->depthTarget->shadowCurrent = false;
   return dev->error;
}

// Out of line, so that update_state() can be in line.
[[gnu::noinline]]
static HRESULT update_textures(LegacyDevice *dev, DrawState &s, uint32_t stale)
{
   return programmable_textures(dev, s, stale);
}

// The same for no more than STALE_PARTS, after triangles.
static HRESULT update_state(LegacyDevice *dev, DrawState &s, uint32_t stale)
{
   if (stale & (STALE_CONSTANTS | STALE_REGISTERS)) {
      const HRESULT hr = update_shader_constants(dev, s.fixedShaders, stale);
      if (FAILED(hr)) return hr;
   }
   if (stale & STALE_TEXTURES) {
      const HRESULT hr = update_textures(dev, s, stale);
      if (FAILED(hr)) return hr;
   }
   if (stale & STALE_OUTPUT) update_output_state(dev, s, stale);
   return dev->error;
}

// The same with STALE_SHADERS: other shaders of the application or other state
// for generated ones, another vertex declaration, a texture of another kind.
// A failure leaves everything stale, success no more than STALE_BUFFERS, if
// they are or the vertices come in another way.
static DrawResult switch_state(LegacyDevice *dev, DrawState &s, uint32_t stale)
{
   const UINT shaderMask = active_shader_mask(dev, s);
   HRESULT hr = shaderMask != 3 ? prepare_generated(dev, s, shaderMask) : S_OK;
   if (SUCCEEDED(hr)) hr = switch_shaders(dev, &s.vertex, &s.pixel, shaderMask != 3 ? s.fixedShaders : nullptr, s.decl->positionT, stale);
   if (FAILED(hr)) return hr;
   const NativeLayout *native = s.native;
   const DrawResult chosen = choose_layout(dev, s);
   if (FAILED(chosen.value)) return chosen;
   if (s.native != native) stale |= STALE_STREAMS;
   hr = programmable_textures(dev, s, stale);
   if (FAILED(hr)) return hr;
   if (stale & STALE_OUTPUT) update_output_state(dev, s, stale);
   if (SUCCEEDED(dev->error)) dev->stale = stale & STALE_BUFFERS;
   return dev->error;
}

// Finds out what draws with the current layout may read in place.
static void look_at_streams(const LegacyDevice *dev, DrawState &s)
{
   const NativeLayout &native = *s.native;
   s.vertices = s.writtenStreams = 0;
   // Without these, prepare_state() does not take streams with data of instances.
   if (!native.streamMask || native.packedStreams || s.indexedInstances) return;
   UINT vertices = INT32_MAX; // A stream without stride gives all vertices the same.
   for (uint32_t mask = native.streamMask; mask; mask &= mask - 1) {
      const UINT slot = __builtin_ctz(mask), extent = native.extent[slot];
      const auto &stream = s.streams[slot];
      const Surface *buffer = dev->vertexStreams[slot];
      if (!buffer || buffer->external || buffer->locked || !buffer->bufferData() ||
          !resident_vertex_range(buffer->width, stream.stride, stream.streamOffset) ||
          (stream.stride && stream.stride < extent) || extent > buffer->width - stream.streamOffset) return;
      if (stream.stride)
         vertices = std::min(vertices, (buffer->width - stream.streamOffset - extent) / stream.stride + 1);
      if (!buffer->bufferUpload.settled()) s.writtenStreams |= 1u << slot;
   }
   s.vertices = vertices;
}

static void look_at_indices(const LegacyDevice *dev, DrawState &s)
{
   const Surface *buffer = dev->indexStream;
   s.indices = buffer && !buffer->external && !buffer->locked && buffer->bufferData() &&
      resident_index_range(buffer->width, buffer->indexSize, 0) ? buffer->width / buffer->indexSize : 0;
}

// Whether `count` things from `first` on are among the first `limit` ones.
constexpr bool within(UINT first, UINT count, UINT limit) { return count <= limit && first <= limit - count; }

// Line zero is reserved for an unhandled draw. A completed draw may
// return any HRESULT without ever asking submit_draw() to issue it again.
constexpr DrawResult not_in_place{S_OK, 0};

// Hands over whatever has changed but vertices and indices: STALE_SHADERS
// first, since they decide about the streams, and what is left of the rest.
[[gnu::always_inline]]
static inline DrawResult switch_changed(LegacyDevice *dev, DrawState &s, uint32_t stale)
{
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   dev->stale = STALE_ALL; // Whatever a failure leaves behind.
   return switch_state(dev, s, stale);
}

[[gnu::always_inline]]
static inline HRESULT update_changed(LegacyDevice *dev, DrawState &s, uint32_t stale)
{
   dev->begin();
   HRESULT hr = dev->error;
   if (SUCCEEDED(hr) && (stale & STALE_STATE)) {
      dev->stale = STALE_ALL;
      hr = stale & STALE_STATE & ~STALE_REGISTERS ? update_state(dev, s, stale) : update_registers(dev, stale);
      if (SUCCEEDED(hr)) dev->stale = stale & STALE_BUFFERS;
   }
   return hr;
}

// The usual draw of a game: triangles which the GPU fetches from buffers of
// ours as the application bound them, after no more than STALE_PARTS and
// STALE_SHADERS changed. If the draw is another one or may have to be refused
// it has changed nothing which submit_draw() would not do as well.
template<typename Args>
static DrawResult draw_in_place(LegacyDevice *dev, const Args &args)
{
   constexpr bool indexed = std::is_same_v<Args, D3DDDIARG_DRAWINDEXEDPRIMITIVE>;
   const D3DPRIMITIVETYPE primitive = args.PrimitiveType;
   const UINT primitives = args.PrimitiveCount;
   uint32_t stale = dev->stale;
   if ((stale & ~(STALE_PARTS | STALE_SHADERS)) || UINT(primitive) - D3DPT_TRIANGLELIST > UINT(D3DPT_TRIANGLEFAN - D3DPT_TRIANGLELIST) ||
       primitives - 1 >= max_primitives) return not_in_place;
   DrawState &s = *dev->draw;
   const UINT count = primitive == D3DPT_TRIANGLELIST ? primitives * 3 : primitives + 2;
   UINT vertexBase, start = 0, minimum = 0, range = count;
   Surface *buffer = dev->indexStream;
   if constexpr (indexed) {
      vertexBase = UINT(args.BaseVertexIndex);
      start = args.StartIndex;
      minimum = args.MinIndex;
      range = args.NumVertices;
      if (stale & STALE_INDICES) look_at_indices(dev, s);
      if (!within(start, count, s.indices) || !within(minimum, range, max_vertex_index + 1)) return not_in_place;
   } else {
      vertexBase = args.VStart;
   }
   if (stale & STALE_SHADERS) {
      if (indexed ? !range : s.indexedInstances != 0) return not_in_place; // Refused whatever they are.
      const DrawResult switched = switch_changed(dev, s, stale);
      if (FAILED(switched.value)) return switched;
      stale = dev->stale;
   }
   if (stale & STALE_STREAMS) look_at_streams(dev, s);
   // As in submit_draw() the whole range has to exist, not just what is read.
   // A negative first vertex comes out as one beyond INT32_MAX.
   if (!within(vertexBase + minimum, range, s.vertices)) return not_in_place;
   IndexBounds bounds{0, count - 1};
   if (indexed) {
      bounds = buffer_index_bounds(buffer, start * buffer->indexSize, count);
      if (bounds.low < minimum || bounds.high - minimum >= range || // Never within an empty range.
          (primitive == D3DPT_TRIANGLESTRIP && index_strip_cut(bounds.high, buffer->indexSize))) return not_in_place;
   }
   HRESULT hr = update_changed(dev, s, stale);
   if (FAILED(hr)) return hr;

   for (uint32_t mask = s.writtenStreams; mask;) {
      const UINT slot = __builtin_ctz(mask), extent = s.native->extent[slot];
      const auto &stream = s.streams[slot];
      Surface *vertices = dev->vertexStreams[slot];
      const UINT first = stream.streamOffset + (vertexBase + bounds.low) * stream.stride;
      const UINT end = first + (bounds.high - bounds.low) * stream.stride + extent;
      BufferUse use;
      hr = use_buffer(vertices, first, end, uint64_t(bounds.high - bounds.low + 1) * extent <= buffer_copy_limit, &use);
      if (FAILED(hr)) return hr;
      if (use == BufferUse::Copy) return not_in_place;
      if (vertices->bufferUpload.settled()) s.writtenStreams &= ~(1u << slot);
      // Other streams may read from the same buffer.
      mask = use == BufferUse::Again ? s.writtenStreams & ~(1u << slot) : mask & (mask - 1);
   }
   if (indexed && !buffer->bufferUpload.settled()) {
      const UINT first = start * buffer->indexSize, end = first + count * buffer->indexSize;
      BufferUse use;
      hr = use_buffer(buffer, first, end, end - first <= buffer_copy_limit, &use);
      if (FAILED(hr)) return hr;
      if (use == BufferUse::Copy) return not_in_place;
   }

   auto &table = dev->graphics; const auto h = dev->handle();
   if (stale & STALE_STREAMS) {
      D3D10DDI_HRESOURCE vertices[max_vertex_streams];
      UINT strides[max_vertex_streams], starts[max_vertex_streams];
      for (UINT i = 0; i < s.native->bindings(); ++i) {
         const bool used = s.native->streamMask >> i & 1;
         vertices[i] = used ? dev->vertexStreams[i]->resource() : D3D10DDI_HRESOURCE{};
         strides[i] = used ? s.streams[i].stride : 0;
         starts[i] = used ? s.streams[i].streamOffset : 0;
      }
      hr = bind_vertex_buffers(dev, *s.native, vertices, strides, starts);
      if (FAILED(hr)) return hr;
   }
   if (indexed && (stale & STALE_INDICES))
      table.pfnIaSetIndexBuffer(h, buffer->resource(), buffer->indexSize == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, 0);
   dev->stale = indexed ? 0 : stale & STALE_INDICES;
   if (UINT(dev->slot.state->topology) != UINT(primitive))
      table.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY(primitive));
   if (indexed) table.pfnDrawIndexed(h, count, start, INT(vertexBase));
   else table.pfnDraw(h, count, vertexBase);
   return dev->error;
}

// Has the common device read vertices of this size from the whole ring. If it
// has this layout and the ring it also has whatever else belongs to them,
// because bind_vertex_buffers() binds all of that together.
static HRESULT bind_vertex_ring(LegacyDevice *dev, DrawState &s, UINT stride)
{
   NativeLayout &native = *s.native;
   const VertexBinding ring{reinterpret_cast<Resource *>(s.vertexRing.vertices), stride, 0};
   const Device &bound = *dev->slot.state;
   if (bound.inputLayout == &native.layout && bound.vb[0] == ring) return S_OK;
   D3D10DDI_HRESOURCE vertices[max_vertex_streams]{{ring.buffer}};
   UINT strides[max_vertex_streams]{stride}, starts[max_vertex_streams]{};
   return bind_vertex_buffers(dev, native, vertices, strides, starts);
}

constexpr UINT memory_draw_bytes = 64 * 1024;

// Triangles whose vertices come from memory of the application, as those of
// DrawPrimitiveUP() and DrawIndexedPrimitiveUP() do: long runs of small draws
// for interfaces, text and particles. The ring takes them as elements of one
// array, so that draws with vertices of the same size share its binding. Has
// the conditions of draw_in_place() and answers not_in_place like it, also if
// a ring is full or does not exist.
template<bool indexed>
[[gnu::noinline]]
static DrawResult draw_from_memory(LegacyDevice *dev, D3DPRIMITIVETYPE primitive, UINT primitives, UINT firstVertex, UINT firstByte,
                                   const BYTE *indices = nullptr, UINT indexSize = 0, UINT minimum = 0, UINT range = 0)
{
   uint32_t stale = dev->stale;
   if (dev->vertexStreams[0] || (stale & ~(STALE_PARTS | STALE_SHADERS)) ||
       UINT(primitive) - D3DPT_TRIANGLELIST > UINT(D3DPT_TRIANGLEFAN - D3DPT_TRIANGLELIST) || primitives - 1 >= max_primitives)
      return not_in_place;
   DrawState &s = *dev->draw;
   const UINT count = primitive == D3DPT_TRIANGLELIST ? primitives * 3 : primitives + 2;
   const UINT indexBytes = count * indexSize, indexEnd = s.indexCursor + ((indexBytes + 15u) & ~15u);
   if constexpr (indexed) {
      // An index of a strip may mean something else to the common device.
      if (primitive == D3DPT_TRIANGLESTRIP || (indexSize != 2 && indexSize != 4) || !indices ||
          indexBytes - 1 > UINTPTR_MAX - reinterpret_cast<uintptr_t>(indices) || !s.indexCursor || indexEnd > vertex_ring_bytes)
         return not_in_place;
   } else {
      range = count;
   }
   if (s.indexedInstances || !s.ringCursor || range - 1 >= memory_draw_bytes / 4 || !within(minimum, range, max_vertex_index + 1) ||
       firstVertex > max_vertex_index - minimum || firstByte > INT32_MAX) return not_in_place;
   if (stale & STALE_SHADERS) {
      const DrawResult switched = switch_changed(dev, s, stale);
      if (FAILED(switched.value)) return switched;
      stale = dev->stale;
   }
   const BYTE *vertices = s.streams[0].stream;
   const UINT stride = s.streams[0].stride, extent = s.native->extent[0];
   // What the shaders do not read goes along unless it is the larger part.
   if (s.native->streamMask != 1 || !vertices || stride < extent || stride > 2 * extent || stride > 2048 || (stride & 3)) return not_in_place;
   const UINT offset = (firstVertex + minimum) * stride + firstByte, first = (s.ringCursor + stride - 1) / stride;
   UINT bytes = (range - 1) * stride + extent;
   const uintptr_t room = UINTPTR_MAX - reinterpret_cast<uintptr_t>(vertices);
   if (bytes > memory_draw_bytes || first * stride + bytes > vertex_ring_bytes || offset > room || bytes - 1 > room - offset) return not_in_place;

   HRESULT hr = update_changed(dev, s, stale);
   if (FAILED(hr)) return hr;
   dev->stale |= indexed ? STALE_BUFFERS : STALE_STREAMS; // The bindings below are those of this draw.
   auto &table = dev->graphics; const auto h = dev->handle();
   D3D10DDI_MAPPED_SUBRESOURCE mapped{};
   vertices += offset;
   const UINT firstIndex = indexed ? s.indexCursor / 2 >> (indexSize == 4) : 0;
   if constexpr (indexed) {
      const D3D10DDI_HRESOURCE ring{s.indexRing.vertices};
      table.pfnDynamicIABufferMapNoOverwrite(h, ring, 0, D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &mapped);
      if (FAILED(dev->error)) return dev->error;
      const auto window = copy_index_window(static_cast<BYTE *>(mapped.pData) + s.indexCursor, indices, {count, indexSize, minimum, range, false});
      table.pfnDynamicIABufferUnmap(h, ring, 0);
      if (FAILED(dev->error)) return dev->error;
      s.indexCursor = indexEnd;
      if (!window.valid) return E_INVALIDARG;
      // Only the vertices which the indices refer to have to reach the GPU.
      vertices += (window.bounds.low - minimum) * stride;
      minimum = window.bounds.low;
      bytes = (window.bounds.high - minimum) * stride + extent;
      table.pfnIaSetIndexBuffer(h, ring, indexSize == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, 0);
   }
   const D3D10DDI_HRESOURCE ring{s.vertexRing.vertices};
   table.pfnDynamicIABufferMapNoOverwrite(h, ring, 0, D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &mapped);
   if (FAILED(dev->error)) return dev->error;
   s.ringCursor = (first * stride + bytes + 15u) & ~15u;
   copy_vertices(static_cast<BYTE *>(mapped.pData) + first * stride, vertices, bytes);
   table.pfnDynamicIABufferUnmap(h, ring, 0);
   hr = bind_vertex_ring(dev, s, stride);
   if (FAILED(hr)) return hr;
   if (UINT(dev->slot.state->topology) != UINT(primitive))
      table.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY(primitive));
   if constexpr (indexed) table.pfnDrawIndexed(h, count, firstIndex, INT(first - minimum));
   else table.pfnDraw(h, count, first);
   return dev->error;
}

static DrawResult submit_draw(LegacyDevice *dev, D3DPRIMITIVETYPE primitive, UINT primitives, int64_t vertexBase,
                              const IndexSpan *indices, int64_t streamZeroOffset)
{
   // Keep all stream lookups, snapshots and bindings under the caller's DDI scope.
   if (!primitives) return S_OK;
   DrawState *s = dev->draw;
   // Lines and points have some state of their own. They neither rely on what
   // an earlier draw left nor leave anything for the next one.
   const bool triangles = primitive == D3DPT_TRIANGLELIST || primitive == D3DPT_TRIANGLESTRIP || primitive == D3DPT_TRIANGLEFAN;
   const uint32_t stale = triangles ? dev->stale : STALE_ALL;
   const bool complete = stale & ~(STALE_PARTS | STALE_SHADERS);
   if (complete) {
      const DrawResult allowed = check_state(dev, s, primitive, indices != nullptr);
      if (FAILED(allowed.value)) return allowed;
   } else if (s->indexedInstances && !indices) {
      return D3DERR_NOTAVAILABLE;
   }
   if (primitives > max_primitives) return D3DERR_INVALIDCALL;
   const UINT count = vertex_count(primitive, primitives);
   UINT minimum = 0, verticesInRange = count;
   if (indices) {
      if (!indices->vertices || indices->minimum > max_vertex_index ||
          indices->vertices - 1 > max_vertex_index - indices->minimum ||
          (indices->size != 2 && indices->size != 4) ||
          !valid_span(indices->data, indices->bytes, indices->start, uint64_t(count) * indices->size))
         return E_INVALIDARG;
      minimum = indices->minimum;
      verticesInRange = indices->vertices;
   }
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   HRESULT hr = S_OK;
   if (stale & ~STALE_BUFFERS) {
      dev->stale = STALE_ALL; // Whatever a failure leaves behind.
      const DrawResult prepared = complete ? prepare_state(dev, *s, primitive, primitives) :
         stale & STALE_SHADERS ? switch_state(dev, *s, stale) : DrawResult(update_state(dev, *s, stale));
      if (FAILED(prepared.value)) return prepared;
      if (triangles) {
         dev->stale = STALE_BUFFERS;
         // Unless that has been tried already.
         if ((stale & ~STALE_PARTS) && !streamZeroOffset && (!indices || indices->buffer)) {
            const DrawResult result = indices ?
               draw_in_place(dev, D3DDDIARG_DRAWINDEXEDPRIMITIVE{primitive, INT(vertexBase), indices->minimum, indices->vertices,
                                                                UINT(indices->start / indices->size), primitives}) :
               draw_in_place(dev, D3DDDIARG_DRAWPRIMITIVE{primitive, UINT(vertexBase), primitives});
            if (result.line) return result;
         }
      }
   }
   dev->stale |= STALE_BUFFERS; // The bindings below are those of this draw.
   auto *native = s->native;
   auto *layout = &native->layout;
   const uint32_t streamMask = native->streamMask;
   const auto *extents = &native->extent;

   struct Source {
      const BYTE *data;
      UINT offset, records; // Where data lies in a resident buffer.
      int64_t origin;       // Where its vertex zero would lie.
      bool resident, instance;
      UINT uploadBytes, ringBytes;
   } sources[max_vertex_streams]; // Of the streams in use; clearing all of them costs as much as the rest of a draw.
   for (uint32_t mask = streamMask; mask; mask &= mask - 1) {
      const UINT slot = __builtin_ctz(mask), extent = (*extents)[slot];
      auto &stream = s->streams[slot]; auto &source = sources[slot];
      source = {};
      source.instance = (s->instanceMask & (1u << slot)) != 0;
      source.records = source.instance ? (s->instances - 1) / s->divisors[slot] + 1 : count;
      if (stream.stride && stream.stride < extent) return D3DERR_INVALIDCALL;
      source.data = stream.stream;
      uint64_t bytes = UINT64_MAX; // SetStreamSourceUm has no allocation size.
      Surface *buffer = dev->vertexStreams[slot];
      if (buffer) {
         if (buffer->locked && !buffer->allowLockedDraw) return D3DERR_INVALIDCALL;
         source.data = buffer->bufferData();
         if (!source.data) return D3DERR_INVALIDCALL;
         source.data += stream.streamOffset;
         bytes = buffer->width - stream.streamOffset;
      }
      if (!source.data) return D3DERR_INVALIDCALL;
      // The *2 DDIs specify a byte offset for stream zero only. The ordinary
      // DDIs specify a vertex index, scaled independently by every stride.
      const int64_t offset = source.instance ? 0 : (vertexBase + minimum) * stream.stride + (slot ? 0 : streamZeroOffset);
      const UINT range = source.instance ? source.records : verticesInRange;
      const uint64_t span = uint64_t(range - 1) * stream.stride + extent;
      if (offset < 0 || !valid_span(source.data, bytes, uint64_t(offset), span)) return E_INVALIDARG;
      source.data += size_t(offset);
      const uint64_t residentOffset = uint64_t(stream.streamOffset) + uint64_t(offset);
      source.resident = !(native->packedStreams & (1u << slot)) && buffer && !buffer->external && !buffer->locked &&
         resident_vertex_range(buffer->width, stream.stride, residentOffset);
      if (source.resident) source.offset = UINT(residentOffset);
      source.origin = int64_t(stream.streamOffset) + (slot ? 0 : streamZeroOffset);
   }
   // Scan first where nothing has to be copied. Applications often declare the
   // whole buffer; only the vertices the indices refer to have to reach the GPU.
   Surface *indexBuffer = indices ? indices->buffer : nullptr;
   const bool residentIndices = indexBuffer && !indexBuffer->external &&
      !indexBuffer->locked && indexBuffer->indexSize == indices->size &&
      resident_index_range(indexBuffer->width, indices->size, indices->start);
   IndexValidation check{};
   const auto narrow_window = [&] {
      const UINT skipped = check.bounds.low - minimum;
      minimum = check.bounds.low;
      verticesInRange = check.bounds.high - check.bounds.low + 1;
      if (!skipped) return;
      for (uint32_t mask = streamMask & ~s->instanceMask; mask; mask &= mask - 1) {
         const UINT slot = __builtin_ctz(mask);
         sources[slot].data += size_t(skipped) * s->streams[slot].stride;
         sources[slot].offset += skipped * s->streams[slot].stride;
      }
   };
   if (residentIndices) {
      check = validate_indices(*indices, count, primitive);
      if (!check.valid) return E_INVALIDARG;
      narrow_window();
   }
   bool indexed = indices && (streamMask & ~s->instanceMask) && !check.stripCut;
   if (indexed && verticesInRange > count) {
      uint64_t windowBytes = 0;
      for (uint32_t mask = streamMask & ~s->instanceMask; mask; mask &= mask - 1) {
         const UINT slot = __builtin_ctz(mask);
         if (!sources[slot].resident)
            windowBytes += uint64_t(verticesInRange) * native->uploadExtent[slot];
      }
      if (windowBytes > vertex_ring_bytes / 2 || (verticesInRange > 4u * count && windowBytes > 64u * 1024))
         indexed = false;
   }
   D3D10DDI_HRESOURCE ib{};
   UINT indexOffset = 0, firstIndex = 0;
   if (indices && !residentIndices) {
      if (indexed) {
         hr = upload_indices(dev, *s, *indices, count, &ib, &indexOffset, primitive, &check);
         if (FAILED(hr)) {
            // A legacy strip containing the restart word needs no GPU IB.
            if (hr != E_OUTOFMEMORY || FAILED(dev->slot.state->lost) || primitive != D3DPT_TRIANGLESTRIP)
               return hr;
            check = validate_indices(*indices, count, primitive);
            if (check.valid && !check.stripCut) return hr;
            dev->error = S_OK;
         }
      } else {
         check = validate_indices(*indices, count, primitive);
      }
      if (!check.valid) return E_INVALIDARG;
      indexed &= !check.stripCut;
      narrow_window();
   }
   // Bring the GPU buffers up to date before anything is reserved or bound.
   // Another stream of this draw may read from a buffer which forgets what it
   // was asked for, so look at all streams again then.
   for (bool again = true; again;) {
      again = false;
      for (uint32_t mask = streamMask; mask; mask &= mask - 1) {
         const UINT slot = __builtin_ctz(mask);
         auto &source = sources[slot];
         if (!source.resident || (indices && !indexed && !source.instance)) continue;
         const UINT range = source.instance ? source.records : verticesInRange;
         const UINT bytes = (range - 1) * s->streams[slot].stride + (*extents)[slot];
         BufferUse use;
         hr = use_buffer(dev->vertexStreams[slot], source.offset, source.offset + bytes,
                         uint64_t(range) * native->uploadExtent[slot] <= buffer_copy_limit, &use);
         if (FAILED(hr)) return hr;
         source.resident = use != BufferUse::Copy;
         if (!source.resident) dev->vertexStreams[slot]->bufferUpload.copied(bytes);
         again |= use == BufferUse::Again;
      }
   }
   if (indexed && residentIndices) {
      const UINT bytes = count * indices->size;
      BufferUse use;
      hr = use_buffer(indexBuffer, UINT(indices->start), UINT(indices->start) + bytes, bytes <= buffer_copy_limit, &use);
      if (FAILED(hr)) return hr;
      if (use == BufferUse::Copy) {
         indexBuffer->bufferUpload.copied(bytes);
         hr = upload_indices(dev, *s, *indices, count, &ib, &indexOffset, primitive, &check);
         if (FAILED(hr)) return hr;
      } else {
         ib = indexBuffer->resource();
         firstIndex = UINT(indices->start) / indices->size;
      }
   }
   // With all vertices in their GPU buffers the draw addresses them as the
   // application does, so that consecutive draws share their bindings.
   // Copied windows start at the first vertex in use.
   bool direct = !indices || indexed;
   for (uint32_t mask = streamMask & ~s->instanceMask; mask; mask &= mask - 1) {
      const UINT slot = __builtin_ctz(mask);
      const auto &source = sources[slot];
      direct &= source.resident && source.origin >= 0 && source.origin < dev->vertexStreams[slot]->width;
   }
   const int64_t firstVertex = direct ? vertexBase : -int64_t(indexed ? minimum : 0);
   // Reserve all ring-backed streams together. A DISCARD between two streams
   // of this draw would rename the resource before its first stream is bound.
   UINT totalRingBytes = 0;
   for (uint32_t mask = streamMask; mask; mask &= mask - 1) {
      const UINT slot = __builtin_ctz(mask);
      auto &source = sources[slot];
      if (source.resident && (source.instance || !indices || indexed)) continue;
      if (indexed && !source.instance) source.records = verticesInRange;
      const uint64_t bytes = uint64_t(source.records) * native->uploadExtent[slot];
      if (bytes > UINT_MAX) return E_OUTOFMEMORY;
      source.uploadBytes = UINT(bytes);
      if (bytes <= vertex_ring_bytes / 2) {
         const UINT aligned = (UINT(bytes) + 15u) & ~15u;
         if (aligned <= vertex_ring_bytes - totalRingBytes) {
            source.ringBytes = aligned;
            totalRingBytes += aligned;
         }
      }
   }
   // Cursor zero persists until the first successful map, including after a failed DISCARD.
   bool discardRing = !s->ringCursor || totalRingBytes > vertex_ring_bytes - s->ringCursor;
   auto &table = dev->graphics; const auto h = dev->handle();
   D3D10DDI_HRESOURCE vertices[max_vertex_streams];
   UINT strides[max_vertex_streams], starts[max_vertex_streams];
   for (UINT i = 0; i < native->bindings(); ++i) {
      vertices[i] = {};
      strides[i] = starts[i] = 0;
   }
   for (uint32_t mask = streamMask; mask; mask &= mask - 1) {
      const UINT slot = __builtin_ctz(mask);
      auto &stream = s->streams[slot]; const auto &source = sources[slot];
      if (source.resident && (source.instance || !indices || indexed)) {
         vertices[slot] = dev->vertexStreams[slot]->resource(); strides[slot] = stream.stride;
         starts[slot] = direct && !source.instance ? UINT(source.origin) : source.offset;
      } else {
         // Borrowed/locked/wide-stride data retains per-draw ownership. An
         // indexed fallback snapshots every used stream in the same index order.
         const UINT uploadStride = native->uploadExtent[slot];
         VertexStream &backing = source.ringBytes ? s->vertexRing : stream;
         hr = vertex_buffer(dev, backing, source.ringBytes ? vertex_ring_bytes : source.uploadBytes);
         if (FAILED(hr)) return hr;
         vertices[slot] = {backing.vertices}; strides[slot] = uploadStride;
         D3D10DDI_MAPPED_SUBRESOURCE mapped{};
         if (source.ringBytes && !discardRing) {
            starts[slot] = s->ringCursor;
            table.pfnDynamicIABufferMapNoOverwrite(h, vertices[slot], 0, D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &mapped);
         } else {
            table.pfnDynamicIABufferMapDiscard(h, vertices[slot], 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &mapped);
         }
         if (FAILED(dev->error)) return dev->error;
         if (source.ringBytes) {
            s->ringCursor = starts[slot] + source.ringBytes;
            discardRing = false;
         }
         auto *out = static_cast<BYTE *>(mapped.pData) + starts[slot];
         const bool gather = indices && !indexed && !source.instance;
         const bool packed = native->packedStreams & (1u << slot);
         if (!gather && !packed && stream.stride == uploadStride) {
            std::memcpy(out, source.data, source.uploadBytes);
         } else {
            for (UINT i = 0; i < source.records; ++i) {
               UINT vertex = i;
               if (gather) {
                  UINT value = 0;
                  std::memcpy(&value, indices->data + size_t(indices->start) + size_t(i) * indices->size, indices->size);
                  // Borrowed bytes may change across a reentrant Map callback.
                  if (!index_in_range(value, minimum, verticesInRange)) {
                     table.pfnDynamicIABufferUnmap(h, vertices[slot], 0);
                     return E_INVALIDARG;
                  }
                  vertex = value - minimum;
               }
               const BYTE *input = source.data + size_t(vertex) * stream.stride;
               auto *destination = out + size_t(i) * uploadStride;
               if (!packed) std::memcpy(destination, input, uploadStride);
               else {
                  for (UINT element = 0; element < layout->count; ++element) {
                     const auto &attribute = layout->elements[element];
                     if (attribute.InputSlot != slot) continue;
                     std::memcpy(destination + attribute.AlignedByteOffset, input + native->sourceOffset[element], native->elementBytes[element]);
                  }
               }
            }
         }
         table.pfnDynamicIABufferUnmap(h, vertices[slot], 0);
         if (FAILED(dev->error)) return dev->error;
      }
   }
   hr = bind_vertex_buffers(dev, *native, vertices, strides, starts);
   if (FAILED(hr)) return hr;
   if (indexed || dev->slot.state->indexBuffer)
      table.pfnIaSetIndexBuffer(h, indexed ? ib : D3D10DDI_HRESOURCE{},
         indexed && indices->size == 4 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, indexed ? indexOffset : 0);
   static_assert(UINT(D3DPT_TRIANGLELIST) == UINT(D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST) &&
                 UINT(D3DPT_TRIANGLESTRIP) == UINT(D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) &&
                 UINT(D3DPT_TRIANGLEFAN) == UINT(legacy_triangle_fan));
   table.pfnIaSetTopology(h, primitive == D3DPT_LINELIST ? legacy_line_list :
      primitive == D3DPT_LINESTRIP ? legacy_line_strip : D3D10_DDI_PRIMITIVE_TOPOLOGY(primitive));
   if (indexed) {
      // The indices reach the GPU unchanged, all spans were checked above.
      if (s->indexedInstances) table.pfnDrawIndexedInstanced(h, count, s->instances, firstIndex, INT(firstVertex), 0);
      else table.pfnDrawIndexed(h, count, firstIndex, INT(firstVertex));
   } else {
      if (s->indexedInstances) table.pfnDrawInstanced(h, count, s->instances, UINT(firstVertex), 0);
      else table.pfnDraw(h, count, UINT(firstVertex));
   }
   return dev->error;
}

// Tells a draw that never arrives from one that contributes nothing visible.
[[gnu::noinline]]
static void trace_accepted_draw(LegacyDevice *dev, D3DPRIMITIVETYPE primitive, bool indexed)
{
   const auto &s = *dev->draw;
   const auto &blend = s.blendParameters;
   const auto &fragment = dev->fragment;
   const auto &depth = s.depth.desc;
   const auto &stage = s.fixedPixel.stages[0];
   const auto *texture = dev->sampled[0];
   struct Field { UINT value, digits; };
   const auto pack = [](std::initializer_list<Field> fields) {
      uint64_t word = 0;
      for (const auto &field : fields)
         word = word << (4 * field.digits) | (field.value & ((1u << (4 * field.digits)) - 1));
      return word;
   };
   const uint64_t state = pack({{UINT(primitive), 1},
      {UINT(indexed) | UINT(s.decl->positionT) << 1 | programmable_shader_mask(dev) << 2, 1},
      {blend.enabled ? blend.source : 0, 2}, {blend.enabled ? blend.destination : 0, 2}, {blend.writeMask[0], 1},
      {fragment.alphaEnabled ? fragment.alphaFunction : 0, 1}, {fragment.alphaEnabled ? fragment.alphaReference : 0, 2},
      {depth.DepthEnable ? UINT(depth.DepthFunc) : 0, 1},
      {UINT(depth.DepthEnable && depth.DepthWriteMask) | UINT(depth.StencilEnable != FALSE) << 1 |
         UINT(s.raster.desc.ScissorEnable != FALSE) << 2 | UINT(fragment.fogEnabled) << 3, 1},
      {UINT(s.raster.desc.CullMode), 1}, // Same numbers as D3DCULL.
      {UINT(dev->targets[0]->texture != nullptr) | UINT(dev->clip.mask != 0) << 1 |
         UINT(s.fixedPixel.stages[1].color[0] != D3DTOP_DISABLE) << 2, 1},
      {stage.alpha[1], 1}, {stage.alpha[2], 1}});
   const uint64_t source = pack({{stage.color[0], 2}, {stage.alpha[0], 2}, {stage.color[1], 1}, {stage.color[2], 1},
      {texture ? UINT(texture->format) : 0, 2}, {texture ? texture->width : 0, 4}, {texture ? texture->height : 0, 4}});
   if (const UINT total = dev->accepted.add(state, source, GetTickCount64()))
      trace(TGD3D_TRACE_LEGACY9_DRAW, HRESULT(total), state, source);
}

static inline HRESULT finish_draw(LegacyDevice *dev, D3DPRIMITIVETYPE primitive, UINT primitives, bool indexed, DrawResult result)
{
   // A subsequent draw must see this draw's writes even with no state change.
   if (dev->draw && dev->draw->copiedTargets) {
      dev->draw->copiedTargets = 0;
      dev->stale = STALE_ALL;
   }
   if (FAILED(result.value)) dev->refusedLine = result.line;
   else if (primitives && trace_enabled(TGD3D_TRACE_LEGACY9_DRAW)) trace_accepted_draw(dev, primitive, indexed);
   return result.value;
}

static HRESULT draw(LegacyDevice *dev, D3DPRIMITIVETYPE primitive, UINT primitives, int64_t vertexBase,
                    const IndexSpan *indices = nullptr, int64_t streamZeroOffset = 0)
{
   return finish_draw(dev, primitive, primitives, indices != nullptr,
                      submit_draw(dev, primitive, primitives, vertexBase, indices, streamZeroOffset));
}

void report_failure(HANDLE device, UINT slot, HRESULT result, uint64_t request)
{
   auto *dev = static_cast<LegacyDevice *>(device);
   if (!dev) return;
   const UINT line = std::exchange(dev->refusedLine, 0);
   if (!trace_enabled(TGD3D_TRACE_LEGACY9_FAILURE)) return;
   const uint64_t site = uint64_t(slot) << 48 | uint64_t(line) << 32;
   if (const UINT total = dev->failures.add(site | uint32_t(result), request, GetTickCount64()))
      trace(TGD3D_TRACE_LEGACY9_FAILURE, result, site | total, request);
}

static HRESULT APIENTRY draw_primitive(HANDLE handle, const D3DDDIARG_DRAWPRIMITIVE *args, const UINT *)
{
   if (!handle || !args)
      return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   DrawResult result = draw_in_place(dev, *args);
   if (!result.line)
      result = draw_from_memory<false>(dev, args->PrimitiveType, args->PrimitiveCount, args->VStart, 0);
   if (result.line)
      return finish_draw(dev, args->PrimitiveType, args->PrimitiveCount, false, result);
   return draw(dev, args->PrimitiveType, args->PrimitiveCount, args->VStart);
}

static HRESULT APIENTRY draw_primitive2(HANDLE handle, const D3DDDIARG_DRAWPRIMITIVE2 *args)
{
   if (!handle || !args)
      return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   const DrawResult result = draw_from_memory<false>(dev, args->PrimitiveType, args->PrimitiveCount, 0, args->FirstVertexOffset);
   if (result.line)
      return finish_draw(dev, args->PrimitiveType, args->PrimitiveCount, false, result);
   return draw(dev, args->PrimitiveType, args->PrimitiveCount, 0, nullptr, args->FirstVertexOffset);
}

// Null if there is no such address.
static const BYTE *memory_at(const void *data, uint64_t offset)
{
   return data && offset <= UINTPTR_MAX - reinterpret_cast<uintptr_t>(data) ? static_cast<const BYTE *>(data) + size_t(offset) : nullptr;
}

[[gnu::noinline]]
static HRESULT submit_indexed(LegacyDevice *dev, const D3DDDIARG_DRAWINDEXEDPRIMITIVE *args)
{
   const DrawState *s = dev->draw;
   if (!s || (!dev->indexStream && !s->userIndices)) return D3DERR_INVALIDCALL;
   Surface *buffer = dev->indexStream;
   if (buffer && buffer->locked && !buffer->allowLockedDraw) return D3DERR_INVALIDCALL;
   const uint64_t start = uint64_t(args->StartIndex) * s->indexSize;
   if (!buffer) {
      const DrawResult result = draw_from_memory<true>(dev, args->PrimitiveType, args->PrimitiveCount, UINT(args->BaseVertexIndex), 0,
                                                       memory_at(s->userIndices, start), s->indexSize, args->MinIndex, args->NumVertices);
      if (result.line)
         return finish_draw(dev, args->PrimitiveType, args->PrimitiveCount, true, result);
   }
   IndexSpan indices{buffer ? buffer->bufferData() : s->userIndices, start,
                     buffer ? buffer->width : UINT64_MAX, s->indexSize, args->MinIndex, args->NumVertices, buffer};
   return draw(dev, args->PrimitiveType, args->PrimitiveCount, args->BaseVertexIndex, &indices);
}

static HRESULT APIENTRY draw_indexed(HANDLE handle, const D3DDDIARG_DRAWINDEXEDPRIMITIVE *args)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev || !args) return E_INVALIDARG;
   const DrawResult result = draw_in_place(dev, *args);
   if (result.line)
      return finish_draw(dev, args->PrimitiveType, args->PrimitiveCount, true, result);
   return submit_indexed(dev, args);
}

static HRESULT APIENTRY draw_indexed2(HANDLE handle, const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 *args,
                                      UINT size, const void *data, const UINT *)
{
   if (!handle || !args) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   const DrawResult result = draw_from_memory<true>(dev, args->PrimitiveType, args->PrimitiveCount, 0, UINT(args->BaseVertexOffset),
                                                    memory_at(data, args->StartIndexOffset), size, args->MinIndex, args->NumVertices);
   if (result.line)
      return finish_draw(dev, args->PrimitiveType, args->PrimitiveCount, true, result);
   IndexSpan indices{static_cast<const BYTE *>(data), args->StartIndexOffset, UINT64_MAX,
                     size, args->MinIndex, args->NumVertices};
   return draw(dev, args->PrimitiveType, args->PrimitiveCount, 0, &indices, args->BaseVertexOffset);
}

UINT white_diffuse_capacity(const LegacyDevice *dev)
{
   return dev->draw ? dev->draw->whiteDiffuse.capacity : 0;
}

void destroy_draw_state(LegacyDevice *dev)
{
   auto *s = dev->draw;
   if (!s)
      return;
   auto &table = dev->graphics;
   const auto h = dev->handle();
   table.pfnIaSetInputLayout(h, {});
   const FLOAT defaultBlend[4]{1, 1, 1, 1};
   table.pfnSetBlendState(h, {}, defaultBlend, UINT_MAX);
   table.pfnSetDepthStencilState(h, {}, 0);
   table.pfnSetRasterizerState(h, {});
   for (auto &stream : s->streams)
      if (stream.capacity) table.pfnDestroyResource(h, {stream.vertices});
   if (s->vertexRing.capacity) table.pfnDestroyResource(h, {s->vertexRing.vertices});
   if (s->indexRing.capacity || s->largeIndices.capacity)
      table.pfnIaSetIndexBuffer(h, {}, DXGI_FORMAT_R16_UINT, 0);
   if (s->indexRing.capacity) table.pfnDestroyResource(h, {s->indexRing.vertices});
   if (s->largeIndices.capacity) table.pfnDestroyResource(h, {s->largeIndices.vertices});
   if (white_diffuse_capacity(dev)) table.pfnDestroyResource(h, {s->whiteDiffuse.vertices});
   for (auto &entry : s->samplerCache)
      table.pfnDestroySampler(h, {&entry.second});
   while (s->declarations)
      delete_decl(dev, s->declarations);
   delete s;
   dev->draw = nullptr;
}

static HRESULT APIENTRY set_depth_surface(HANDLE handle, const D3DDDIARG_SETDEPTHSTENCIL *args)
{
   if (!handle || !args) return E_INVALIDARG;
   auto *dev = static_cast<LegacyDevice *>(handle);
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   if (args->hZBuffer == dev->depthTarget) return S_OK;
   auto *res = find_surface(dev, args->hZBuffer);
   if (args->hZBuffer && (!res || !res->depthTarget || res->locked)) return D3DERR_INVALIDCALL;
   dev->stale = STALE_ALL;
   dev->graphics.pfnSetRenderTargets(dev->handle(), nullptr, 0, 0, res ? res->dsv() : D3D10DDI_HDEPTHSTENCILVIEW{});
   if (SUCCEEDED(dev->error)) {
      dev->depthTarget = res;
      draw_depth_changed(dev);
   }
   return dev->error;
}

void install_draw_functions(D3DDDI_DEVICEFUNCS *table)
{
   TGD3D_LEGACY9_ENTRY(table, pfnCreateVertexShaderDecl, create_decl);
   TGD3D_LEGACY9_ENTRY(table, pfnSetVertexShaderDecl, bind_decl);
   TGD3D_LEGACY9_ENTRY(table, pfnDeleteVertexShaderDecl, delete_decl);
   TGD3D_LEGACY9_ENTRY(table, pfnSetStreamSource, set_buffer_stream);
   TGD3D_LEGACY9_ENTRY(table, pfnSetStreamSourceUm, set_stream);
   TGD3D_LEGACY9_ENTRY(table, pfnSetStreamSourceFreq, set_stream_frequency);
   TGD3D_LEGACY9_ENTRY(table, pfnUpdateWInfo, update_w_info);
   TGD3D_LEGACY9_ENTRY(table, pfnValidateDevice, validate_device);
   TGD3D_LEGACY9_ENTRY(table, pfnSetViewport, set_viewport);
   TGD3D_LEGACY9_ENTRY(table, pfnSetScissorRect, set_scissor);
   TGD3D_LEGACY9_ENTRY(table, pfnSetZRange, set_depth_range);
   TGD3D_LEGACY9_ENTRY(table, pfnSetRenderState, set_render_state);
   TGD3D_LEGACY9_ENTRY(table, pfnSetClipPlane, set_clip_plane);
   install_shader_functions(table);
   TGD3D_LEGACY9_ENTRY(table, pfnSetDepthStencil, set_depth_surface);
   TGD3D_LEGACY9_ENTRY(table, pfnSetTexture, set_texture);
   TGD3D_LEGACY9_ENTRY(table, pfnSetTextureStageState, set_texture_state);
   TGD3D_LEGACY9_ENTRY(table, pfnSetIndices, set_indices);
   TGD3D_LEGACY9_ENTRY(table, pfnSetIndicesUm, set_indices_um);
   TGD3D_LEGACY9_ENTRY(table, pfnDrawIndexedPrimitive, draw_indexed);
   TGD3D_LEGACY9_ENTRY(table, pfnDrawIndexedPrimitive2, draw_indexed2);
   TGD3D_LEGACY9_ENTRY(table, pfnDrawPrimitive, draw_primitive);
   TGD3D_LEGACY9_ENTRY(table, pfnDrawPrimitive2, draw_primitive2);
}

} // namespace tgd3d::legacy9
