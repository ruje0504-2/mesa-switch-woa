/* SPDX-License-Identifier: MIT */
#include "host_d3d9.h"

#include "tgd3d_legacy9.h"
#if __has_include("tgd3d_legacy9_queue.h")
#include "tgd3d_legacy9_queue.h"
#define HOST_DRIVER_QUEUE 1
#endif

#include <chrono>
#include <memory>
#include <thread>

namespace host {

/* ------------------------------------------------------------------ */
/* Shader assembler: Shader Model 2 tokens                              */

namespace {

enum : UINT {
   MOV = 0x02000001, ADD = 0x03000002, MUL = 0x03000005, DP4 = 0x03000009, DCL = 0x0200001f, TEXLD = 0x03000042,
   DEF = 0x05000051, END = 0x0000ffff, MOVA = 0x0200002e, ADD_RELATIVE = 0x04000002,
   REP = 0x01000026, ENDREP = 0x00000027, IF = 0x01000028, ENDIF = 0x0000002b,
   /* destination registers with a full write mask, and as sources */
   D_TEMP = 0x800f0000, D_INPUT = 0x900f0000, D_CONST = 0xa00f0000, D_TEXCOORD = 0xb00f0000,
   D_POSITION = 0xc0000000, D_COLOR = 0xd00f0000, D_COORD = 0xe00f0000, D_TARGET = 0x800f0800, D_SAMPLER = 0xa00f0800,
   S_TEMP = 0x80e40000, S_INPUT = 0x90e40000, S_CONST = 0xa0e40000, S_TEXCOORD = 0xb0e40000, S_SAMPLER = 0xa0e40800,
   S_INTEGER = 0xf0e40000, S_BOOLEAN = 0xe0e40800, D_ADDRESS_X = 0xb0010000, S_ADDRESS_X = 0xb0000000, RELATIVE = 0x2000,
};

void append(std::vector<UINT> &code, std::initializer_list<UINT> tokens) { code.insert(code.end(), tokens); }

/* A constant of the shader's own, out of reach of the application's. */
void define_salt(std::vector<UINT> &code, UINT reg, uint32_t salt)
{
   const float value = 1.0f + salt;
   UINT bits;
   memcpy(&bits, &value, sizeof(bits));
   append(code, {DEF, D_CONST | reg, bits, bits, bits, bits});
}

}

std::vector<UINT> assemble9_vertex(const Shader9Desc &d)
{
   HOST_CHECK(d.constants >= 4 && d.constants < 255);
   std::vector<UINT> code = {0xfffe0200};
   define_salt(code, 255, d.salt);
   append(code, {DCL, 0x80000000u | D3DDECLUSAGE_POSITION, D_INPUT | 0});
   if (d.color) append(code, {DCL, 0x80000000u | D3DDECLUSAGE_COLOR, D_INPUT | 1});
   if (d.coordinates) append(code, {DCL, 0x80000000u | D3DDECLUSAGE_TEXCOORD, D_INPUT | 2});
   for (UINT i = 0; i < 4; i++) append(code, {DP4, D_POSITION | 0x10000u << i, S_INPUT | 0, S_CONST | i});
   append(code, {MUL, D_TEMP | 0, S_INPUT | (d.color ? 1u : 0u), S_CONST | 255});
   for (UINT i = 4; i < d.constants; i++) append(code, {ADD, D_TEMP | 0, S_TEMP | 0, S_CONST | i});
   if (d.relative) append(code, {MOVA, D_ADDRESS_X, S_INPUT | 0, ADD_RELATIVE, D_TEMP | 0, S_TEMP | 0, S_CONST | 4 | RELATIVE, S_ADDRESS_X});
   if (d.loop) append(code, {REP, S_INTEGER | 0, ADD, D_TEMP | 0, S_TEMP | 0, S_CONST | 0, ENDREP,
                             IF, S_BOOLEAN | 0, ADD, D_TEMP | 0, S_TEMP | 0, S_CONST | 1, ENDIF});
   if (d.second) append(code, {MOV, D_COORD | 1, S_TEMP | 0});
   append(code, {MOV, D_COLOR | 0, S_TEMP | 0, MOV, D_COORD | 0, S_INPUT | (d.coordinates ? 2u : 0u), END});
   return code;
}

std::vector<UINT> assemble9_pixel(const Shader9Desc &d)
{
   HOST_CHECK(d.constants < 31 && d.textures <= 16);
   std::vector<UINT> code = {0xffff0200};
   define_salt(code, 31, d.salt);
   append(code, {DCL, 0x80000000u, D_INPUT | 0});
   if (d.textures) append(code, {DCL, 0x80000000u, D_TEXCOORD | 0});
   if (d.second) append(code, {DCL, 0x80000000u, D_TEXCOORD | 1});
   for (UINT i = 0; i < d.textures; i++) append(code, {DCL, 0x90000000u, D_SAMPLER | i});
   append(code, {MUL, D_TEMP | 0, S_INPUT | 0, S_CONST | 31});
   for (UINT i = 0; i < d.textures; i++)
      append(code, {TEXLD, D_TEMP | 1, S_TEXCOORD | 0, S_SAMPLER | i, MUL, D_TEMP | 0, S_TEMP | 0, S_TEMP | 1});
   if (d.second) append(code, {ADD, D_TEMP | 0, S_TEMP | 0, S_TEXCOORD | 1});
   for (UINT i = 0; i < d.constants; i++) append(code, {ADD, D_TEMP | 0, S_TEMP | 0, S_CONST | i});
   append(code, {MOV, D_TARGET, S_TEMP | 0, END});
   return code;
}

/* ------------------------------------------------------------------ */

HRESULT Device9::heard(HRESULT hr)
{
   removed_ |= trouble() && removal(hr);
   denied_ |= (queue_ ? memory_failed() : memory_recent()) && hr == E_OUTOFMEMORY;
   return hr;
}
void Device9::check(HRESULT hr, const char *what)
{
   if (SUCCEEDED(hr)) return memory_over();
   heard(hr);
   if (kernel_gone() ? removal(hr) : removed_ || denied_) throw Gone{};
   fprintf(stderr, "Direct3D 9 %s: 0x%08x\n", what, (unsigned)hr);
   abort();
}
void Device9::created(HRESULT hr, const char *what)
{
   if (kernel_gone() && not_made(heard(hr))) throw Gone{};
   check(hr, what);
}

Device9::Device9(Adapter &adapter, bool threads, const Watch *how)
{
   fill_callbacks(&callbacks);
   callbacks.pfnSetAsyncCallbacksCb = [](HANDLE h, BOOL allow) APIENTRY -> HRESULT { return static_cast<Device9 *>(h)->async.set(allow); };
   callbacks.pfnPresentCb = [](HANDLE h, D3DDDICB_PRESENT *args) APIENTRY -> HRESULT {
      auto *const device = static_cast<Device9 *>(h);
      const Outside here;
      HOST_CHECK(args->hContext && !args->hSrcAllocation && !args->hDstAllocation);
      kernel_moment();
      context_runtime(args->hContext);
      device->async.enter();
      device->async.leave();
      ++device->presents_;
      if (device->showing && !kernel_gone()) device->showing();
      return kernel_gone() ? D3DDDIERR_DEVICEREMOVED : S_OK;
   };
   D3DDDIARG_CREATEDEVICE args = {};
   args.hDevice = this;
   args.Interface = tgd3d::D3D9_RUNTIME_INTERFACE;
   args.Version = D3D_UMD_INTERFACE_VERSION_WDDM2_0;
   args.pCallbacks = &callbacks;
   args.pDeviceFuncs = &ddi;
   args.Flags.AllowMultithreading = threads;
   HRESULT hr;
   {
      const Inside here;
      hr = tgd3d::legacy9_create_device(&adapter.state, &args);
   }
   if (FAILED(hr)) kernel_check_device(this);
   created(hr, "CreateDevice");
   handle = args.hDevice;
#ifdef HOST_DRIVER_QUEUE
   /* The functions tell whether there is a queue, while the handle does not. */
   D3DDDI_DEVICEFUNCS plain = {};
   tgd3d::legacy9::install_query_functions(&plain);
   has_queue_ = ddi.pfnCreateQuery != plain.pfnCreateQuery;
#endif
   living_device = state();
   if (how) watch(*how);
   try {
      initialize();
   } catch (const Gone &) {
      destroy();
      throw;
   }
}
Device9::~Device9() { destroy(); }
void Device9::destroy()
{
   living_device = nullptr;
   HRESULT hr;
   {
      const Inside here;
      hr = ddi.pfnDestroyDevice(handle);
   }
   if (!trouble() || !removal(hr)) check(hr, "DestroyDevice");
   kernel_check_device(this);
}

HANDLE Device9::surface(UINT width, UINT height, D3DDDIFORMAT format, bool target)
{
   D3DDDI_SURFACEINFO info = {width, height, 1};
   D3DDDIARG_CREATERESOURCE2 d = {};
   d.Format = format;
   d.Pool = D3DDDIPOOL_VIDEOMEMORY;
   d.pSurfList = &info;
   d.SurfCount = d.MipLevels = 1;
   if (target) d.Flags.RenderTarget = 1;
   else d.Flags.ZBuffer = 1;
   created(ddi.pfnCreateResource2(handle, &d), "CreateResource(surface)");
   return d.hResource;
}

HANDLE Device9::texture(UINT width, UINT height, UINT levels, D3DDDIFORMAT format, const void *data)
{
   std::vector<D3DDDI_SURFACEINFO> info;
   for (UINT l = 0; l < levels; l++) {
      const UINT w = std::max(1u, width >> l), h = std::max(1u, height >> l);
      info.push_back({w, h, 1, data, w * 4, 0});
   }
   D3DDDIARG_CREATERESOURCE2 d = {};
   d.Format = format;
   d.Pool = D3DDDIPOOL_VIDEOMEMORY;
   d.pSurfList = info.data();
   d.SurfCount = d.MipLevels = levels;
   d.Flags.Texture = 1;
   created(ddi.pfnCreateResource2(handle, &d), "CreateResource(texture)");
   return d.hResource;
}

HANDLE Device9::target_texture(UINT width, UINT height, D3DDDIFORMAT format)
{
   D3DDDI_SURFACEINFO info = {width, height, 1};
   D3DDDIARG_CREATERESOURCE2 d = {};
   d.Format = format;
   d.Pool = D3DDDIPOOL_VIDEOMEMORY;
   d.pSurfList = &info;
   d.SurfCount = d.MipLevels = 1;
   d.Flags.Texture = d.Flags.RenderTarget = 1;
   created(ddi.pfnCreateResource2(handle, &d), "CreateResource(target texture)");
   return d.hResource;
}

HANDLE Device9::system_texture(UINT width, UINT height, UINT levels, D3DDDIFORMAT format, void *data)
{
   std::vector<D3DDDI_SURFACEINFO> info;
   auto *at = static_cast<uint8_t *>(data);
   for (UINT l = 0; l < levels; l++) {
      const UINT w = std::max(1u, width >> l), h = std::max(1u, height >> l);
      info.push_back({w, h, 1, at, w * 4, 0});
      at += size_t(w) * h * 4;
   }
   D3DDDIARG_CREATERESOURCE2 d = {};
   d.Format = format;
   d.Pool = D3DDDIPOOL_SYSTEMMEM;
   d.pSurfList = info.data();
   d.SurfCount = d.MipLevels = levels;
   d.Flags.Texture = 1;
   created(ddi.pfnCreateResource2(handle, &d), "CreateResource(system texture)");
   return d.hResource;
}

HANDLE Device9::buffer(UINT bytes, bool dynamic, const void *data, UINT index_size, bool locked)
{
   D3DDDI_SURFACEINFO info = {bytes, 1, 1, data, bytes, bytes};
   D3DDDIARG_CREATERESOURCE2 d = {};
   d.Format = index_size == 2 ? D3DDDIFMT_INDEX16 : index_size == 4 ? D3DDDIFMT_INDEX32 : D3DDDIFMT_VERTEXDATA;
   d.Pool = D3DDDIPOOL_VIDEOMEMORY;
   d.pSurfList = &info;
   d.SurfCount = d.MipLevels = 1;
   d.Flags.VertexBuffer = !index_size;
   d.Flags.IndexBuffer = index_size != 0;
   d.Flags.Dynamic = dynamic;
   d.Flags.WriteOnly = 1;
   d.Flags.MightDrawFromLocked = locked;
   created(ddi.pfnCreateResource2(handle, &d), "CreateResource(buffer)");
   return d.hResource;
}
HANDLE Device9::vertex_buffer(UINT bytes, bool dynamic, const void *data, bool locked)
{
   return buffer(bytes, dynamic, data, 0, locked);
}
HANDLE Device9::index_buffer(UINT bytes, bool dynamic, const void *data, UINT index_size, bool locked)
{
   return buffer(bytes, dynamic, data, index_size, locked);
}

HANDLE Device9::declaration(std::initializer_list<D3DDDIVERTEXELEMENT> elements)
{
   D3DDDIARG_CREATEVERTEXSHADERDECL d = {};
   d.NumVertexElements = elements.size();
   created(ddi.pfnCreateVertexShaderDecl(handle, &d, elements.begin()), "CreateVertexShaderDecl");
   return d.ShaderHandle;
}
HANDLE Device9::vertex_shader(const std::vector<UINT> &code)
{
   D3DDDIARG_CREATEVERTEXSHADERFUNC d = {UINT(code.size() * 4)};
   created(ddi.pfnCreateVertexShaderFunc(handle, &d, code.data()), "CreateVertexShaderFunc");
   return d.ShaderHandle;
}
HANDLE Device9::pixel_shader(const std::vector<UINT> &code)
{
   D3DDDIARG_CREATEPIXELSHADER d = {UINT(code.size() * 4)};
   created(ddi.pfnCreatePixelShader(handle, &d, code.data()), "CreatePixelShader");
   return d.ShaderHandle;
}

void Device9::state(D3DRENDERSTATETYPE state, UINT value)
{
   const D3DDDIARG_RENDERSTATE d = {D3DDDIRENDERSTATETYPE(state), value};
   check(ddi.pfnSetRenderState(handle, &d), "SetRenderState");
}
void Device9::stage(UINT stage, D3DDDITEXTURESTAGESTATETYPE state, UINT value)
{
   const D3DDDIARG_TEXTURESTAGESTATE d = {stage, state, value};
   check(ddi.pfnSetTextureStageState(handle, &d), "SetTextureStageState");
}
void Device9::bind_texture(UINT stage, HANDLE texture) { check(ddi.pfnSetTexture(handle, stage, texture), "SetTexture"); }
void Device9::stream(UINT index, HANDLE buffer, UINT offset, UINT stride)
{
   const D3DDDIARG_SETSTREAMSOURCE d = {index, buffer, offset, stride};
   check(ddi.pfnSetStreamSource(handle, &d), "SetStreamSource");
}
void Device9::user_stream(UINT index, const void *data, UINT stride)
{
   const D3DDDIARG_SETSTREAMSOURCEUM d = {index, stride};
   check(ddi.pfnSetStreamSourceUm(handle, &d, data), "SetStreamSourceUm");
}
void Device9::frequency(UINT index, UINT divider)
{
   const D3DDDIARG_SETSTREAMSOURCEFREQ d = {index, divider};
   check(ddi.pfnSetStreamSourceFreq(handle, &d), "SetStreamSourceFreq");
}
void Device9::indices(HANDLE buffer, UINT index_size)
{
   const D3DDDIARG_SETINDICES d = {buffer, index_size};
   check(ddi.pfnSetIndices(handle, &d), "SetIndices");
}
void Device9::vs_constants(UINT first, UINT count, const void *data)
{
   const D3DDDIARG_SETVERTEXSHADERCONST d = {first, count};
   check(ddi.pfnSetVertexShaderConst(handle, &d, data), "SetVertexShaderConst");
}
void Device9::ps_constants(UINT first, UINT count, const void *data)
{
   const D3DDDIARG_SETPIXELSHADERCONST d = {first, count};
   check(ddi.pfnSetPixelShaderConst(handle, &d, static_cast<const FLOAT *>(data)), "SetPixelShaderConst");
}
void Device9::target(HANDLE color, HANDLE depth)
{
   const D3DDDIARG_SETRENDERTARGET c = {0, color, 0};
   check(ddi.pfnSetRenderTarget(handle, &c), "SetRenderTarget");
   const D3DDDIARG_SETDEPTHSTENCIL z = {depth};
   check(ddi.pfnSetDepthStencil(handle, &z), "SetDepthStencil");
}
void Device9::viewport(UINT width, UINT height, UINT x, UINT y)
{
   const D3DDDIARG_VIEWPORTINFO v = {x, y, width, height};
   check(ddi.pfnSetViewport(handle, &v), "SetViewport");
   const D3DDDIARG_ZRANGE z = {0.0f, 1.0f};
   check(ddi.pfnSetZRange(handle, &z), "SetZRange");
}
void Device9::scissor(LONG left, LONG top, LONG right, LONG bottom)
{
   const RECT r = {left, top, right, bottom};
   check(ddi.pfnSetScissorRect(handle, &r), "SetScissorRect");
}
void Device9::clear(UINT color, bool depth)
{
   const D3DDDIARG_CLEAR d = {D3DCLEAR_TARGET | (depth ? D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL : 0u) | 8u, color, 1.0f, 0};
   check(without_late(ddi.pfnClear(handle, &d, 0, nullptr)), "Clear");
}
void Device9::fill(HANDLE surface, const RECT &rect, UINT color)
{
   const D3DDDIARG_COLORFILL d = {surface, 0, rect, color};
   check(without_late(ddi.pfnColorFill(handle, &d)), "ColorFill");
}
void Device9::stretch(HANDLE to, HANDLE from, const RECT &rect)
{
   D3DDDIARG_BLT d = {};
   d.hSrcResource = from;
   d.hDstResource = to;
   d.SrcRect = d.DstRect = rect;
   check(without_late(ddi.pfnBlt(handle, &d)), "Blt");
}
void Device9::update_texture(HANDLE to, HANDLE from, const RECT &rect)
{
   D3DDDIARG_TEXBLT1 d = {};
   d.hDstResource = to;
   d.hSrcResource = from;
   d.SrcRect = rect;
   d.DstPoint = {rect.left, rect.top};
   check(ddi.pfnTexBlt1(handle, &d), "TexBlt1");
}
void *Device9::lock_texture(HANDLE texture, const RECT &rect, UINT *pitch)
{
   D3DDDIARG_LOCK d = {};
   d.hResource = texture;
   d.Area = rect;
   d.Flags.AreaValid = d.Flags.WriteOnly = 1;
   check(ddi.pfnLock(handle, &d), "Lock(texture)");
   *pitch = d.Pitch;
   return d.pSurfData;
}

HANDLE Device9::occlusion_query()
{
   D3DDDIARG_CREATEQUERY d = {D3DDDIQUERYTYPE_OCCLUSION};
   created(ddi.pfnCreateQuery(handle, &d), "CreateQuery");
   return d.hQuery;
}
void Device9::issue(HANDLE query, bool begin)
{
   D3DDDIARG_ISSUEQUERY d = {query};
   d.Flags.Begin = begin;
   d.Flags.End = !begin;
   check(ddi.pfnIssueQuery(handle, &d), "IssueQuery");
}
bool Device9::result(HANDLE query, UINT *count)
{
   const D3DDDIARG_GETQUERYDATA d = {query, count};
   const HRESULT hr = ddi.pfnGetQueryData(handle, &d);
   if (hr != S_FALSE) check(hr, "GetQueryData");
   return hr == S_OK;
}

void *Device9::lock(HANDLE buffer, UINT offset, UINT bytes, Lock kind, bool drawn)
{
   D3DDDIARG_LOCK d = {};
   d.hResource = buffer;
   d.Range = {offset, bytes};
   d.Flags.RangeValid = bytes != 0;
   d.Flags.NoOverwrite = kind == NoOverwrite;
   d.Flags.Discard = kind == Discard;
   d.Flags.ReadOnly = kind == ReadOnly;
   d.Flags.WriteOnly = kind == NoOverwrite || kind == Discard;
   d.Flags.MightDrawFromLocked = drawn;
   check(ddi.pfnLock(handle, &d), "Lock");
   return d.pSurfData;
}
void Device9::unlock(HANDLE buffer)
{
   D3DDDIARG_UNLOCK d = {};
   d.hResource = buffer;
   check(ddi.pfnUnlock(handle, &d), "Unlock");
}

void Device9::draw(UINT first_vertex, UINT triangles)
{
   const D3DDDIARG_DRAWPRIMITIVE d = {D3DPT_TRIANGLELIST, first_vertex, triangles};
   check(without_late(ddi.pfnDrawPrimitive(handle, &d, nullptr)), "DrawPrimitive");
}
void Device9::draw_indexed(INT base, UINT minimum, UINT vertices, UINT start, UINT triangles)
{
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE d = {D3DPT_TRIANGLELIST, base, minimum, vertices, start, triangles};
   check(without_late(ddi.pfnDrawIndexedPrimitive(handle, &d)), "DrawIndexedPrimitive");
}
void Device9::flush()
{
   check(ddi.pfnFlush1(handle, 0), "Flush");
   if (const HANDLE context = state()->hContext) context_runtime(context);
}
void Device9::present()
{
   D3DDDIARG_PRESENT1 d = {};
   d.Flags.ColorFill = 1;
   const unsigned before = presents_;
   check(ddi.pfnPresent1(handle, &d), "Present1");
   HOST_CHECK(presents_ > before);
}

/* ------------------------------------------------------------------ */
/* The driver behind its queue                                          */

#ifdef HOST_DRIVER_QUEUE
template<typename... Args, HRESULT (APIENTRY *D3DDDI_DEVICEFUNCS::*member)(HANDLE, Args...), bool draw>
struct Device9::Watched<member, draw> {
   static HRESULT APIENTRY call(HANDLE h, Args... args)
   {
      auto *const legacy = static_cast<tgd3d::legacy9::LegacyDevice *>(h);
      auto *const device = static_cast<Device9 *>(legacy->slot.state->hRTDevice.handle);
      device->seen_by_driver();
      const HRESULT hr = (device->behind_.*member)(h, args...);
      const bool missing = trouble() && not_made(hr);
      device->astray_ |= missing;
      if (draw) {
         device->drawn_ = hr;
         device->drawn_by_others_ += NtCurrentTeb() != device->thread_;
      }
      if (draw ? FAILED(hr) : missing) { /* for anything else the driver has no reason */
         const unsigned at = device->failed_.load(std::memory_order_relaxed);
         device->failures_[at % device->failures_.size()].store(hr, std::memory_order_relaxed);
         device->failed_.store(at + 1, std::memory_order_relaxed);
      }
      return hr;
   }
};

/* This never gets to the driver, and nothing else here makes such a call. */
HRESULT APIENTRY Device9::waited(HANDLE h, const D3DDDIARG_WINFO *args)
{
   const Outside here;
   std::function<void()> *what = nullptr;
   memcpy(&what, args, sizeof(what));
   const std::unique_ptr<std::function<void()>> owner(what);
   auto *const legacy = static_cast<tgd3d::legacy9::LegacyDevice *>(h);
   static_cast<Device9 *>(legacy->slot.state->hRTDevice.handle)->seen_by_driver();
   passing_on = true;
   (*what)();
   passing_on = false;
   return S_OK;
}

HRESULT APIENTRY Device9::presented(HANDLE h, D3DDDIARG_PRESENT1 *args)
{
   auto *const legacy = static_cast<tgd3d::legacy9::LegacyDevice *>(h);
   auto *const device = static_cast<Device9 *>(legacy->slot.state->hRTDevice.handle);
   device->later_ += legacy->lateCount;
   return device->behind_.pfnPresent1(h, args);
}

void Device9::seen_by_driver()
{
   if (NtCurrentTeb() == thread_) return;
   dice_ = dice_ * 1664525 + 1013904223;
   if (dice_ >> 24 < slow_) std::this_thread::sleep_for(std::chrono::microseconds(dice_ >> 12 & 255));
}
#endif

tgd3d::Device *Device9::state() const
{
   auto *device = static_cast<tgd3d::legacy9::LegacyDevice *>(handle);
#ifdef HOST_DRIVER_QUEUE
   if (has_queue_) device = static_cast<tgd3d::legacy9::QueuedDevice *>(handle)->device;
#endif
   return device->slot.state;
}

void Device9::watch(const Watch &how)
{
#ifdef HOST_DRIVER_QUEUE
   const char *const worker = getenv("TGD3D_D3D9_WORKER");
   HOST_CHECK(has_queue_ == (worker && worker[0] == '1') || memory_failed()); /* then it does without */
   if (has_queue_) {
      queue_ = static_cast<tgd3d::legacy9::QueuedDevice *>(handle);
      HOST_CHECK(queue_->runtime == this && queue_->device->queued);
      driver_ = queue_->device;
      queue_->calls.batchBytes = how.batch;
      queue_->calls.wakeBytes = how.wake;
      queue_->calls.spinMicroseconds = how.spin;
      slow_ = how.slow;
      behind_ = queue_->direct;
      queue_->direct.pfnUpdateWInfo = waited;
      queue_->direct.pfnPresent1 = presented;
      queue_->direct.pfnDrawPrimitive = Watched<&D3DDDI_DEVICEFUNCS::pfnDrawPrimitive>::call;
      queue_->direct.pfnDrawPrimitive2 = Watched<&D3DDDI_DEVICEFUNCS::pfnDrawPrimitive2>::call;
      queue_->direct.pfnDrawIndexedPrimitive = Watched<&D3DDDI_DEVICEFUNCS::pfnDrawIndexedPrimitive>::call;
      queue_->direct.pfnDrawIndexedPrimitive2 = Watched<&D3DDDI_DEVICEFUNCS::pfnDrawIndexedPrimitive2>::call;
      queue_->direct.pfnClear = Watched<&D3DDDI_DEVICEFUNCS::pfnClear, false>::call;
      queue_->direct.pfnColorFill = Watched<&D3DDDI_DEVICEFUNCS::pfnColorFill, false>::call;
      queue_->direct.pfnBlt = Watched<&D3DDDI_DEVICEFUNCS::pfnBlt, false>::call;
      return;
   }
   using Wish = tgd3d::VulkanAdapter::ShaderThreads;
   driver_ = static_cast<tgd3d::legacy9::LegacyDevice *>(handle);
   HOST_CHECK(worker || driver_->slot.state->adapter->vk.callThread == Wish::Never); /* without a word */
   HOST_CHECK(!driver_->queued);
#else
   driver_ = static_cast<tgd3d::legacy9::LegacyDevice *>(handle);
#endif
}

thread_local bool Device9::passing_on = false;

void Device9::then(std::function<void()> what)
{
   if (!queue_) {
      what();
      return;
   }
   auto *const waiting = new std::function<void()>(std::move(what));
   D3DDDIARG_WINFO args = {};
   static_assert(sizeof(waiting) <= sizeof(args));
   memcpy(static_cast<void *>(&args), &waiting, sizeof(waiting));
   check(ddi.pfnUpdateWInfo(handle, &args), "UpdateWInfo");
}

void Device9::finish()
{
   D3DDDIARG_COUNTER_INFO info = {};
   if (queue_) ddi.pfnCheckCounterInfo(handle, &info);
}

HRESULT Device9::without_late(HRESULT hr)
{
   if (!queue_ || SUCCEEDED(hr)) return hr;
   const unsigned failed = failed_.load(std::memory_order_relaxed);
   for (unsigned i = std::max<int64_t>(told_, int64_t(failed) - failures_.size()); i < failed; i++) {
      if (failures_[i % failures_.size()].load(std::memory_order_relaxed) != hr) continue;
      told_ = i + 1;
      return S_OK;
   }
   return hr;
}

void Device9::initialize()
{
   const struct { D3DRENDERSTATETYPE state; UINT value; } states[] = {
      {D3DRS_ZENABLE, D3DZB_TRUE}, {D3DRS_FILLMODE, D3DFILL_SOLID}, {D3DRS_SHADEMODE, D3DSHADE_GOURAUD},
      {D3DRS_ZWRITEENABLE, TRUE}, {D3DRS_ALPHATESTENABLE, FALSE}, {D3DRS_LASTPIXEL, TRUE},
      {D3DRS_SRCBLEND, D3DBLEND_ONE}, {D3DRS_DESTBLEND, D3DBLEND_ZERO}, {D3DRS_CULLMODE, D3DCULL_CCW},
      {D3DRS_ZFUNC, D3DCMP_LESSEQUAL}, {D3DRS_ALPHAREF, 0}, {D3DRS_ALPHAFUNC, D3DCMP_ALWAYS},
      {D3DRS_DITHERENABLE, FALSE}, {D3DRS_ALPHABLENDENABLE, FALSE}, {D3DRS_FOGENABLE, FALSE},
      {D3DRS_SPECULARENABLE, FALSE}, {D3DRS_STENCILENABLE, FALSE}, {D3DRS_TEXTUREFACTOR, 0xffffffff},
      {D3DRS_COLORWRITEENABLE, 15}, {D3DRS_BLENDOP, D3DBLENDOP_ADD}, {D3DRS_SCISSORTESTENABLE, FALSE},
      {D3DRS_MULTISAMPLEANTIALIAS, TRUE}, {D3DRS_MULTISAMPLEMASK, 0xffffffff},
   };
   for (const auto &s : states) state(s.state, s.value);
   for (UINT i = 0; i < 8; i++) {
      stage(i, D3DDDITSS_COLOROP, i ? D3DTOP_DISABLE : D3DTOP_MODULATE);
      stage(i, D3DDDITSS_COLORARG1, D3DTA_TEXTURE);
      stage(i, D3DDDITSS_COLORARG2, D3DTA_CURRENT);
      stage(i, D3DDDITSS_ALPHAOP, i ? D3DTOP_DISABLE : D3DTOP_SELECTARG1);
      stage(i, D3DDDITSS_ALPHAARG1, D3DTA_TEXTURE);
      stage(i, D3DDDITSS_ALPHAARG2, D3DTA_CURRENT);
      stage(i, D3DDDITSS_TEXCOORDINDEX, i);
      stage(i, D3DDDITSS_ADDRESSU, D3DTADDRESS_WRAP);
      stage(i, D3DDDITSS_ADDRESSV, D3DTADDRESS_WRAP);
      stage(i, D3DDDITSS_MINFILTER, D3DTEXF_LINEAR);
      stage(i, D3DDDITSS_MAGFILTER, D3DTEXF_LINEAR);
      stage(i, D3DDDITSS_MIPFILTER, D3DTEXF_POINT);
   }
}

}
