/* SPDX-License-Identifier: MIT
 *
 * Runs the shipped legacy9 draw and shader-binding DDIs on a host. The common
 * D3D10 DDI, shader compiler and trace provider are recording substitutes, so
 * this checks which draws reach the common path, with which stages and state.
 * It compiles no shader, rasterizes no pixel and runs no D3D9 runtime.
 */
#include "tgd3d_legacy9.h"
#include "tgd3d_legacy9_fixed.h"
#include <cstdio>
#include <map>
#include <memory>
#include <vector>

namespace dxbc_spv::ir { class IoMap {}; class Builder {}; }

using namespace tgd3d;
using namespace tgd3d::legacy9;

static unsigned checks, failures;
static const char *section = "";
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; \
   std::fprintf(stderr, "FAIL %s (line %d): %s\n", section, __LINE__, #x); } } while (0)

/* Recording common DDI ---------------------------------------------------- */
struct Submitted {
   std::vector<uint32_t> vertex, pixel; /* bytecode of the stages that ran */
   UINT count;
   bool indexed;
   D3D10_DDI_RASTERIZER_DESC raster;
   std::vector<BYTE> firstVertex;
};
static struct Backend {
   std::map<void *, std::vector<BYTE>> buffers;
   const Shader *vertex = nullptr, *pixel = nullptr;
   const RasterizerState *raster = nullptr;
   void *stream = nullptr;
   UINT stride = 0, offset = 0;
   std::vector<Submitted> draws;
   unsigned compiled = 0;
} backend;

static void submit(UINT count, bool indexed)
{
   Submitted draw{backend.vertex->legacy->code(), backend.pixel->legacy->code(), count, indexed, backend.raster->desc, {}};
   const auto &bytes = backend.buffers[backend.stream];
   if (backend.offset + backend.stride <= bytes.size())
      draw.firstVertex.assign(bytes.begin() + backend.offset, bytes.begin() + backend.offset + backend.stride);
   backend.draws.push_back(std::move(draw));
}

static void fill_common(D3D10DDI_DEVICEFUNCS &t)
{
   t.pfnCreateResource = [](D3D10DDI_HDEVICE, const D3D10DDIARG_CREATERESOURCE *args, D3D10DDI_HRESOURCE h, D3D10DDI_HRTRESOURCE) {
      auto &bytes = backend.buffers[h.pDrvPrivate];
      bytes.assign(args->pMipInfoList->TexelWidth, 0);
      if (args->pInitialDataUP) std::memcpy(bytes.data(), args->pInitialDataUP->pSysMem, bytes.size());
   };
   t.pfnDestroyResource = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE h) { backend.buffers.erase(h.pDrvPrivate); };
   t.pfnCreateSampler = [](D3D10DDI_HDEVICE, const D3D10_DDI_SAMPLER_DESC *, D3D10DDI_HSAMPLER, D3D10DDI_HRTSAMPLER) {};
   t.pfnDestroySampler = [](D3D10DDI_HDEVICE, D3D10DDI_HSAMPLER) {};
   t.pfnDestroyShader = [](D3D10DDI_HDEVICE, D3D10DDI_HSHADER h) { static_cast<Shader *>(h.pDrvPrivate)->~Shader(); };
   t.pfnVsSetShader = [](D3D10DDI_HDEVICE, D3D10DDI_HSHADER h) { backend.vertex = static_cast<Shader *>(h.pDrvPrivate); };
   t.pfnPsSetShader = [](D3D10DDI_HDEVICE, D3D10DDI_HSHADER h) { backend.pixel = static_cast<Shader *>(h.pDrvPrivate); };
   t.pfnGsSetShader = [](D3D10DDI_HDEVICE, D3D10DDI_HSHADER) {};
   const HostBindBuffers buffers = [](D3D10DDI_HDEVICE, UINT, UINT, const D3D10DDI_HRESOURCE *) {};
   t.pfnVsSetConstantBuffers = t.pfnGsSetConstantBuffers = t.pfnPsSetConstantBuffers = buffers;
   const HostBindViews views = [](D3D10DDI_HDEVICE, UINT, UINT, const D3D10DDI_HSHADERRESOURCEVIEW *) {};
   t.pfnVsSetShaderResources = t.pfnPsSetShaderResources = views;
   const HostBindSamplers samplers = [](D3D10DDI_HDEVICE, UINT, UINT, const D3D10DDI_HSAMPLER *) {};
   t.pfnVsSetSamplers = t.pfnPsSetSamplers = samplers;
   const HostMap map = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE h, UINT, D3D10_DDI_MAP, UINT, D3D10DDI_MAPPED_SUBRESOURCE *out) {
      out->pData = backend.buffers[h.pDrvPrivate].data();
   };
   t.pfnDynamicIABufferMapDiscard = t.pfnDynamicIABufferMapNoOverwrite = t.pfnDynamicConstantBufferMapDiscard = map;
   const HostUnmap unmap = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, UINT) {};
   t.pfnDynamicIABufferUnmap = t.pfnDynamicConstantBufferUnmap = unmap;
   t.pfnIaSetInputLayout = [](D3D10DDI_HDEVICE, D3D10DDI_HELEMENTLAYOUT) {};
   t.pfnIaSetVertexBuffers = [](D3D10DDI_HDEVICE, UINT, UINT, const D3D10DDI_HRESOURCE *h, const UINT *strides, const UINT *offsets) {
      backend.stream = h[0].pDrvPrivate; backend.stride = strides[0]; backend.offset = offsets[0];
   };
   t.pfnIaSetIndexBuffer = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE, DXGI_FORMAT, UINT) {};
   t.pfnIaSetTopology = [](D3D10DDI_HDEVICE, D3D10_DDI_PRIMITIVE_TOPOLOGY) {};
   t.pfnSetRenderTargets = [](D3D10DDI_HDEVICE, const D3D10DDI_HRENDERTARGETVIEW *, UINT, UINT, D3D10DDI_HDEPTHSTENCILVIEW) {};
   t.pfnSetBlendState = [](D3D10DDI_HDEVICE, D3D10DDI_HBLENDSTATE, const FLOAT[4], UINT) {};
   t.pfnSetDepthStencilState = [](D3D10DDI_HDEVICE, D3D10DDI_HDEPTHSTENCILSTATE, UINT) {};
   t.pfnSetRasterizerState = [](D3D10DDI_HDEVICE, D3D10DDI_HRASTERIZERSTATE h) { backend.raster = static_cast<RasterizerState *>(h.pDrvPrivate); };
   t.pfnSetViewports = [](D3D10DDI_HDEVICE, UINT, UINT, const D3D10_DDI_VIEWPORT *) {};
   t.pfnSetScissorRects = [](D3D10DDI_HDEVICE, UINT, UINT, const D3D10_DDI_RECT *) {};
   t.pfnDraw = [](D3D10DDI_HDEVICE, UINT count, UINT) { submit(count, false); };
   t.pfnDrawIndexed = [](D3D10DDI_HDEVICE, UINT count, UINT, INT) { submit(count, true); };
   t.pfnDrawInstanced = [](D3D10DDI_HDEVICE, UINT count, UINT, UINT, UINT) { submit(count, false); };
   t.pfnDrawIndexedInstanced = [](D3D10DDI_HDEVICE, UINT count, UINT, UINT, INT, UINT) { submit(count, true); };
}

