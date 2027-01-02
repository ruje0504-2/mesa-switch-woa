/* SPDX-License-Identifier: MIT
 * Native legacy shader objects use the common compiler/program/retirement path.
 */
#include "tgd3d_legacy9.h"
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_constants.h"
#include <cstring>

namespace tgd3d::legacy9 {
struct ShaderObject;
// What a pixel shader is behind a vertex shader which writes certain outputs.
struct ShaderLink {
   uint32_t outputs = 0;
   bool linePerspective = false;
   ShaderObject *object = nullptr;      // Mostly the pixel shader as it was created,
   std::unique_ptr<ShaderObject> other; // unless it takes over something else.
};

struct ShaderObject {
   LegacyDevice *owner;
   ShaderStage stage;
   bool ready = false;
   bool usable = false; // By a draw, as far as the shader alone tells.
   // The number of what a vertex shader writes, see ShaderState::outputs. Zero
   // until somebody asks.
   uint32_t outputs = 0;
   alignas(Shader) BYTE storage[sizeof(Shader)];
   std::vector<ShaderLink> links; // Of a pixel shader, for each number.
   std::vector<uint8_t> linkIdentity;
   ShaderLink active; // The one for the previous draw, without `other`.
   const ShaderInterface *known = nullptr;
   LayoutChoice layout;
   Shader *shader() { return reinterpret_cast<Shader *>(storage); }
   // The source keeps its interface for good, once it is there.
   const ShaderInterface *reflection() {
      if (!known) known = shader()->legacy->reflection().get();
      return known;
   }
   void compiled() {
      ready = true;
      const auto &source = *shader()->legacy;
      usable = shader_native_bindings(stage, shader()->samplerMask, shader()->srvMask, source.major() == 1) &&
         (stage == ShaderStage::Vertex ? source.explicit_vertex_inputs() : stage != ShaderStage::Pixel ||
            !(shader()->outputRegisters & ~((1u << max_render_targets) - 1u)));
   }
   ~ShaderObject() {
      if (ready) owner->graphics.pfnDestroyShader(owner->handle(), {storage});
   }
};

namespace {
struct UniformBuffer {
   LegacyDevice *owner;
   bool ready = false;
   bool bound = false; // To the slot it belongs to, until another one takes that.
   UINT capacity = 0;
   alignas(Resource) BYTE storage[sizeof(Resource)];
   ~UniformBuffer() { if (ready) owner->graphics.pfnDestroyResource(owner->handle(), {storage}); }
};
struct Parameters {
   std::unique_ptr<UniformBuffer> gpu;
   std::vector<uint32_t> values;
   uint64_t stateVersion = 0;
   uint32_t current = 0; // The GPU copy is up to date in front of this byte.
   // Draws may read further into the same values than the one that uploaded them.
   bool changed = true;
   uint32_t first = 0, needed = 0, kept = 0;
};
}

struct ShaderState {
   std::unordered_map<HANDLE, std::unique_ptr<ShaderObject>> objects;
   HandleIndex<ShaderObject> index; // The same, for lookup().
   std::vector<std::vector<uint8_t>> outputs; // Every ShaderInterface::outputIdentity there was, numbered from one.
   ShaderObject *bound[2]{};
   ShaderConstants constants;
   std::array<std::array<Parameters, shader_buffer_count>, 2> parameters;
   // Generated shaders by their source, which each of them keeps alive.
   std::unordered_map<const ShaderSource *, std::unique_ptr<ShaderObject>> generated;
   // Those of the previous draw, the pixel shader as linked, whether they were
   // generated and the buffers they read. An application's may be gone since.
   ShaderObject *drawn[2]{};
   bool drawnFixed[2]{};
   uint32_t reads[2]{};
   void draws(uint32_t stage, ShaderObject *object, bool generated) {
      drawn[stage] = object;
      drawnFixed[stage] = generated;
      reads[stage] = object->shader()->cbMask;
   }
   // Buffers of each stage which hold what there was to upload when a draw last
   // looked at them, and are bound. ShaderConstants tells about registers since.
   uint32_t inPlace[2]{};
   std::array<Parameters, 2> fixedFloats;
   std::vector<std::unique_ptr<ShaderObject>> lineGeometries;
   ShaderObject *activeLine = nullptr;
   std::shared_ptr<const dxbc_spv::ir::IoMap> activeLineOutputs;
   Parameters lineViewport;
};

namespace {
HRESULT create(LegacyDevice *dev, const UINT *code, UINT bytes, ShaderStage stage, HANDLE *out)
{
   if (!dev || !out) return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   try {
      ShaderError error;
      const auto source = ShaderSource::snapshot(code, bytes, stage, error);
      if (!source) return error == ShaderError::Unsupported ? D3DERR_NOTAVAILABLE : E_INVALIDARG;
      if (!dev->shaderState) dev->shaderState = new ShaderState();
      auto object = std::unique_ptr<ShaderObject>(new ShaderObject{dev, stage});
      const HRESULT hr = create_legacy9_shader(dev->slot.state, source, reinterpret_cast<Shader *>(object->storage));
      if (FAILED(hr)) return hr;
      object->compiled();
      ShaderObject *handle = object.get();
      dev->shaderState->objects.emplace(handle, std::move(object));
      dev->shaderState->index.insert(handle);
      *out = handle; // Publish only after compilation and ownership registration.
      return S_OK;
   } catch (const std::bad_alloc &) {
      return E_OUTOFMEMORY;
   }
}

HRESULT compile_object(LegacyDevice *dev, const std::shared_ptr<const ShaderSource> &source,
                       std::unique_ptr<ShaderObject> &result)
{
   if (!source) return D3DERR_NOTAVAILABLE;
   auto object = std::unique_ptr<ShaderObject>(new ShaderObject{dev, source->stage()});
   const HRESULT hr = create_legacy9_shader(dev->slot.state, source, object->shader());
   if (FAILED(hr)) return hr;
   object->compiled();
   result = std::move(object);
   return S_OK;
}

uint32_t float_bits(float value)
{
   uint32_t result;
   std::memcpy(&result, &value, sizeof(result));
   return result;
}

[[gnu::noinline]]
HRESULT create_buffer(LegacyDevice *dev, Parameters &p, UINT bytes)
{
   auto next = std::unique_ptr<UniformBuffer>(new UniformBuffer{dev});
   next->capacity = (bytes + 15) & ~15u;
   D3D10DDI_MIPINFO mip{next->capacity, 1, 1, next->capacity, 1, 1};
   D3D10DDIARG_CREATERESOURCE desc{};
   desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
   desc.Usage = D3D10_DDI_USAGE_DYNAMIC;
   desc.BindFlags = D3D10_DDI_BIND_CONSTANT_BUFFER;
   desc.MapFlags = D3D10_DDI_CPU_ACCESS_WRITE;
   desc.pMipInfoList = &mip;
   desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
   dev->graphics.pfnCreateResource(dev->handle(), &desc, {next->storage}, {});
   if (FAILED(dev->error)) return dev->error;
   next->ready = true;
   p.gpu.swap(next); // Failure before this point preserves the old allocation.
   p.current = 0;
   return S_OK;
}

// New contents of a buffer: the first `copied` of its bytes. Nothing survives
// of the old ones if it has any new storage.
[[gnu::noinline]]
HRESULT write_buffer(LegacyDevice *dev, UniformBuffer &gpu, const void *data, UINT bytes, uint32_t copied)
{
   D3D10DDI_MAPPED_SUBRESOURCE mapped{};
   dev->graphics.pfnDynamicConstantBufferMapDiscard(dev->handle(), {gpu.storage}, 0,
      D3D10_DDI_MAP_WRITE_DISCARD, 0, &mapped);
   if (FAILED(dev->error)) return dev->error;
   if (mapped.pData) {
      std::memcpy(mapped.pData, data, copied);
      if (gpu.capacity > bytes) std::memset(static_cast<BYTE *>(mapped.pData) + bytes, 0, gpu.capacity - bytes);
   }
   dev->graphics.pfnDynamicConstantBufferUnmap(dev->handle(), {gpu.storage}, 0);
   return mapped.pData ? dev->error : E_OUTOFMEMORY;
}

// What another shader leaves in a slot this one does not read may stay.
[[gnu::noinline]]
HRESULT bind_buffer(LegacyDevice *dev, ShaderState &state, ShaderStage stage, uint32_t slot, UniformBuffer &gpu)
{
   const D3D10DDI_HRESOURCE buffer{gpu.storage};
   const auto bind = stage == ShaderStage::Vertex ? dev->graphics.pfnVsSetConstantBuffers : dev->graphics.pfnPsSetConstantBuffers;
   bind(dev->handle(), slot, 1, &buffer);
   if (FAILED(dev->error)) return dev->error;
   if (slot == uint32_t(ShaderBuffer::Float)) // The one of generated or the one of application shaders.
      for (auto *owner : {&state.fixedFloats[uint32_t(stage)], &state.parameters[uint32_t(stage)][slot]})
         if (owner->gpu) owner->gpu->bound = false;
   gpu.bound = true;
   return S_OK;
}

// Has the GPU see the first `used` bytes in a buffer of the stage. The values
// changed from byte `from` on since the last time, UINT32_MAX if they did not.
[[gnu::always_inline]]
inline HRESULT upload_buffer(LegacyDevice *dev, ShaderState &state, ShaderStage stage, uint32_t slot, Parameters &p,
                             const void *data, UINT bytes, uint32_t used, uint32_t from = UINT32_MAX)
{
   HRESULT hr;
   const bool changed = p.changed || from != UINT32_MAX;
   uint32_t current = std::min(p.current, from);
   if (!p.gpu || p.gpu->capacity < bytes) {
      p.current = current;
      p.changed = changed;
      if (FAILED(hr = create_buffer(dev, p, bytes))) return hr;
      current = 0;
   }
   auto &gpu = *p.gpu;
   if (current < used) {
      // Upload what the shader can read. Replacing the buffer once more for
      // a later draw costs more than a longer copy, so add what later draws
      // read when the previous values were uploaded, while that keeps paying.
      if (changed) {
         p.kept = p.needed > p.first ? p.needed : p.kept / 32 * 16;
         p.first = p.needed = used;
      } else {
         p.needed = std::max(p.needed, used);
      }
      const uint32_t copied = std::min(std::max(used, p.kept), bytes);
      // Discard can replace storage before Map fails. Even a shader that
      // reads only the unchanged prefix must upload it again on retry.
      p.current = 0;
      p.changed = changed;
      hr = slot != uint32_t(ShaderBuffer::Float) || !dev->replaceConstants ? write_buffer(dev, gpu, data, bytes, copied) :
         dev->replaceConstants(dev->slot.state, stage == ShaderStage::Vertex ? STAGE_VS : STAGE_PS, slot,
                               reinterpret_cast<Resource *>(gpu.storage), data, copied);
      if (FAILED(hr)) return hr;
      p.current = copied;
      p.changed = false;
   } else {
      p.current = current;
      p.changed = changed;
      p.needed = std::max(p.needed, used);
   }
   return gpu.bound ? S_OK : bind_buffer(dev, state, stage, slot, gpu);
}

// The given ones of the buffers which a shader reads, whatever may have changed.
HRESULT upload_slots(LegacyDevice *dev, ShaderState &state, ShaderStage stage, ShaderObject &object,
                     const FixedShader *fixed, uint32_t slots)
{
   const auto *reflection = object.reflection();
   if (!reflection) return D3DERR_NOTAVAILABLE;
   if (slots & ~((1u << shader_buffer_count) - 1)) return E_INVALIDARG;
   for (uint32_t mask = slots; mask; mask &= mask - 1) {
      const uint32_t slot = __builtin_ctz(mask);
      const bool fixedFloat = fixed && slot == uint32_t(ShaderBuffer::Float);
      auto &p = fixedFloat ? state.fixedFloats[uint32_t(stage)] : state.parameters[uint32_t(stage)][slot];
      const auto bank = ShaderBuffer(slot);
      const UINT bytes = reflection->bufferBytes[slot];
      if (!bytes || bytes > 65536) return E_INVALIDARG;
      const void *data;
      uint32_t from = UINT32_MAX;
      if (fixedFloat) {
         if (!fixed->constants || bytes > fixed->constantBytes) return E_INVALIDARG;
         data = fixed->constants;
         if (p.stateVersion != fixed->constantVersion) {
            p.stateVersion = fixed->constantVersion;
            p.current = 0;
            p.changed = true;
         }
      } else if (slot < 3) {
         if (bytes > state.constants.bytes(stage, bank)) return E_INVALIDARG;
         data = state.constants.data(stage, bank);
         from = state.constants.take_changes(stage, bank);
      } else if (bank == ShaderBuffer::AlphaTest || bank == ShaderBuffer::Fog || bank == ShaderBuffer::Point || bank == ShaderBuffer::ClipPlanes ||
                 bank == ShaderBuffer::TextureStage) {
         const bool alpha = bank == ShaderBuffer::AlphaTest;
         const bool point = bank == ShaderBuffer::Point;
         const bool clip = bank == ShaderBuffer::ClipPlanes;
         const bool bump = bank == ShaderBuffer::TextureStage;
         const uint64_t version = clip ? dev->clip.version : point ? dev->points.version : bump ? dev->bump.version :
            alpha ? dev->fragment.alphaVersion : dev->fragment.fogVersion;
         if (p.stateVersion != version) {
            const auto update = [&](const auto &words) {
               if (bytes != words.size() * sizeof(uint32_t)) return false;
               if (p.values.size() != words.size() || std::memcmp(p.values.data(), words.data(), bytes)) {
                  p.values.assign(words.begin(), words.end());
                  p.current = 0;
               }
               return true;
            };
            const bool valid = clip ? update(dev->clip.words()) : point ? update(dev->points.words(stage == ShaderStage::Pixel, dev->slot.state->caps->maxPointSize)) :
               bump ? update(dev->bump.words()) : alpha ? update(dev->fragment.alpha_words()) : update(dev->fragment.fog_words());
            if (!valid) return E_INVALIDARG;
            p.stateVersion = version; // CPU snapshot; p.current retains any failed GPU upload.
         }
         data = p.values.data();
      } else {
         if (p.values.empty()) {
            p.values.resize((bytes + 3) / 4);
            if (bank == ShaderBuffer::Sampler) {
               if (p.values.size() != 7 * shader_sampler_count(stage)) return E_INVALIDARG;
               dev->samplerBindingDirty[uint32_t(stage)] |= shader_sampler_mask(stage);
               for (size_t i = 0; i < p.values.size(); i += 7) {
                  p.values[i] = shader_sampler_type(0);
                  p.values[i + 3] = 1; // Null texture until the sampler path is bound.
                  p.values[i + 5] = 1; // Scalar U32 bool: depth reference clamp.
                  p.values[i + 6] = float_bits(1.0f);
               }
            }
         }
         if (p.values.size() * 4 < bytes) return E_INVALIDARG;
         if (bank == ShaderBuffer::Sampler) {
            if (p.values.size() != 7 * shader_sampler_count(stage)) return E_INVALIDARG;
            auto &dirty = dev->samplerBindingDirty[uint32_t(stage)];
            if (dirty & ~shader_sampler_mask(stage)) return E_INVALIDARG;
            // O(changed bindings), not a full per-draw scan. Once values are
            // captured here, GPU upload failure is retained by p.current below.
            for (uint32_t mask = dirty; mask; mask &= mask - 1) {
               const uint32_t index = __builtin_ctz(mask);
               const auto *texture = dev->sampled[shader_sampler_base(stage) + index];
               const uint32_t type = shader_sampler_type(texture ? texture->textureDimension() : 0);
               const uint32_t nullTexture = texture ? 0u : 1u;
               const uint32_t projected = stage == ShaderStage::Pixel ? (dev->projectedSamplers >> index) & 1u : 0u;
               auto &typeValue = p.values[index * 7];
               auto &projectionValue = p.values[index * 7 + 2];
               auto &nullValue = p.values[index * 7 + 3];
               if (typeValue != type || projectionValue != projected || nullValue != nullTexture) {
                  typeValue = type;
                  projectionValue = projected;
                  nullValue = nullTexture;
                  p.current = 0;
               }
            }
            dirty = 0;
         }
         data = p.values.data();
      }
      const HRESULT hr = upload_buffer(dev, state, stage, slot, p, data, bytes, reflection->usedBytes[slot], from);
      if (FAILED(hr)) return hr;
      state.inPlace[uint32_t(stage)] |= 1u << slot;
   }
   return S_OK;
}

// Everything a shader reads.
HRESULT upload_stage(LegacyDevice *dev, ShaderState &state, ShaderStage stage, ShaderObject &object,
                     const FixedShader *fixed)
{
   state.inPlace[uint32_t(stage)] = 0;
   return upload_slots(dev, state, stage, object, fixed, object.shader()->cbMask);
}

// The Float buffer of a generated shader does not hold registers.
constexpr uint32_t float_bank = 1u << uint32_t(ShaderBuffer::Float);
inline uint32_t changed_registers(const ShaderState &state, uint32_t stage, bool generated)
{
   return state.constants.changed(ShaderStage(stage)) & (generated ? ~float_bank : ~0u);
}

// The same for a shader after another one: they mostly read the same buffers.
[[gnu::always_inline]]
inline HRESULT upload_missing(LegacyDevice *dev, ShaderState &state, uint32_t stage, ShaderObject &object, const FixedShader *fixed)
{
   const uint32_t reads = object.shader()->cbMask;
   const auto *reflection = object.reflection();
   if (!reflection) return D3DERR_NOTAVAILABLE;
   uint32_t missing = reads & ~(state.inPlace[stage] & ~changed_registers(state, stage, fixed));
   for (uint32_t banks = reads & ~missing & 7u; banks; banks &= banks - 1) {
      const uint32_t bank = __builtin_ctz(banks), used = reflection->usedBytes[bank];
      auto &p = fixed && float_bank >> bank & 1 ? state.fixedFloats[stage] : state.parameters[stage][bank];
      if (p.current < used) missing |= 1u << bank;
      else p.needed = std::max(p.needed, used);
   }
   return missing ? upload_slots(dev, state, ShaderStage(stage), object, fixed, missing) : S_OK;
}

[[gnu::always_inline]]
inline HRESULT upload_bank(LegacyDevice *dev, ShaderState &state, ShaderStage stage, uint32_t bank)
{
   const auto *reflection = state.drawn[uint32_t(stage)]->reflection();
   return upload_buffer(dev, state, stage, bank, state.parameters[uint32_t(stage)][bank],
                        state.constants.data(stage, ShaderBuffer(bank)), reflection->bufferBytes[bank], reflection->usedBytes[bank],
                        state.constants.take_changes(stage, ShaderBuffer(bank)));
}

[[gnu::noinline]]
HRESULT upload_banks(LegacyDevice *dev, ShaderState &state, ShaderStage stage, uint32_t banks)
{
   for (; banks; banks &= banks - 1) {
      const HRESULT hr = upload_bank(dev, state, stage, __builtin_ctz(banks));
      if (FAILED(hr)) return hr;
   }
   return S_OK;
}

// The same after a complete upload for this shader if only registers changed:
// between most draws some of the vertex shader's floats.
template<ShaderStage stage>
[[gnu::always_inline]]
inline HRESULT upload_registers(LegacyDevice *dev, ShaderState &state)
{
   uint32_t banks = changed_registers(state, uint32_t(stage), state.drawnFixed[uint32_t(stage)]) & state.reads[uint32_t(stage)];
   if (banks & float_bank) {
      const HRESULT hr = upload_bank(dev, state, stage, uint32_t(ShaderBuffer::Float));
      if (FAILED(hr)) return hr;
      banks &= ~float_bank;
   }
   return banks ? upload_banks(dev, state, stage, banks) : S_OK;
}

// Before there is a shader.
[[gnu::noinline]]
bool create_state(LegacyDevice *dev)
{
   try { dev->shaderState = new ShaderState(); } catch (const std::bad_alloc &) {}
   return dev->shaderState != nullptr;
}

template<typename Args>
HRESULT set_constants(HANDLE handle, const Args *args, const void *data, ShaderStage stage, ShaderBuffer bank)
{
   auto *dev = static_cast<LegacyDevice *>(handle);
   if (!dev || !args) return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   if (!dev->shaderState) {
      // Reject invalid ranges and accept empty writes before the first allocation.
      const uint32_t limit = ShaderConstants::register_limit(stage, bank);
      if (args->Register > limit || args->Count > limit - args->Register || (args->Count && !data)) return E_INVALIDARG;
      if (!args->Count) return S_OK;
      if (!create_state(dev)) return E_OUTOFMEMORY;
   }
   const auto update = dev->shaderState->constants.update(stage, bank, args->Register, args->Count, data);
   if (update == ConstantUpdate::Changed)
      dev->stale |= stage == ShaderStage::Vertex ? STALE_VERTEX_REGISTERS : STALE_PIXEL_REGISTERS;
   return update == ConstantUpdate::Invalid ? E_INVALIDARG : S_OK;
}

HRESULT APIENTRY set_vsf(HANDLE d, const D3DDDIARG_SETVERTEXSHADERCONST *a, const void *v) {
   return set_constants(d, a, v, ShaderStage::Vertex, ShaderBuffer::Float);
}
HRESULT APIENTRY set_vsi(HANDLE d, const D3DDDIARG_SETVERTEXSHADERCONSTI *a, const INT *v) {
   return set_constants(d, a, v, ShaderStage::Vertex, ShaderBuffer::Int);
}
HRESULT APIENTRY set_vsb(HANDLE d, const D3DDDIARG_SETVERTEXSHADERCONSTB *a, const BOOL *v) {
   return set_constants(d, a, v, ShaderStage::Vertex, ShaderBuffer::Bool);
}
HRESULT APIENTRY set_psf(HANDLE d, const D3DDDIARG_SETPIXELSHADERCONST *a, const FLOAT *v) {
   return set_constants(d, a, v, ShaderStage::Pixel, ShaderBuffer::Float);
}
HRESULT APIENTRY set_psi(HANDLE d, const D3DDDIARG_SETPIXELSHADERCONSTI *a, const INT *v) {
   return set_constants(d, a, v, ShaderStage::Pixel, ShaderBuffer::Int);
}
HRESULT APIENTRY set_psb(HANDLE d, const D3DDDIARG_SETPIXELSHADERCONSTB *a, const BOOL *v) {
   return set_constants(d, a, v, ShaderStage::Pixel, ShaderBuffer::Bool);
}

ShaderObject *lookup(LegacyDevice *dev, HANDLE handle, ShaderStage stage)
{
   if (!dev->shaderState || !handle) return nullptr;
   auto &state = *dev->shaderState;
   ShaderObject *object = state.index.find(handle);
   if (!object) { // Unknown, or there was no memory for the index.
      const auto it = state.objects.find(handle);
      if (it == state.objects.end()) return nullptr;
      object = it->second.get();
   }
   return object->stage == stage ? object : nullptr;
}

HRESULT bind(LegacyDevice *dev, HANDLE handle, ShaderStage stage)
{
   if (!dev) return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   ShaderObject *object = lookup(dev, handle, stage);
   if (handle && !object) return E_INVALIDARG;
   auto *state = dev->shaderState;
   if (state && state->bound[uint32_t(stage)] != object) {
      // Whether there is a vertex shader is for check_state().
      const bool refusable = stage == ShaderStage::Vertex && (!object || !state->bound[0]);
      state->bound[uint32_t(stage)] = object;
      dev->stale |= refusable ? STALE_ALL : STALE_SHADERS;
   }
   return S_OK;
}

HRESULT destroy(LegacyDevice *dev, HANDLE handle, ShaderStage stage)
{
   if (!dev) return E_INVALIDARG;
   ShaderObject *object = lookup(dev, handle, stage);
   if (!object) return E_INVALIDARG;
   auto &s = *dev->shaderState;
   if (s.bound[uint32_t(stage)] == object) s.bound[uint32_t(stage)] = nullptr;
   // Common DestroyShader unbinds any graphics reference and retires the
   // shared program after its last WDDM sequence, including device-loss cleanup.
   s.index.erase(object);
   const auto known = s.objects.find(handle);
   known->second.release();
   s.objects.erase(known);
   dev->addresses.destroy(object);
   return S_OK;
}

HRESULT APIENTRY create_vs(HANDLE handle, D3DDDIARG_CREATEVERTEXSHADERFUNC *args, const UINT *code)
{
   return args ? create(static_cast<LegacyDevice *>(handle), code, args->Size, ShaderStage::Vertex, &args->ShaderHandle) : E_INVALIDARG;
}
HRESULT APIENTRY create_ps(HANDLE handle, D3DDDIARG_CREATEPIXELSHADER *args, const UINT *code)
{
   return args ? create(static_cast<LegacyDevice *>(handle), code, args->CodeSize, ShaderStage::Pixel, &args->ShaderHandle) : E_INVALIDARG;
}
HRESULT APIENTRY bind_vs(HANDLE dev, HANDLE shader) { return bind(static_cast<LegacyDevice *>(dev), shader, ShaderStage::Vertex); }
HRESULT APIENTRY bind_ps(HANDLE dev, HANDLE shader) { return bind(static_cast<LegacyDevice *>(dev), shader, ShaderStage::Pixel); }
HRESULT APIENTRY destroy_vs(HANDLE dev, HANDLE shader) { return destroy(static_cast<LegacyDevice *>(dev), shader, ShaderStage::Vertex); }
HRESULT APIENTRY destroy_ps(HANDLE dev, HANDLE shader) { return destroy(static_cast<LegacyDevice *>(dev), shader, ShaderStage::Pixel); }
}

UINT programmable_shader_mask(const LegacyDevice *dev)
{
   return dev->shaderState ? (dev->shaderState->bound[0] ? 1u : 0u) | (dev->shaderState->bound[1] ? 2u : 0u) : 0;
}

bool has_programmable_shaders(const LegacyDevice *dev) { return programmable_shader_mask(dev) != 0; }

bool legacy_pixel_projection(const LegacyDevice *dev)
{
   const auto *state = dev ? dev->shaderState : nullptr;
   if (!state || !state->bound[1]) return false;
   const auto &source = state->bound[1]->shader()->legacy;
   return source->major() == 1 && source->minor() <= 3;
}

// The pixel shader as it takes over what this vertex shader writes. Generated
// fixed stages use the same immutable qualification, semantic links, program
// interning and retirement as application shaders.
static HRESULT link_shaders(LegacyDevice *dev, ShaderState &state, ShaderObject &vs, ShaderObject &ps,
                            bool linePerspective, ShaderObject **out)
{
   if (!vs.usable || !ps.usable) return D3DERR_NOTAVAILABLE;
   if (!ps.active.object || ps.active.outputs != vs.outputs || ps.active.linePerspective != linePerspective) {
      const auto *signature = vs.reflection();
      if (!signature) return D3DERR_NOTAVAILABLE;
      if (!vs.outputs) {
         const auto known = std::find(state.outputs.begin(), state.outputs.end(), signature->outputIdentity);
         const auto number = uint32_t(known - state.outputs.begin()) + 1;
         if (known == state.outputs.end()) state.outputs.push_back(signature->outputIdentity);
         vs.outputs = number;
      }
      ShaderObject *object = nullptr;
      for (const auto &known : ps.links)
         if (known.outputs == vs.outputs && known.linePerspective == linePerspective) { object = known.object; break; }
      if (!object) {
         ShaderLink link{vs.outputs, linePerspective};
         const auto *inputs = linePerspective ? nullptr : ps.reflection();
         if (inputs && pixel_takes_over(*inputs, *signature)) {
            link.object = &ps;
         } else {
            const HRESULT hr = compile_object(dev, ShaderSource::link_pixel(ps.shader()->legacy, signature->outputs, linePerspective), link.other);
            if (FAILED(hr)) return hr;
            link.object = link.other.get();
         }
         object = link.object;
         ps.links.push_back(std::move(link));
      }
      ps.active.outputs = vs.outputs;
      ps.active.linePerspective = linePerspective;
      ps.active.object = object;
   }
   *out = ps.active.object;
   return S_OK;
}

LayoutChoice &layout_choice(LegacyDevice *dev) { return dev->shaderState->drawn[0]->layout; }

// What the application bound to each stage or, where it bound nothing or that
// does not take part, the generated shader and in `generated` its constants.
static HRESULT choose_shaders(LegacyDevice *dev, ShaderState &state, const FixedShader *fixed, bool transformed,
                              ShaderObject *(&objects)[2], const FixedShader *(&generated)[2])
{
   objects[0] = transformed ? nullptr : state.bound[0];
   objects[1] = state.bound[1];
   for (uint32_t stage = 0; stage < 2; ++stage) {
      generated[stage] = nullptr;
      if (objects[stage]) continue;
      if (!fixed || !fixed[stage].shader) return D3DERR_NOTAVAILABLE;
      auto &shader = *fixed[stage].shader;
      if (!shader.object) {
         if (!shader.source || uint32_t(shader.source->stage()) != stage) return D3DERR_NOTAVAILABLE;
         const auto known = state.generated.find(shader.source.get());
         if (known != state.generated.end()) {
            shader.object = known->second.get();
         } else {
            std::unique_ptr<ShaderObject> next;
            const HRESULT hr = compile_object(dev, shader.source, next);
            if (FAILED(hr)) return hr;
            shader.object = state.generated.emplace(shader.source.get(), std::move(next)).first->second.get();
         }
      }
      objects[stage] = shader.object;
      generated[stage] = &fixed[stage];
   }
   return S_OK;
}

HRESULT prepare_programmable_shaders(LegacyDevice *dev, Shader **vertex, Shader **pixel, const FixedShader *fixed,
                                     bool linePerspective, bool transformed)
{
   if (!dev || !vertex || !pixel) return E_INVALIDARG;
   dev->begin();
   if (FAILED(dev->error)) return dev->error;
   try {
      if (!dev->shaderState) {
         if (!fixed) return D3DERR_NOTAVAILABLE;
         dev->shaderState = new ShaderState();
      }
      auto *state = dev->shaderState;
      ShaderObject *objects[2];
      const FixedShader *generated[2];
      HRESULT hr = choose_shaders(dev, *state, fixed, transformed, objects, generated);
      if (FAILED(hr)) return hr;
      if (FAILED(hr = link_shaders(dev, *state, *objects[0], *objects[1], linePerspective, &objects[1]))) return hr;
      for (uint32_t stage = 0; stage < 2; ++stage)
         if (FAILED(hr = upload_stage(dev, *state, ShaderStage(stage), *objects[stage], generated[stage]))) return hr;
      dev->graphics.pfnVsSetShader(dev->handle(), {objects[0]->shader()});
      dev->graphics.pfnPsSetShader(dev->handle(), {objects[1]->shader()});
      if (FAILED(dev->error)) return dev->error;
      for (uint32_t stage = 0; stage < 2; ++stage) state->draws(stage, objects[stage], generated[stage] != nullptr);
      *vertex = objects[0]->shader();
      *pixel = objects[1]->shader();
      return S_OK;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

[[gnu::noinline]]
static HRESULT update_buffers(LegacyDevice *dev, ShaderState &state, uint32_t stage, const FixedShader *fixed)
{
   const bool generated = state.drawnFixed[stage];
   const uint32_t missing = state.reads[stage] & ~(state.inPlace[stage] & ~changed_registers(state, stage, generated));
   return missing ? upload_slots(dev, state, ShaderStage(stage), *state.drawn[stage], generated ? &fixed[stage] : nullptr, missing) : S_OK;
}

HRESULT update_registers(LegacyDevice *dev, uint32_t stale)
{
   auto &state = *dev->shaderState;
   try {
      HRESULT hr = S_OK;
      if (stale & STALE_VERTEX_REGISTERS) hr = upload_registers<ShaderStage::Vertex>(dev, state);
      if ((stale & STALE_PIXEL_REGISTERS) && SUCCEEDED(hr)) hr = upload_registers<ShaderStage::Pixel>(dev, state);
      return hr;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

// Other values for the shader which a stage had in the previous draw.
static inline HRESULT update_stage(LegacyDevice *dev, ShaderState &state, uint32_t stage, const FixedShader *fixed, uint32_t stale)
{
   if (stale & (STALE_VERTEX_CONSTANTS << stage)) return update_buffers(dev, state, stage, fixed);
   stale &= STALE_VERTEX_REGISTERS << stage;
   return stale ? update_registers(dev, stale) : S_OK;
}

void buffer_changed(LegacyDevice *dev, ShaderStage stage, ShaderBuffer bank)
{
   if (!dev->shaderState) return; // The first draw hands over everything.
   auto &state = *dev->shaderState;
   const uint32_t s = uint32_t(stage), bit = 1u << uint32_t(bank);
   state.inPlace[s] &= ~bit;
   if (state.reads[s] & bit) dev->stale |= STALE_VERTEX_CONSTANTS << s;
}

void generated_floats_changed(LegacyDevice *dev, ShaderStage stage)
{
   const uint32_t s = uint32_t(stage);
   if (!dev->shaderState || !dev->shaderState->drawnFixed[s]) return; // The next one gets everything.
   dev->shaderState->inPlace[s] &= ~float_bank;
   dev->stale |= STALE_VERTEX_CONSTANTS << s;
}

HRESULT update_shader_constants(LegacyDevice *dev, const FixedShader *fixed, uint32_t stale)
{
   auto &state = *dev->shaderState;
   try {
      for (uint32_t stage = 0; stage < 2; ++stage) {
         const HRESULT hr = update_stage(dev, state, stage, fixed, stale);
         if (FAILED(hr)) return hr;
      }
      return S_OK;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

// The shader of a stage and its values. In line, so that nothing is left of
// `generated` where the application has bound the shader.
template<uint32_t stage>
[[gnu::always_inline]]
static inline HRESULT switch_stage(LegacyDevice *dev, ShaderState &state, ShaderObject *next, const FixedShader *generated,
                                   const FixedShader *fixed, uint32_t stale)
{
   if (next == state.drawn[stage]) return update_stage(dev, state, stage, fixed, stale);
   // Generated shaders have a Float buffer of their own.
   if (state.drawnFixed[stage] != (generated != nullptr)) state.inPlace[stage] &= ~float_bank;
   const HRESULT hr = upload_missing(dev, state, stage, *next, generated);
   if (FAILED(hr)) return hr;
   const auto set = stage ? dev->graphics.pfnPsSetShader : dev->graphics.pfnVsSetShader;
   set(dev->handle(), {next->shader()});
   state.draws(stage, next, generated != nullptr);
   return dev->error;
}

HRESULT switch_shaders(LegacyDevice *dev, Shader **vertex, Shader **pixel, const FixedShader *fixed, bool transformed,
                       uint32_t stale)
{
   auto &state = *dev->shaderState;
   try {
      ShaderObject *next[2]{state.bound[0], state.bound[1]};
      HRESULT hr;
      if (!fixed) {
         if (FAILED(hr = link_shaders(dev, state, *next[0], *next[1], false, &next[1])) ||
             FAILED(hr = switch_stage<0>(dev, state, next[0], nullptr, nullptr, stale)) ||
             FAILED(hr = switch_stage<1>(dev, state, next[1], nullptr, nullptr, stale))) return hr;
      } else {
         const FixedShader *generated[2];
         if (FAILED(hr = choose_shaders(dev, state, fixed, transformed, next, generated)) ||
             FAILED(hr = link_shaders(dev, state, *next[0], *next[1], false, &next[1])) ||
             FAILED(hr = switch_stage<0>(dev, state, next[0], generated[0], fixed, stale)) ||
             FAILED(hr = switch_stage<1>(dev, state, next[1], generated[1], fixed, stale))) return hr;
      }
      *vertex = next[0]->shader();
      *pixel = next[1]->shader();
      return S_OK;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

HRESULT prepare_line_shader(LegacyDevice *dev, Shader *vertex, const D3DDDIARG_VIEWPORTINFO &viewport,
                            uint64_t version, bool inclusive, uint32_t lastPrimitive)
{
   const auto h = dev->handle();
   if (!inclusive) {
      if (dev->slot.state->stage[STAGE_GS].shader) dev->graphics.pfnGsSetShader(h, {});
      return dev->error;
   }
   if (!dev->shaderState || !vertex || !vertex->legacy || !dev->slot.state->caps->geometryShader)
      return D3DERR_NOTAVAILABLE;
   try {
      auto &state = *dev->shaderState;
      const auto signature = vertex->legacy->reflection();
      if (!signature) return D3DERR_NOTAVAILABLE;
      if (!state.activeLine || state.activeLineOutputs != signature->outputs) {
         ShaderObject *object = nullptr;
         for (const auto &cached : state.lineGeometries)
            if (cached->linkIdentity == signature->outputIdentity) { object = cached.get(); break; }
         if (!object) {
            std::unique_ptr<ShaderObject> next;
            const HRESULT hr = compile_object(dev, ShaderSource::line_geometry(vertex->legacy), next);
            if (FAILED(hr)) return hr;
            next->linkIdentity = signature->outputIdentity;
            object = next.get();
            state.lineGeometries.push_back(std::move(next));
         }
         state.activeLine = object;
         state.activeLineOutputs = signature->outputs;
      }
      auto &p = state.lineViewport;
      if (p.stateVersion != version || p.values.empty() || p.values[4] != lastPrimitive) {
         const float x = float(viewport.Width) * .5f, y = float(viewport.Height) * .5f;
         const std::array<uint32_t,8> words{float_bits(x), float_bits(-y),
            float_bits(float(viewport.X) + x + .5f), float_bits(float(viewport.Y) + y + .5f), lastPrimitive, 0, 0, 0};
         if (p.values.size() != words.size() || std::memcmp(p.values.data(), words.data(), sizeof(words))) {
            p.values.assign(words.begin(), words.end());
            p.current = 0;
         }
         p.stateVersion = version;
      }
      if (!p.gpu) {
         auto next = std::unique_ptr<UniformBuffer>(new UniformBuffer{dev});next->capacity = 32;
         D3D10DDI_MIPINFO mip{32,1,1,32,1,1};D3D10DDIARG_CREATERESOURCE desc{};
         desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;desc.Usage = D3D10_DDI_USAGE_DYNAMIC;
         desc.BindFlags = D3D10_DDI_BIND_CONSTANT_BUFFER;desc.MapFlags = D3D10_DDI_CPU_ACCESS_WRITE;
         desc.pMipInfoList = &mip;desc.SampleDesc.Count = desc.MipLevels = desc.ArraySize = 1;
         dev->graphics.pfnCreateResource(h, &desc, {next->storage}, {});
         if (FAILED(dev->error)) return dev->error;
         next->ready = true;p.gpu.swap(next);p.current = 0;
      }
      if (p.current < 32) {
         D3D10DDI_MAPPED_SUBRESOURCE mapped{};
         dev->graphics.pfnDynamicConstantBufferMapDiscard(h, {p.gpu->storage}, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &mapped);
         if (FAILED(dev->error)) return dev->error;
         if (!mapped.pData) {
            dev->graphics.pfnDynamicConstantBufferUnmap(h, {p.gpu->storage}, 0);return E_OUTOFMEMORY;
         }
         std::memcpy(mapped.pData, p.values.data(), 32);
         dev->graphics.pfnDynamicConstantBufferUnmap(h, {p.gpu->storage}, 0);
         if (FAILED(dev->error)) return dev->error;
         p.current = 32;
      }
      const D3D10DDI_HRESOURCE buffer{p.gpu->storage};dev->graphics.pfnGsSetConstantBuffers(h, 0, 1, &buffer);
      dev->graphics.pfnGsSetShader(h, {state.activeLine->shader()});
      return dev->error;
   } catch (const std::bad_alloc &) { return E_OUTOFMEMORY; }
}

void destroy_shader_state(LegacyDevice *dev)
{
   delete dev->shaderState;
   dev->shaderState = nullptr;
}

void install_shader_functions(D3DDDI_DEVICEFUNCS *table)
{
   TGD3D_LEGACY9_ENTRY(table, pfnCreateVertexShaderFunc, create_vs);
   TGD3D_LEGACY9_ENTRY(table, pfnCreatePixelShader, create_ps);
   TGD3D_LEGACY9_ENTRY(table, pfnSetVertexShaderFunc, bind_vs);
   TGD3D_LEGACY9_ENTRY(table, pfnSetPixelShader, bind_ps);
   TGD3D_LEGACY9_ENTRY(table, pfnDeleteVertexShaderFunc, destroy_vs);
   TGD3D_LEGACY9_ENTRY(table, pfnDeletePixelShader, destroy_ps);
   TGD3D_LEGACY9_ENTRY(table, pfnSetVertexShaderConst, set_vsf);
   TGD3D_LEGACY9_ENTRY(table, pfnSetVertexShaderConstI, set_vsi);
   TGD3D_LEGACY9_ENTRY(table, pfnSetVertexShaderConstB, set_vsb);
   TGD3D_LEGACY9_ENTRY(table, pfnSetPixelShaderConst, set_psf);
   TGD3D_LEGACY9_ENTRY(table, pfnSetPixelShaderConstI, set_psi);
   TGD3D_LEGACY9_ENTRY(table, pfnSetPixelShaderConstB, set_psb);
}
} // namespace tgd3d::legacy9