/* Recording trace provider ------------------------------------------------- */
struct Event { UINT id; HRESULT result; uint64_t arg0, arg1; };
static struct Tracing {
   bool enabled = false;
   std::vector<Event> events;
} tracing;

/* Substitutes for the translation units that are not under test ------------ */
namespace tgd3d {
std::atomic<uint32_t> trace_listening{1};
void trace_event(tgd3d_trace_event event, HRESULT result, uint64_t arg0, uint64_t arg1)
{
   tracing.events.push_back({UINT(event), result, arg0, arg1});
}
bool trace_event_enabled(tgd3d_trace_event) { return tracing.enabled; }
Device::Device() : DeviceSlot{this} {}
void Device::setError(HRESULT, const char *, int) {}
uint64_t Device::completed() { return 0; }
void ddi_lock_poll(unsigned) { std::abort(); } /* one thread only */
void ddi_leave_slow(Device *dev, DeviceDdiMutex::Grant *by) { if (dev) dev->ddiMutex.leave_slow(by); }
void end_rendering(Device *) {}
VkFormat vertex_vk_format(DXGI_FORMAT) { return VK_FORMAT_R32G32B32A32_SFLOAT; }
const FormatInfo *format_info(DXGI_FORMAT)
{
   static const FormatInfo info{VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_UNDEFINED, 4, 0, 0};
   return &info;
}

/* Declarations are read from the real bytecode: VS inputs locate vertex
 * elements and PS samplers select texture bindings, as the compiler does. */
template<typename Visit> static void declarations(const std::vector<uint32_t> &code, Visit visit)
{
   for (size_t i = 1; i < code.size() && code[i] != 0xffff; i += 1 + ((code[i] >> 24) & 15))
      if ((code[i] & 0xffff) == 31) {
         const uint32_t token = code[i + 1], reg = code[i + 2];
         visit(token, ((reg >> 28) & 7) | ((reg >> 8) & 0x18), reg & 0x7ff);
      }
}

HRESULT create_legacy9_shader(Device *dev, const std::shared_ptr<const ShaderSource> &source, Shader *storage)
{
   auto *shader = new (storage) Shader();
   shader->dev = dev;
   shader->legacy = source;
   shader->stage = source->stage() == ShaderStage::Vertex ? STAGE_VS : STAGE_PS;
   shader->cbMask = 1u << uint32_t(ShaderBuffer::Float);
   shader->outputRegisters = 1;
   declarations(source->code(), [&](uint32_t token, uint32_t type, uint32_t index) {
      if (type == 1 && source->stage() == ShaderStage::Vertex) shader->inputRegisters |= 1u << index;
      if (type == 10) {
         shader->samplerMask |= 1u << index;
         const uint32_t kind = (token >> 27) & 15, slot = shader_texture_slot(index, kind == 3 ? 1 : kind == 4 ? 2 : 0);
         shader->srvMask[slot / 32] |= 1u << (slot % 32);
      }
   });
   ++backend.compiled;
   return S_OK;
}

namespace legacy9 {
std::shared_ptr<const ShaderSource> ShaderSource::snapshot(const void *code, size_t bytes, ShaderStage expected, ShaderError &error)
{
   std::shared_ptr<ShaderSource> source(new ShaderSource());
   const auto *words = static_cast<const uint32_t *>(code);
   source->m_stage = expected;
   source->m_code.assign(words, words + bytes / sizeof(uint32_t));
   error = ShaderError::None;
   return source;
}
std::shared_ptr<const ShaderSource> ShaderSource::link_pixel(const std::shared_ptr<const ShaderSource> &source,
   const std::shared_ptr<const dxbc_spv::ir::IoMap> &outputs, bool linePerspective)
{
   std::shared_ptr<ShaderSource> linked(new ShaderSource());
   linked->m_stage = source->m_stage;
   linked->m_original = source;
   linked->m_producerOutputs = outputs;
   linked->m_linePerspective = linePerspective;
   return linked;
}
bool pixel_takes_over(const ShaderInterface &, const ShaderInterface &) { return false; }
std::shared_ptr<const ShaderSource> ShaderSource::line_geometry(const std::shared_ptr<const ShaderSource> &) { return {}; }
std::shared_ptr<const ShaderInterface> ShaderSource::reflection() const
{
   if (m_reflection) return m_reflection;
   auto result = std::make_shared<ShaderInterface>();
   result->bufferBytes[uint32_t(ShaderBuffer::Float)] = result->usedBytes[uint32_t(ShaderBuffer::Float)] = 32 * 16;
   result->outputs = std::make_shared<dxbc_spv::ir::IoMap>();
   declarations(code(), [&](uint32_t token, uint32_t type, uint32_t index) {
      if (type == 1 && m_stage == ShaderStage::Vertex)
         result->attributes[result->attributeCount++] = {token & 31, (token >> 16) & 15, index};
   });
   for (uint32_t word : code()) result->outputIdentity.push_back(uint8_t(word * 31 >> 7));
   m_reflection = result;
   return m_reflection;
}
HRESULT prepare_texture(Surface *) { return S_OK; }
HRESULT texture_view(Surface *, bool, D3D10DDI_HSHADERRESOURCEVIEW *) { return S_OK; }
HRESULT use_buffer(Surface *, UINT, UINT, bool, BufferUse *use) { *use = BufferUse::Ready; return S_OK; }
void take_async_writes(LegacyDevice *) { std::abort(); } /* no buffer is locked */
}
}

/* One device with a bound 64x64 color target ------------------------------ */
struct Vertex { float x, y, z, rhw; uint32_t color; float u, v; };
static const Vertex quad[] = {
   {8, 8, 0, 1, 0xffffffff, 0, 0}, {56, 8, 0, 1, 0xffffffff, 1, 0}, {8, 56, 0, 1, 0xffffffff, 0, 1},
   {8, 56, 0, 1, 0xffffffff, 0, 1}, {56, 8, 0, 1, 0xffffffff, 1, 0}, {56, 56, 0, 1, 0xffffffff, 1, 1},
};
/* vs_2_0: dcl_position v0; dcl_texcoord v1; mov oPos, v0. ps_2_0: mov oC0, c0. */
static const uint32_t application_vertex[] = {0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
   0x0200001f, 0x80000005, 0x900f0001, 0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
static const uint32_t application_pixel[] = {0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};

struct Rig {
   VulkanCaps caps;
   Device device;
   LegacyDevice legacy;
   Surface target{}, texture{};
   D3DDDI_DEVICEFUNCS ddi{};
   HANDLE transformed, untransformed, vertex, pixel;

   Rig()
   {
      backend = {};
      tracing = {};
      device.caps = &caps;
      legacy.slot.state = &device;
      fill_common(legacy.graphics);
      install_draw_functions(&ddi);
      target.owner = texture.owner = &legacy;
      target.width = target.height = 64;
      target.format = texture.format = DXGI_FORMAT_B8G8R8A8_UNORM;
      target.target = true;
      texture.width = texture.height = 4;
      texture.texture.reset(new TextureLevel[1]{});
      texture.levels = 1;
      register_surface(&legacy, &target);
      register_surface(&legacy, &texture);
      legacy.targets[0] = &target;
      transformed = declaration({{0, 0, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_POSITIONT, 0},
         {0, 16, D3DDECLTYPE_D3DCOLOR, 0, D3DDECLUSAGE_COLOR, 0}, {0, 20, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0}});
      untransformed = declaration({{0, 0, D3DDECLTYPE_FLOAT3, 0, D3DDECLUSAGE_POSITION, 0},
         {0, 20, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0}});
      D3DDDIARG_CREATEVERTEXSHADERFUNC vs{sizeof(application_vertex), nullptr};
      D3DDDIARG_CREATEPIXELSHADER ps{sizeof(application_pixel), nullptr};
      CHECK(ddi.pfnCreateVertexShaderFunc(&legacy, &vs, application_vertex) == S_OK);
      CHECK(ddi.pfnCreatePixelShader(&legacy, &ps, application_pixel) == S_OK);
      vertex = vs.ShaderHandle; pixel = ps.ShaderHandle;
      const D3DDDIARG_SETSTREAMSOURCEUM stream{0, sizeof(Vertex)};
      CHECK(ddi.pfnSetStreamSourceUm(&legacy, &stream, quad) == S_OK);
   }
   ~Rig()
   {
      destroy_shader_state(&legacy);
      destroy_draw_state(&legacy);
   }
   HANDLE declaration(std::vector<D3DDDIVERTEXELEMENT> elements)
   {
      elements.push_back({0xff, 0, D3DDECLTYPE_UNUSED, 0, 0, 0});
      D3DDDIARG_CREATEVERTEXSHADERDECL args{UINT(elements.size()), nullptr};
      CHECK(ddi.pfnCreateVertexShaderDecl(&legacy, &args, elements.data()) == S_OK);
      return args.ShaderHandle;
   }
   void bind(HANDLE decl, HANDLE vs, HANDLE ps)
   {
      CHECK(ddi.pfnSetVertexShaderDecl(&legacy, decl) == S_OK);
      CHECK(ddi.pfnSetVertexShaderFunc(&legacy, vs) == S_OK);
      CHECK(ddi.pfnSetPixelShader(&legacy, ps) == S_OK);
   }
   HRESULT state(UINT name, UINT value)
   {
      const D3DDDIARG_RENDERSTATE args{D3DDDIRENDERSTATETYPE(name), value};
      return ddi.pfnSetRenderState(&legacy, &args);
   }
   HRESULT stage(UINT index, D3DDDITEXTURESTAGESTATETYPE name, UINT value)
   {
      const D3DDDIARG_TEXTURESTAGESTATE args{index, name, value};
      return ddi.pfnSetTextureStageState(&legacy, &args);
   }
   HRESULT draw()
   {
      const D3DDDIARG_DRAWPRIMITIVE2 args{D3DPT_TRIANGLELIST, 0, 2};
      return ddi.pfnDrawPrimitive2(&legacy, &args);
   }
   HRESULT draw_indexed()
   {
      static const uint16_t indices[]{0, 1, 2, 3, 4, 5};
      const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 args{D3DPT_TRIANGLELIST, 0, 0, 6, 0, 2};
      return ddi.pfnDrawIndexedPrimitive2(&legacy, &args, 2, indices, nullptr);
   }
};

static bool is_application(const std::vector<uint32_t> &code, const uint32_t *words, size_t count)
{
   return code == std::vector<uint32_t>(words, words + count);
}
#define IS_APPLICATION(code, words) is_application(code, words, ARRAYSIZE(words))

/* POSITIONT disables vertex processing whether or not a shader is bound. --- */
static void transformed_vertices()
{
   section = "POSITIONT with a bound vertex shader";
   std::vector<Submitted> expected;
   {
      Rig control;
      control.bind(control.transformed, nullptr, nullptr);
      CHECK(control.draw() == S_OK && control.draw_indexed() == S_OK);
      control.bind(control.transformed, nullptr, control.pixel);
      CHECK(control.draw() == S_OK);
      expected = backend.draws;
      CHECK(expected.size() == 3);
   }
   Rig r;
   r.bind(r.transformed, r.vertex, nullptr);
   CHECK(r.draw() == S_OK && r.draw_indexed() == S_OK);
   r.bind(r.transformed, r.vertex, r.pixel);
   CHECK(r.draw() == S_OK);
   CHECK(backend.draws.size() == expected.size());
   for (size_t i = 0; i < backend.draws.size() && i < expected.size(); ++i) {
      const auto &actual = backend.draws[i], &wanted = expected[i];
      CHECK(actual.vertex == wanted.vertex && actual.pixel == wanted.pixel);
      CHECK(!IS_APPLICATION(actual.vertex, application_vertex));
      CHECK(IS_APPLICATION(actual.pixel, application_pixel) == (i == 2));
      CHECK(actual.count == 6 && actual.indexed == (i == 1) && actual.firstVertex == wanted.firstVertex);
      CHECK(actual.firstVertex.size() == sizeof(Vertex) && !std::memcmp(actual.firstVertex.data(), quad, sizeof(Vertex)));
   }

   section = "bound vertex shader after a POSITIONT draw";
   CHECK(programmable_shader_mask(&r.legacy) == 3);
   backend.draws.clear();
   r.bind(r.untransformed, r.vertex, r.pixel);
   CHECK(r.draw() == S_OK && backend.draws.size() == 1);
   CHECK(!backend.draws.empty() && IS_APPLICATION(backend.draws.back().vertex, application_vertex));
   const unsigned compiled = backend.compiled;
   for (int i = 0; i < 4; ++i) {
      CHECK(r.ddi.pfnSetVertexShaderDecl(&r.legacy, i & 1 ? r.untransformed : r.transformed) == S_OK);
      CHECK(r.draw() == S_OK);
   }
   CHECK(backend.draws.size() == 5 && backend.compiled == compiled);
   for (size_t i = 1; i < backend.draws.size(); ++i)
      CHECK(IS_APPLICATION(backend.draws[i].vertex, application_vertex) == !(i & 1));

   section = "draws without usable vertex processing";
   backend.draws.clear();
   r.bind(r.untransformed, nullptr, nullptr);
   CHECK(r.draw() == D3DERR_NOTAVAILABLE);
   const D3DDDIARG_SETSTREAMSOURCEFREQ instances{0, D3DSTREAMSOURCE_INDEXEDDATA | 2};
   CHECK(r.ddi.pfnSetStreamSourceFreq(&r.legacy, &instances) == S_OK);
   for (HANDLE vs : {HANDLE(nullptr), r.vertex}) {
      r.bind(r.transformed, vs, nullptr);
      CHECK(r.draw_indexed() == D3DERR_NOTAVAILABLE);
   }
   CHECK(backend.draws.empty());
}

/* The generated pixel stage divides by the transformed coordinate count. --- */
static void transformed_projection()
{
   section = "projected coordinates of POSITIONT draws";
   std::vector<uint32_t> pixel[2];
   for (int bound = 0; bound < 2; ++bound) {
      Rig r;
      r.bind(r.transformed, bound ? r.vertex : nullptr, nullptr);
      CHECK(r.ddi.pfnSetTexture(&r.legacy, 0, &r.texture) == S_OK);
      CHECK(r.stage(0, D3DDDITSS_TEXTURETRANSFORMFLAGS, D3DTTFF_PROJECTED | D3DTTFF_COUNT3) == S_OK);
      D3DDDIARG_VALIDATETEXTURESTAGESTATE passes{};
      CHECK(r.ddi.pfnValidateDevice(&r.legacy, &passes) == S_OK && passes.NumPasses == 1);
      CHECK(r.draw() == S_OK);
      if (!backend.draws.empty()) pixel[bound] = backend.draws[0].pixel;
   }
   CHECK(!pixel[0].empty() && pixel[0] == pixel[1]);
}

/* Values that are promises or belong to system vertex processing. ---------- */
static void tolerated_states()
{
   section = "clipping and range fog states";
   Rig r;
   r.bind(r.transformed, nullptr, nullptr);
   const D3DDDIARG_SETCLIPPLANE plane{0, {1, 0, 0, 0}};
   CHECK(r.ddi.pfnSetClipPlane(&r.legacy, &plane) == S_OK && r.state(D3DRS_CLIPPLANEENABLE, 1) == S_OK);
   CHECK(r.draw() == S_OK);
   const uint64_t planes = r.legacy.clip.version;
   for (UINT value : {0u, 1u, 0u}) {
      CHECK(r.state(D3DRS_CLIPPING, value) == S_OK);
      CHECK(r.state(D3DRS_RANGEFOGENABLE, value) == S_OK);
      CHECK(r.draw() == S_OK);
   }
   CHECK(backend.draws.size() == 4);
   for (const auto &draw : backend.draws) {
      const auto &first = backend.draws[0];
      CHECK(draw.raster.DepthClipEnable && !std::memcmp(&draw.raster, &first.raster, sizeof(first.raster)));
      CHECK(draw.vertex == first.vertex && draw.pixel == first.pixel);
   }
   CHECK(r.legacy.clip.mask == 1 && r.legacy.clip.version == planes);

   section = "states that would change unsupported output";
   const struct { UINT name, value; } refused[] = {
      {D3DDDIRS_LINEPATTERN, 1}, {D3DRS_WRAP0, 1}, {D3DRS_SRGBWRITEENABLE, TRUE},
      {D3DRS_SHADEMODE, D3DSHADE_FLAT}, {D3DRS_FILLMODE, D3DFILL_WIREFRAME},
   };
   for (const auto &state : refused) CHECK(r.state(state.name, state.value) == D3DERR_NOTAVAILABLE);
}

#if __has_include("tgd3d_legacy9_diagnostics.h")
static UINT line_of(const Event &event) { return UINT(event.arg0 >> 32) & 0xffff; }
static UINT total_of(const Event &event) { return UINT(event.arg0); }
#define SLOT(member) (offsetof(D3DDDI_DEVICEFUNCS, member) / sizeof(void *))

/* Every refusal keeps its result; the trace names it without flooding. ----- */
static void refused_calls()
{
   section = "refused calls while the trace is off";
   Rig r;
   const auto &events = tracing.events;
   CHECK(r.state(D3DRS_FILLMODE, D3DFILL_WIREFRAME) == D3DERR_NOTAVAILABLE);
   r.bind(r.untransformed, nullptr, nullptr);
   CHECK(r.draw() == D3DERR_NOTAVAILABLE);
   CHECK(events.empty() && !r.legacy.failures.used && !r.legacy.accepted.used);

   section = "refused state changes";
   tracing.enabled = true;
   for (int i = 0; i < 3; ++i) CHECK(r.state(D3DRS_FILLMODE, D3DFILL_WIREFRAME) == D3DERR_NOTAVAILABLE);
   CHECK(events.size() == 1);
   hostTicks += 999;
   CHECK(r.state(D3DRS_FILLMODE, D3DFILL_WIREFRAME) == D3DERR_NOTAVAILABLE && events.size() == 1);
   CHECK(r.stage(3, D3DDDITSS_MIPFILTER, D3DTEXF_ANISOTROPIC) == D3DERR_NOTAVAILABLE && events.size() == 2);
   CHECK(r.state(D3DRS_FILLMODE, D3DFILL_SOLID) == S_OK && events.size() == 2);
   hostTicks += 1;
   CHECK(r.state(D3DRS_FILLMODE, D3DFILL_WIREFRAME) == D3DERR_NOTAVAILABLE && events.size() == 3);
   if (events.size() == 3) {
      const uint64_t request = uint64_t(D3DRS_FILLMODE) << 32 | D3DFILL_WIREFRAME;
      for (int i : {0, 2}) {
         CHECK(events[i].id == TGD3D_TRACE_LEGACY9_FAILURE && events[i].result == D3DERR_NOTAVAILABLE);
         CHECK(events[i].arg0 >> 48 == SLOT(pfnSetRenderState) && !line_of(events[i]) && events[i].arg1 == request);
      }
      CHECK(total_of(events[0]) == 1 && total_of(events[2]) == 5);
      CHECK(events[1].arg0 >> 48 == SLOT(pfnSetTextureStageState));
      CHECK(events[1].arg1 == (uint64_t(3) << 48 | uint64_t(D3DDDITSS_MIPFILTER) << 32 | D3DTEXF_ANISOTROPIC));
   }

   section = "refused draws";
   tracing.events.clear();
   CHECK(r.draw() == D3DERR_NOTAVAILABLE);
   const D3DDDIARG_SETSTREAMSOURCEFREQ instances{0, D3DSTREAMSOURCE_INDEXEDDATA | 2};
   CHECK(r.ddi.pfnSetStreamSourceFreq(&r.legacy, &instances) == S_OK);
   CHECK(r.draw() == D3DERR_NOTAVAILABLE);
   CHECK(r.state(D3DRS_SHADEMODE, D3DSHADE_FLAT) == D3DERR_NOTAVAILABLE);
   CHECK(events.size() == 3);
   if (events.size() == 3) {
      for (int i : {0, 1})
         CHECK(events[i].arg0 >> 48 == SLOT(pfnDrawPrimitive2) && events[i].result == D3DERR_NOTAVAILABLE &&
               events[i].arg1 == D3DPT_TRIANGLELIST && total_of(events[i]) == 1);
      CHECK(line_of(events[0]) && line_of(events[1]) && line_of(events[0]) != line_of(events[1]));
      CHECK(!line_of(events[2])); // A draw's line never describes a later call.
   }

   section = "more distinct refusals than one log holds";
   tracing.events.clear();
   const UINT before = r.legacy.failures.used, room = DiagnosticLog::capacity - before;
   for (UINT i = 1; i <= 200; ++i) CHECK(r.state(D3DRS_WRAP0, i) == D3DERR_NOTAVAILABLE);
   CHECK(events.size() == room + 1 && total_of(events.back()) == (DiagnosticLog::overflow | 1));
   hostTicks += DiagnosticLog::interval;
   CHECK(r.state(D3DRS_WRAP0, 201) == D3DERR_NOTAVAILABLE);
   CHECK(events.size() == room + 2 && total_of(events.back()) == (DiagnosticLog::overflow | (201 - room)));
   CHECK(r.state(D3DRS_WRAP0, 1) == D3DERR_NOTAVAILABLE);
   CHECK(events.size() == room + 3 && total_of(events.back()) == 2);
   for (const auto &event : events) CHECK(event.id == TGD3D_TRACE_LEGACY9_FAILURE);
}

/* An accepted draw is described by the state that decides its visibility. --- */
static void accepted_draws()
{
   section = "accepted draw records";
   Rig r;
   const auto &events = tracing.events;
   r.bind(r.transformed, r.vertex, nullptr);
   CHECK(r.ddi.pfnSetTexture(&r.legacy, 0, &r.texture) == S_OK);
   CHECK(r.state(D3DRS_ALPHABLENDENABLE, TRUE) == S_OK && r.state(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA) == S_OK);
   CHECK(r.state(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA) == S_OK);
   CHECK(r.state(D3DRS_ALPHATESTENABLE, TRUE) == S_OK && r.state(D3DRS_ALPHAFUNC, D3DCMP_GREATER) == S_OK);
   CHECK(r.state(D3DRS_ALPHAREF, 8) == S_OK);
   CHECK(r.draw() == S_OK && events.empty() && !r.legacy.accepted.used);
   tracing.enabled = true;
   CHECK(r.draw() == S_OK && r.draw() == S_OK && events.size() == 1);
   CHECK(r.state(D3DRS_ALPHATESTENABLE, FALSE) == S_OK && r.draw_indexed() == S_OK && events.size() == 2);
   hostTicks += DiagnosticLog::interval;
   CHECK(r.draw_indexed() == S_OK && events.size() == 3);
   if (events.size() == 3) {
      for (const auto &event : events) CHECK(event.id == TGD3D_TRACE_LEGACY9_DRAW);
      CHECK(events[0].result == 1 && events[0].arg0 == 0x460506f508003021 && events[0].arg1 == 0x0402215700040004);
      CHECK(events[1].result == 1 && events[1].arg0 == 0x470506f000003021 && events[1].arg1 == events[0].arg1);
      CHECK(events[2].result == 2 && events[2].arg0 == events[1].arg0);
   }
   CHECK(backend.draws.size() == 5);
   const D3DDDIARG_DRAWPRIMITIVE2 nothing{D3DPT_TRIANGLELIST, 0, 0};
   CHECK(r.ddi.pfnDrawPrimitive2(&r.legacy, &nothing) == S_OK && events.size() == 3);
}
#else
static void refused_calls() {}
static void accepted_draws() {}
#endif

int main()
{
   transformed_vertices();
   transformed_projection();
   tolerated_states();
   refused_calls();
   accepted_draws();
   std::printf("%s legacy9 draw DDI: %u checks, %u failed\n", failures ? "FAIL" : "PASS", checks, failures);
   return failures != 0;
}
