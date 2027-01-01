/* SPDX-License-Identifier: MIT
 * Built by test-display-primary.py with the production Blt/copy_color bodies.
 * The Windows contract separately observes the Vulkan commands they record.
 */
#include "../tgd3d_legacy9_texture.h"
#include "../tgd3d_legacy9_registry.h"
#include "../tgd3d_legacy9_buffer.h"
#include <vulkan/vulkan_core.h>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <initializer_list>

using UINT = uint32_t;
using LONG = int32_t;
using BYTE = uint8_t;
using HRESULT = int32_t;
using HANDLE = void *;
#define APIENTRY
#define FAILED(hr) ((hr) < 0)
#define SUCCEEDED(hr) ((hr) >= 0)
constexpr HRESULT E_PENDING = int32_t(0x8000000a);
constexpr HRESULT S_OK = 0, E_INVALIDARG = int32_t(0x80070057), E_OUTOFMEMORY = int32_t(0x8007000e),
                  D3DERR_NOTAVAILABLE = int32_t(0x8876086a), D3DERR_INVALIDCALL = int32_t(0x8876086c),
                  DXGI_ERROR_UNSUPPORTED = int32_t(0x887a0004), DXGI_ERROR_INVALID_CALL = int32_t(0x887a0001),
                  DXGI_ERROR_DEVICE_REMOVED = int32_t(0x887a0005), DXGI_ERROR_DEVICE_RESET = int32_t(0x887a0007),
                  D3DDDIERR_DEVICEREMOVED = int32_t(0x88760870), S_PRESENT_OCCLUDED = 0x08760878, E_FAIL = int32_t(0x80004005);
enum { TGD3D_TRACE_LEGACY9 = 31, D3DDDI_FLIPINTERVAL_FOUR = 4 };
static struct { UINT count; HRESULT hr; uint64_t key, data; } event;
static void trace(UINT id, HRESULT hr, uint64_t key, uint64_t data) {
   assert(id == TGD3D_TRACE_LEGACY9); event = {event.count+1,hr,key,data};
}
enum { DXGI_FORMAT_B8G8R8A8_UNORM = 87, DXGI_FORMAT_B8G8R8X8_UNORM = 88 };
enum { D3D10_DDI_BIND_SHADER_RESOURCE = 8, D3D10_DDI_BIND_RENDER_TARGET = 32, D3D10_DDI_BIND_DEPTH_STENCIL = 64,
       D3D10_DDI_BIND_PRESENT = 128, D3D11_DDI_BIND_UNORDERED_ACCESS = 256, D3D10_DDI_MAP_READ = 1 };
struct RECT { LONG left, top, right, bottom; };
static bool EqualRect(const RECT *a, const RECT *b) {
   return a->left == b->left && a->right == b->right && a->top == b->top && a->bottom == b->bottom;
}
// The callbacks read all 32 bits through Value. Keep the unused bits in
// the initialized word too, as in d3dumddi.h, rather than leaving padding.
union D3DDDI_BLTFLAGS { struct { UINT Point:1, Linear:1, Other:30; }; UINT Value; };
struct D3DDDIARG_BLT { HANDLE hSrcResource, hDstResource; UINT SrcSubResourceIndex, DstSubResourceIndex; RECT SrcRect, DstRect; D3DDDI_BLTFLAGS Flags; };
union D3DDDI_PRESENTFLAGS {
   struct { UINT Blt:1, ColorFill:1, Flip:1, AllowTearing:1, AllowFlexibleRefresh:1, Reserved:27; };
   UINT Value;
};
struct D3DDDIARG_PRESENT {
   HANDLE hSrcResource{}, hDstResource{}; UINT SrcSubResourceIndex{}, DstSubResourceIndex{};
   D3DDDI_PRESENTFLAGS Flags{}; UINT FlipInterval{};
};
struct D3DDDIARG_PRESENTSURFACE { HANDLE hResource; UINT SubResourceIndex; };
struct D3DDDIARG_PRESENT1 {
   const D3DDDIARG_PRESENTSURFACE *phSrcResources{}; UINT SrcResources{}; HANDLE hDstResource{};
   UINT DstSubResourceIndex{}; D3DDDI_PRESENTFLAGS Flags{}; UINT FlipInterval{}, Reserved{}, DirtyRects{}; const RECT *pDirtyRects{};
};
struct D3DDDIARG_BUFFERBLT1 { HANDLE hDstResource{}, hSrcResource{}; UINT Offset{}; struct { UINT Offset, Size; } SrcRange{}; UINT CopyFlags{}; };
enum { D3DDDI_COPY_DISCARD = 2 };
using D3DKMT_HANDLE = UINT;
struct D3DDDICB_PRESENT { UINT hSrcAllocation{}, hDstAllocation{}, hContext{}; };
struct RuntimeResource { UINT allocation{}; };
static UINT runtime_allocation(RuntimeResource *r) { return r ? r->allocation : 0; }
static bool runtime_is_primary(RuntimeResource *) { return false; }
static bool runtime_is_displayable(RuntimeResource *r) { return r != nullptr; }
struct Device {
   HRESULT lost{}; UINT hContext{1};
   uint64_t completed{}; // submissions the GPU is through with
   uint64_t submitted{}, completedCache{};
   struct { uint64_t backpressureNs{}; } stats;
   struct { HANDLE handle{}; } hRTDevice;
   struct {
      HRESULT ready{}, paced{}; UINT waits{};
      HRESULT prepare() { return ready; }
      HRESULT finish(uint64_t *ns) { if (ns) *ns = 55; ++waits; return paced; }
   } framePacer;
};
static bool sequence_done(Device *device, uint64_t sequence) { return sequence <= device->completed; }
static UINT frameSamples, flushes;
static HRESULT frameResult, flushResult;
static bool timing;
static UINT expectedStamps = 4;
static HRESULT expectedCallback, expectedResult;
static bool expectedPacing = true, expectedPresent1;
static uint64_t ticks, timingCount, callbackTicks;
static uint64_t expectedPressure = 29, expectedSeq = 18, expectedDone = 16;
constexpr int TGD3D_TIMING_LEGACY9_PRESENT = 7;
static bool trace_timing_enabled() { return timing; }
static uint64_t qpc_now() { assert(timing); return ++ticks; }
static HRESULT flush_present(Device *, uint64_t *end) {
   ++flushes;
   if (end) *end = qpc_now();
   return flushResult;
}
static void trace_timing(int kind, HRESULT hr, uint64_t seq, uint64_t done,
                         const uint64_t *stamps, const uint64_t *values) {
   assert(timing && kind == 7 && hr == expectedResult && seq == expectedSeq && done == expectedDone);
   for (UINT i = 0; i < 4; ++i)
      assert(stamps[i] == (i < expectedStamps ? i + 1 + (i == 3 ? callbackTicks : 0) : 0));
   assert(values[0] == 4 && values[1] == 1 && values[2] == expectedPressure);
   assert(values[3] == (expectedPacing ? 55u : 0u));
   assert(values[4] == expectedPresent1 && values[5] == uint32_t(expectedCallback));
   ++timingCount;
}
static void trace_frame(Device *, HRESULT hr) { ++frameSamples; frameResult = hr; }
struct D3D10_DDI_BOX { LONG left, top, front, right, bottom, back; };
struct D3D10DDI_MAPPED_SUBRESOURCE { void *pData; UINT RowPitch; };
struct D3DDDIARG_UPDATESUBRESOURCEUP {
   HANDLE hResource; UINT SubResourceIndex;
   struct { UINT Left,Top,Right,Bottom,Front,Back; } DstBox;
   struct { bool BoxValid; } Flags; UINT RowPitch; const void *pSysMemUP;
};

namespace tgd3d::legacy9 {
struct Surface;
struct LegacyDevice {
   Surface *surfaces{};
   HandleIndex<Surface> surfaceIndex;
   HRESULT error{};
   struct { Device *state{}; } slot;
   HRESULT (*present)(HANDLE,D3DDDICB_PRESENT *){};
   struct {
      void (*pfnResourceCopyRegion)(void *,Surface *,UINT,UINT,UINT,UINT,Surface *,UINT,const D3D10_DDI_BOX *);
      void (*pfnResourceResolveSubresource)(void *,Surface *,UINT,Surface *,UINT,UINT);
      void (*pfnResourceMap)(void *,Surface *,UINT,UINT,UINT,D3D10DDI_MAPPED_SUBRESOURCE *);
      void (*pfnResourceUnmap)(void *,Surface *,UINT);
   } graphics{};
   void begin() { error = S_OK; }
   void *handle() { return this; }
};
struct Surface {
   LegacyDevice *owner{}; Surface *next{};
   UINT format{}, samples{1}, bind{};
   UINT width{1280}, height{720}, levels{1}, lockedLevels{};
   bool cube{};
   struct { RuntimeResource *runtime{}; } storage;
   bool system{}, target{true}, volume{}, depthTarget{}, locked{}, shadowCurrent{};
   struct Level { BYTE *bytes{}; UINT pitch{}; bool cpuCurrent{}; } *texture{};
   BYTE *external{};
   BYTE *bytes{};
   // The production state, which also remembers the last write it was told of.
   struct : BufferUploadState {
      UINT offset{}, size{}, calls{};
      template<typename Uses> void written(UINT o, UINT n, const Uses &uses) {
         offset = o; size = n; ++calls;
         BufferUploadState::written(o, n, uses);
      }
   } bufferUpload;
   struct Common { uint64_t sliceLastUse{}; } use;
   Common *common() { return &use; }
   BYTE *bufferData() { return bytes; }
   UINT subresources() const { return 1; }
   UINT subWidth(UINT) const { return 1280; }
   UINT subHeight(UINT) const { return 720; }
   RECT bounds(UINT) const { return {0,0,1280,720}; }
   bool subLocked(UINT) const { return locked; }
   bool isBuffer() const { return !format; }
   bool sameFormat(const Surface &other) const { return format == other.format; }
   UINT blockSize() const { return 1; }
   UINT rowCount(UINT h) const { return h; }
   UINT rowBytes(UINT w) const { return 4*w; }
   UINT byteColumn(UINT x) const { return 4*x; }
   Surface *resource() { return this; }
   Surface *staging() { return this; }
};
// Same lookup as tgd3d_legacy9.h.
inline Surface *find_surface(LegacyDevice *dev, HANDLE handle)
{
   return find_linked(dev->surfaceIndex, dev->surfaces, handle);
}
HRESULT check_blt(const Surface *,const Surface *,const D3DDDIARG_BLT *);
HRESULT check_copy(const Surface *,UINT,const RECT &,const Surface *,UINT,const RECT &);
HRESULT copy_color(Surface *,UINT,const RECT &,Surface *,UINT,const RECT &);
}
using namespace tgd3d::legacy9;
struct DeviceDdiScope { explicit DeviceDdiScope(void *) {} };
static Surface *R(Surface *s) { return s; }
static HRESULT prepare_texture_subresource(Surface *,UINT) { return S_OK; }
static HRESULT update_subresource_locked(LegacyDevice *,const D3DDDIARG_UPDATESUBRESOURCEUP *) { std::abort(); }
static HRESULT external_rows(Surface *,const RECT &,bool) { std::abort(); }
static HRESULT read_color(Surface *,UINT,UINT,D3D10DDI_MAPPED_SUBRESOURCE *) { std::abort(); }
static RECT from, to;
static UINT draws, copies;
static HRESULT drawResult;
static HRESULT blit_bgra_targets(void *,Surface *dst,UINT d,const RECT &b,Surface *src,UINT s,const RECT &a) {
   assert(src != dst && !s && !d && EqualRect(&from,&a) && EqualRect(&to,&b));
   ++draws;
   return drawResult;
}
// The contracts have the real one. Here it counts when it is called.
static UINT chores;
static void do_late_chores(LegacyDevice *) { ++chores; }
#include "legacy_blt.inc"
#include "legacy_present.inc"

static void test_present(LegacyDevice &dev, Surface &src) {
   D3DDDIARG_PRESENTSURFACE surface{&src,0};
   D3DDDIARG_PRESENT1 one{};
   one.phSrcResources = &surface; one.SrcResources = 1; one.Flags.Flip = 1; one.FlipInterval = 1;
   const auto check = [&](HRESULT expected) {
      const UINT before = event.count;
      assert(present1(&dev,&one) == expected && event.count == before+1 && event.hr == expected);
      assert(event.key == ((uint64_t(5)<<32) | one.Flags.Value | (FAILED(expected) ? 0u : 0x80000000u)));
      assert(event.data == (FAILED(expected) ? (uint64_t(one.SrcResources)<<32) | one.FlipInterval : uint64_t(34)<<32));
   };
   one.SrcResources = 2; check(D3DERR_NOTAVAILABLE); one.SrcResources = 1;
   one.Reserved = 1; check(E_INVALIDARG); one.Reserved = 0;
   one.DirtyRects = 1; check(E_INVALIDARG);
   RECT invalid{-1,0,1,1}; one.pDirtyRects = &invalid; check(E_INVALIDARG); one.DirtyRects = 0;
   one.phSrcResources = nullptr; check(E_INVALIDARG); one.phSrcResources = &surface;
   one.Flags.Value |= 0x80000000u; check(D3DERR_NOTAVAILABLE); one.Flags.Value &= 7;
   one.FlipInterval = 5; check(D3DERR_NOTAVAILABLE); one.FlipInterval = 1;
   one.DstSubResourceIndex = 1; check(E_INVALIDARG); one.DstSubResourceIndex = 0;
   check(D3DERR_NOTAVAILABLE); // missing callback
   dev.present = [](HANDLE,D3DDDICB_PRESENT *) { return S_OK; };
   check(D3DERR_NOTAVAILABLE); // missing displayable allocation
   dev.slot.state->stats.backpressureNs = 17;
   RuntimeResource owner{34}; src.storage.runtime = &owner; check(S_OK);
   assert(dev.slot.state->stats.backpressureNs == 0);
   D3DDDIARG_PRESENT classic{}; classic.hSrcResource=&src; classic.Flags.Flip=1; classic.FlipInterval=7;
   UINT before = event.count;
   assert(present(&dev,&classic) == D3DERR_NOTAVAILABLE && event.count == before+1);
   assert(event.key == ((uint64_t(5)<<32)|4) && event.hr == D3DERR_NOTAVAILABLE && event.data == ((uint64_t(UINT_MAX)<<32)|7));
   classic.FlipInterval=1;
   const UINT priorSamples = frameSamples;
   assert(!ticks && !timingCount);
   timing = true;
   dev.slot.state->submitted = 18;
   dev.slot.state->completedCache = 16;
   dev.slot.state->stats.backpressureNs = 29;
   assert(present(&dev,&classic) == S_OK && event.count == before+2 && event.key == ((uint64_t(5)<<32)|4));
   assert(frameSamples == priorSamples+1 && timingCount == 1 && ticks == 4);
   assert(dev.slot.state->stats.backpressureNs == 0);
   expectedPressure = 0;
   assert(event.hr == S_OK && event.data == uint64_t(34)<<32);

   // An uncalled runtime, a failed callback and a later pacing failure
   // must not all be reported as time spent in the callback.
   expectedPresent1 = true;
   expectedPacing = false;
   expectedResult = E_OUTOFMEMORY;
   expectedCallback = E_PENDING;
   expectedStamps = 0;
   ticks = 0;
   dev.slot.state->framePacer.ready = expectedResult;
   check(expectedResult);
   assert(timingCount == 2 && ticks == 0);
   dev.slot.state->framePacer.ready = S_OK;
   flushResult = expectedResult;
   expectedStamps = 3;
   check(expectedResult);
   assert(timingCount == 3 && ticks == 3);
   flushResult = S_OK;
   dev.present = [](HANDLE,D3DDDICB_PRESENT *) { return E_OUTOFMEMORY; };
   expectedStamps = 4;
   expectedCallback = expectedResult;
   ticks = 0;
   check(expectedResult);
   assert(timingCount == 4 && ticks == 4);

   // A nested DDI may lose the device although the callback succeeds.
   dev.slot.state->hRTDevice.handle = dev.slot.state;
   dev.present = [](HANDLE h,D3DDDICB_PRESENT *) {
      static_cast<Device *>(h)->lost = DXGI_ERROR_DEVICE_REMOVED;
      return S_OK;
   };
   expectedResult = DXGI_ERROR_DEVICE_REMOVED;
   expectedCallback = S_OK;
   ticks = 0;
   check(expectedResult);
   assert(timingCount == 5 && ticks == 4);
   dev.slot.state->lost = S_OK;
   expectedResult = E_OUTOFMEMORY;

   // Simulate the next submission during a reentrant PresentCb. Its counters
   // cannot replace those of the frame just submitted.
   dev.slot.state->stats.backpressureNs = expectedPressure = 31;
   callbackTicks = 100; // The last stamp is taken after the callback.
   dev.present = [](HANDLE h,D3DDDICB_PRESENT *) {
      auto *d = static_cast<Device *>(h);
      ticks += callbackTicks;
      ++d->submitted;
      ++d->completedCache;
      assert(d->stats.backpressureNs == 0);
      d->stats.backpressureNs += 999;
      return S_OK;
   };
   dev.slot.state->framePacer.paced = expectedResult;
   expectedCallback = S_OK;
   expectedPacing = true;
   ticks = 0;
   check(expectedResult);
   assert(timingCount == 6 && ticks == 104);
   dev.slot.state->framePacer.paced = S_OK;
   dev.slot.state->hRTDevice.handle = nullptr;
   dev.present = [](HANDLE,D3DDDICB_PRESENT *) { return S_OK; };
   // The next frame alone consumes the waits from inside the callback.
   assert(dev.slot.state->stats.backpressureNs == 999);
   expectedPressure = 999;
   ++expectedSeq;
   ++expectedDone;
   expectedResult = S_OK;
   callbackTicks = ticks = 0;
   check(S_OK);
   assert(timingCount == 7 && ticks == 4 && dev.slot.state->stats.backpressureNs == 0);
   timing = false;
   src.storage.runtime=nullptr;
}

// Handles the runtime could only pass by mistake: none of them is one of
// this device's registered surfaces, and none may be read through.
struct NotOurs {
   LegacyDevice other{};
   Surface foreign{}, unlisted{};
   HANDLE destroyed{}, interior{};
   NotOurs(LegacyDevice &dev, Surface &registered, RuntimeResource *runtime) {
      foreign.owner = &other; other.surfaces = &foreign; other.surfaceIndex.insert(&foreign);
      unlisted.owner = &dev;                       // never registered, e.g. creation failed first
      foreign.storage.runtime = unlisted.storage.runtime = runtime;
      auto *gone = new Surface{};                  // registered once, then destroyed: ASan reports any read
      gone->owner = &dev; gone->storage.runtime = runtime;
      const uintptr_t address = reinterpret_cast<uintptr_t>(gone);
      delete gone;
      destroyed = reinterpret_cast<HANDLE>(address);
      interior = reinterpret_cast<BYTE *>(&registered) + sizeof(void *);
   }
   std::array<HANDLE,4> all() { return {destroyed, &foreign, &unlisted, interior}; }
};

static void test_present_handles(LegacyDevice &dev, Surface &src, Surface &dst) {
   RuntimeResource owner{34};
   src.storage.runtime = dst.storage.runtime = &owner;
   static UINT presented, choresBefore; presented = 0;
   dev.present = [](HANDLE,D3DDDICB_PRESENT *) { ++presented; choresBefore = chores; return S_OK; };
   NotOurs bad(dev, src, &owner);
   D3DDDIARG_PRESENT classic{}; classic.Flags.Flip = 1; classic.FlipInterval = 1;
   classic.hSrcResource = &src; classic.hDstResource = &dst;
   assert(present(&dev,&classic) == S_OK && presented == 1 && event.data == ((uint64_t(34)<<32)|34));
   classic.hDstResource = &src;
   assert(present(&dev,&classic) == E_INVALIDARG && presented == 1);
   const RECT whole{0,0,1280,720};
   for (HANDLE handle : bad.all()) {
      const UINT traces = event.count;
      classic.hSrcResource = handle; classic.hDstResource = nullptr;
      assert(present(&dev,&classic) == D3DERR_INVALIDCALL && event.hr == D3DERR_INVALIDCALL);
      classic.hSrcResource = &src; classic.hDstResource = handle;
      assert(present(&dev,&classic) == D3DERR_INVALIDCALL);
      classic.hSrcResource = classic.hDstResource = handle;          // unchanged: same handle twice
      assert(present(&dev,&classic) == E_INVALIDARG);
      D3DDDIARG_PRESENTSURFACE surface{handle,0};
      D3DDDIARG_PRESENT1 one{}; one.phSrcResources = &surface; one.SrcResources = 1; one.Flags.Flip = 1; one.FlipInterval = 1;
      assert(present1(&dev,&one) == D3DERR_INVALIDCALL);
      one.DirtyRects = 1; one.pDirtyRects = &whole;               // the bound is read from the source
      assert(present1(&dev,&one) == E_INVALIDARG);
      one.hDstResource = handle; surface.hResource = &src;
      assert(present1(&dev,&one) == D3DERR_INVALIDCALL);
      assert(event.count == traces+6 && presented == 1);
   }
   // Registered surfaces still present, with and without dirty rectangles.
   D3DDDIARG_PRESENTSURFACE surface{&src,0};
   D3DDDIARG_PRESENT1 one{}; one.phSrcResources = &surface; one.SrcResources = 1; one.Flags.Flip = 1; one.FlipInterval = 1;
   one.DirtyRects = 1; one.pDirtyRects = &whole;
   const UINT earlier = chores;
   assert(one.Flags.Value == 4 && present1(&dev,&one) == S_OK && presented == 2);
   assert(choresBefore == earlier+1 && chores == choresBefore); // The frame which is shown has them.
   const RECT outside{0,0,1281,720}; one.pDirtyRects = &outside;
   assert(present1(&dev,&one) == E_INVALIDARG && presented == 2 && chores == choresBefore);
   src.storage.runtime = dst.storage.runtime = nullptr; dev.present = nullptr;
}

// What PresentCb does below. The runtime can call back into this device's
// DDIs on the same thread before PresentCb returns.
static struct {
   LegacyDevice *dev;
   UINT calls, source, target;   // callbacks so far; the allocations each must name
   UINT flushed, waited;         // flushes and pacing waits already done when it ran
   HRESULT result, nested;       // PresentCb's result; loss latched by a DDI nested in it
   Surface *destroys;            // destination freed by a nested DestroyResource
} script;

static HRESULT scripted_present(HANDLE runtime, D3DDDICB_PRESENT *cb) {
   LegacyDevice &dev = *script.dev;
   Device *device = dev.slot.state;
   assert(runtime == device->hRTDevice.handle && cb->hContext == device->hContext);
   assert(cb->hSrcAllocation == script.source && cb->hDstAllocation == script.target);
   ++script.calls; script.flushed = flushes; script.waited = device->framePacer.waits;
   if (Surface *gone = script.destroys) {                    // as destroy_resource
      dev.surfaceIndex.erase(gone);
      Surface **link = &dev.surfaces;
      while (*link != gone) link = &(*link)->next;
      *link = gone->next;
      delete gone; script.destroys = nullptr;
   }
   if (FAILED(script.nested)) device->lost = script.nested; // as the failing nested DDI latches it
   return script.result;
}

// Windowed x86 Present1 as retained from the device: one thread, Blt to the
// runtime-selected destination, and two back buffers presented in turn, each
// through its own allocation.
static void test_present_rotation(LegacyDevice &dev, Surface &first, Surface &second) {
   Device *const device = dev.slot.state;
   auto &pacer = device->framePacer;
   RuntimeResource owners[2]{{0x40000cc0}, {0x40000dc0}}, targetOwner{0x40000ec0};
   Surface *const chain[2]{&first, &second};
   first.storage.runtime = &owners[0]; second.storage.runtime = &owners[1];
   device->hRTDevice.handle = owners;
   script = {}; script.dev = &dev; dev.present = scripted_present;
   D3DDDIARG_PRESENTSURFACE surface{};
   D3DDDIARG_PRESENT1 one{}; one.phSrcResources = &surface; one.SrcResources = 1; one.Flags.Blt = 1;
   using Steps = std::array<UINT,4>;           // flush, PresentCb, pacing wait, frame sample
   const Steps presented{{1,1,1,1}}, failed{{1,1,0,1}}, refused{{0,0,0,0}};
   const auto steps = [&] { return Steps{{flushes, script.calls, pacer.waits, frameSamples}}; };
   // One Present1 of a back buffer: its result, its single trace record and
   // how far it went. PresentCb follows that present's flush and precedes its
   // pacing wait.
   const auto run = [&](UINT buffer, HRESULT expected, const Steps &reached) {
      const Steps before = steps(); const UINT traces = event.count;
      surface.hResource = chain[buffer]; script.source = owners[buffer].allocation;
      assert(present1(&dev,&one) == expected && event.count == traces+1 && event.hr == expected);
      const Steps after = steps();
      for (UINT i = 0; i < 4; ++i) assert(after[i] == before[i]+reached[i]);
      if (reached[1]) assert(script.flushed == before[0]+1 && script.waited == before[2]);
      if (reached[3]) assert(frameResult == expected);
      if (SUCCEEDED(expected)) assert(event.key == ((uint64_t(5)<<32)|0x80000001u) &&
                                      event.data == ((uint64_t(script.source)<<32)|script.target));
      else assert(event.key == ((uint64_t(5)<<32)|1) && event.data == uint64_t(1)<<32);
   };
   // Success: the buffers keep alternating and each names its own allocation.
   // A status from PresentCb is the result as well.
   for (UINT frame = 0; frame < 4; ++frame) run(frame & 1, S_OK, presented);
   script.result = S_PRESENT_OCCLUDED; run(0, S_PRESENT_OCCLUDED, presented);
   // Failure: PresentCb's error is returned as it is, without a pacing wait.
   // One that is not a removal leaves the device usable for the next buffer.
   script.result = E_OUTOFMEMORY; run(1, E_OUTOFMEMORY, failed);
   script.result = S_OK; assert(SUCCEEDED(device->lost)); run(0, S_OK, presented);
   // A removal reported by PresentCb is latched: the next buffer is refused
   // before any flush or callback.
   script.result = D3DDDIERR_DEVICEREMOVED; run(1, D3DDDIERR_DEVICEREMOVED, failed);
   script.result = S_OK; assert(device->lost == D3DDDIERR_DEVICEREMOVED); run(0, D3DDDIERR_DEVICEREMOVED, refused);
   device->lost = S_OK;
   // So are codes of the API in its place, but only by this call: the later
   // ones use that which the DDI has for it.
   for (HRESULT status : {DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_RESET}) {
      script.result = status; run(1, status, failed);
      script.result = S_OK; assert(device->lost == D3DDDIERR_DEVICEREMOVED); run(0, D3DDDIERR_DEVICEREMOVED, refused);
      device->lost = S_OK;
   }
   // Device reset: a DDI nested in PresentCb loses the device and PresentCb
   // still succeeds. That frame is not reported as presented, nothing waits
   // for pacing, and neither buffer reaches flush or callback afterwards.
   for (HRESULT status : {S_OK, S_PRESENT_OCCLUDED}) {
      run(0, S_OK, presented);
      script.result = status; script.nested = DXGI_ERROR_DEVICE_RESET; run(1, DXGI_ERROR_DEVICE_RESET, failed);
      script.result = script.nested = S_OK;
      run(0, DXGI_ERROR_DEVICE_RESET, refused); run(1, DXGI_ERROR_DEVICE_RESET, refused);
      device->lost = S_OK;
   }
   // PresentCb's own failure is not replaced by that loss, which stays latched.
   script.result = E_OUTOFMEMORY; script.nested = DXGI_ERROR_DEVICE_REMOVED; run(0, E_OUTOFMEMORY, failed);
   script.result = script.nested = S_OK; run(1, DXGI_ERROR_DEVICE_REMOVED, refused);
   device->lost = S_OK;
   // A failed flush or pacing setup never reaches PresentCb.
   flushResult = DXGI_ERROR_DEVICE_REMOVED; run(0, DXGI_ERROR_DEVICE_REMOVED, Steps{{1,0,0,1}}); flushResult = S_OK;
   pacer.ready = E_INVALIDARG; run(1, E_INVALIDARG, Steps{{0,0,0,1}}); pacer.ready = S_OK;
   // An explicit destination. Its shadow copy is stale exactly when PresentCb
   // accepted the present, whatever the DDI then returns.
   auto *target = new Surface{};                            // as register_surface
   target->owner = &dev; target->format = DXGI_FORMAT_B8G8R8A8_UNORM; target->storage.runtime = &targetOwner;
   target->next = dev.surfaces; dev.surfaces = target; dev.surfaceIndex.insert(target);
   const uintptr_t address = reinterpret_cast<uintptr_t>(target);
   one.hDstResource = reinterpret_cast<HANDLE>(address); script.target = targetOwner.allocation;
   const auto shadow = [&](HRESULT expected, const Steps &reached, bool stale) {
      target->shadowCurrent = true; run(0, expected, reached); assert(target->shadowCurrent == !stale);
   };
   script.result = E_OUTOFMEMORY; shadow(E_OUTOFMEMORY, failed, false);
   script.result = S_OK; shadow(S_OK, presented, true);
   pacer.paced = E_FAIL; shadow(E_FAIL, presented, true); pacer.paced = S_OK;
   script.nested = DXGI_ERROR_DEVICE_RESET; shadow(DXGI_ERROR_DEVICE_RESET, failed, true);
   script.nested = S_OK; device->lost = S_OK;
   // A nested DestroyResource frees the destination before PresentCb returns.
   // ASan reports any access through the pointer resolved before the callback.
   script.destroys = target; run(1, S_OK, presented);
   assert(!script.destroys && !find_surface(&dev, reinterpret_cast<HANDLE>(address)));
   first.storage.runtime = second.storage.runtime = nullptr; dev.present = nullptr;
   device->hRTDevice.handle = nullptr;
}

static void test_buffer_handles(LegacyDevice &dev, Surface &texture) {
   BYTE from[16], to[16];
   for (UINT i = 0; i < 16; ++i) { from[i] = BYTE(0x10+i); to[i] = 0xee; }
   Surface source{}, target{};
   Surface *const listed = dev.surfaces;
   for (auto *buffer : {&source, &target}) {          // as register_surface
      buffer->owner = &dev; buffer->width = 16; buffer->next = dev.surfaces; dev.surfaces = buffer; dev.surfaceIndex.insert(buffer);
   }
   source.bytes = from; target.bytes = to;
   D3DDDIARG_BUFFERBLT1 args{}; args.hSrcResource = &source; args.hDstResource = &target;
   args.Offset = 4; args.SrcRange = {2,8};
   assert(buffer_blt(&dev,&args) == S_OK && !std::memcmp(to+4,from+2,8) && to[3] == 0xee && to[12] == 0xee);
   assert(target.bufferUpload.calls == 1 && target.bufferUpload.offset == 4 && target.bufferUpload.size == 8);
   args.SrcRange = {10,8}; assert(buffer_blt(&dev,&args) == E_INVALIDARG);
   args.SrcRange = {2,8}; args.Offset = 9; assert(buffer_blt(&dev,&args) == E_INVALIDARG); args.Offset = 4;
   source.locked = true; assert(buffer_blt(&dev,&args) == D3DERR_INVALIDCALL); source.locked = false;
   args.hSrcResource = &texture; assert(buffer_blt(&dev,&args) == D3DERR_INVALIDCALL);
   args.hSrcResource = nullptr; assert(buffer_blt(&dev,&args) == E_INVALIDARG);
   NotOurs bad(dev, source, nullptr);
   bad.foreign.width = bad.unlisted.width = 16; bad.foreign.bytes = bad.unlisted.bytes = from;
   for (HANDLE handle : bad.all()) {
      args.hSrcResource = handle; args.hDstResource = &target;
      assert(buffer_blt(&dev,&args) == D3DERR_INVALIDCALL);
      args.hSrcResource = &source; args.hDstResource = handle;
      assert(buffer_blt(&dev,&args) == D3DERR_INVALIDCALL);
   }
   assert(target.bufferUpload.calls == 1 && source.bufferUpload.calls == 0 &&
          bad.foreign.bufferUpload.calls == 0 && bad.unlisted.bufferUpload.calls == 0);
   args.hSrcResource = &source; args.hDstResource = &target; args.SrcRange = {0,16}; args.Offset = 0;
   assert(buffer_blt(&dev,&args) == S_OK && !std::memcmp(to,from,16) && target.bufferUpload.calls == 2);
   // Without GPU storage there was nothing to follow but the content.
   assert(target.bufferUpload.contentVersion == 2 && !target.bufferUpload.ready && target.bufferUpload.lacks(0,16).empty());
   // With it, the next draw has to upload exactly these bytes, but not over
   // those which a submission still reads: the last one that uses the
   // destination counts, not that of the source.
   Device &device = *dev.slot.state;
   target.bufferUpload.created(16);
   assert(target.bufferUpload.settled());
   target.use.sliceLastUse = 5; source.use.sliceLastUse = 9; device.completed = 4;
   args.SrcRange = {2,8}; args.Offset = 4;
   assert(buffer_blt(&dev,&args) == S_OK && !std::memcmp(to+4,from+2,8) && target.bufferUpload.contentVersion == 3);
   const auto lack = target.bufferUpload.lacks(0,16);
   assert(lack.first == 4 && lack.end == 12 && !lack.gaps && target.bufferUpload.busy(lack));
   assert(!target.bufferUpload.release(BufferUses{&target}) && target.bufferUpload.busy(lack));
   device.completed = 5;
   assert(target.bufferUpload.release(BufferUses{&target}) && !target.bufferUpload.busy(lack));
   target.bufferUpload.uploaded(lack);
   assert(target.bufferUpload.lacks(0,16).empty());
   // What a draw reads after that is in use again when the next copy comes. An
   // empty or refused copy changes nothing.
   target.bufferUpload.read(0,8); target.use.sliceLastUse = 6;
   args.SrcRange = {2,0}; assert(buffer_blt(&dev,&args) == S_OK);
   args.SrcRange = {10,8}; assert(buffer_blt(&dev,&args) == E_INVALIDARG);
   target.locked = true; args.SrcRange = {2,8}; assert(buffer_blt(&dev,&args) == D3DERR_INVALIDCALL); target.locked = false;
   assert(target.bufferUpload.contentVersion == 3 && target.bufferUpload.calls == 3 && target.bufferUpload.lacks(0,16).empty());
   assert(buffer_blt(&dev,&args) == S_OK && target.bufferUpload.contentVersion == 4);
   assert(target.bufferUpload.busy(target.bufferUpload.lacks(0,8)) && !target.bufferUpload.busy(target.bufferUpload.lacks(8,16)));
   assert(!source.bufferUpload.contentVersion && !source.bufferUpload.calls);
   device.completed = 0;
   for (auto *buffer : {&source, &target}) dev.surfaceIndex.erase(buffer);     // as destroy_resource
   dev.surfaces = listed;
}

static VkImageUsageFlags image_usage(const Surface *res) {
   VkImageCreateInfo ici{};
#include "image_usage.inc"
   return ici.usage;
}

int main() {
   Device graphics{}; LegacyDevice dev{}; dev.slot.state=&graphics;
   Surface x{}, a{};
   x.owner = a.owner = &dev; dev.surfaces = &x; x.next = &a;
   dev.surfaceIndex.insert(&a); dev.surfaceIndex.insert(&x); // as register_surface
   x.format = DXGI_FORMAT_B8G8R8X8_UNORM; a.format = DXGI_FORMAT_B8G8R8A8_UNORM;
   x.bind = D3D10_DDI_BIND_RENDER_TARGET;
   a.bind = x.bind | D3D10_DDI_BIND_PRESENT | D3D10_DDI_BIND_SHADER_RESOURCE;
   const auto usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   assert(image_usage(&x) == usage && image_usage(&a) == usage);
   x.bind |= D3D10_DDI_BIND_PRESENT;
   assert(image_usage(&x) == usage);
   dev.graphics.pfnResourceCopyRegion = [](void *,Surface *,UINT,UINT,UINT,UINT,Surface *,UINT,const D3D10_DDI_BOX *) { ++copies; };
   D3DDDIARG_BLT args{};
   args.hSrcResource = &x; args.hDstResource = &a;
   args.SrcRect = from = args.DstRect = to = x.bounds(0);
   const auto run = [&](HRESULT expected, UINT calls) {
      const UINT before = draws, traces = event.count;
      auto *src = static_cast<Surface *>(args.hSrcResource);
      auto *dst = static_cast<Surface *>(args.hDstResource);
      dst->shadowCurrent = true;
      assert(blt(&dev,&args) == expected && draws == before+calls && dst->shadowCurrent == FAILED(expected));
      if (FAILED(expected) || src->format != dst->format) {
         assert(event.count == traces+1 && event.hr == expected);
         assert(event.key == ((uint64_t(11)<<32)|args.Flags.Value) && event.data == ((src->format<<16)|dst->format));
      } else assert(event.count == traces);
   };
   run(S_OK,1);
   args.Flags.Point = 1; args.SrcRect = from = {1,2,6,8}; args.DstRect = to = {31,42,36,48};
   drawResult = E_OUTOFMEMORY; run(E_OUTOFMEMORY,1);
   drawResult = DXGI_ERROR_INVALID_CALL; run(D3DERR_INVALIDCALL,1);
   drawResult = DXGI_ERROR_UNSUPPORTED; run(D3DERR_NOTAVAILABLE,1);
   drawResult = DXGI_ERROR_DEVICE_REMOVED; run(D3DDDIERR_DEVICEREMOVED,1);
   drawResult = S_OK; run(S_OK,1);
   args.hSrcResource = &a; args.hDstResource = &x; run(S_OK,1);
   args.hSrcResource = &x; args.hDstResource = &a;
   for (auto *r : {&x,&a}) {
      r->samples = 4; run(D3DERR_NOTAVAILABLE,0); r->samples = 1;
      r->system = true; run(D3DERR_NOTAVAILABLE,0); r->system = false;
      r->volume = true; run(D3DERR_NOTAVAILABLE,0); r->volume = false;
      r->depthTarget = true; run(D3DERR_NOTAVAILABLE,0); r->depthTarget = false;
      r->target = false; run(D3DERR_NOTAVAILABLE,0); r->target = true;
      r->locked = true; run(E_INVALIDARG,0); r->locked = false;
   }
   x.format = 85; run(D3DERR_NOTAVAILABLE,0); x.format = DXGI_FORMAT_B8G8R8X8_UNORM;
   ++args.DstRect.right; run(D3DERR_NOTAVAILABLE,0); --args.DstRect.right;
   args.Flags.Linear = 1; run(D3DERR_NOTAVAILABLE,0); args.Flags.Linear = 0;
   args.SrcSubResourceIndex = 1; run(E_INVALIDARG,0); args.SrcSubResourceIndex = 0;
   args.SrcRect.left = -1; run(E_INVALIDARG,0); args.SrcRect = from;
   assert(!copies);
   x.format = a.format; run(S_OK,0); assert(copies == 1);
   args.hSrcResource = &dev; UINT before = event.count;
   assert(blt(&dev,&args) == E_INVALIDARG && event.count == before+1 && event.data == a.format);
   test_present(dev,x);
   test_present_handles(dev,x,a);
   test_present_rotation(dev,x,a);
   test_buffer_handles(dev,x);
   std::puts("PASS: legacy9 op5 Present/Present1 entries and early errors, op11 format/flags/HRESULT, same-format success silent");
   std::puts("PASS: legacy9 Present/Present1/BufferBlt read only this device's registered surfaces: destroyed, foreign, unlisted and interior handles are refused untouched");
   std::puts("PASS: legacy9 BufferBlt tells the production upload state which bytes the storage lacks and which submission still reads them");
   std::puts("PASS: legacy9 windowed Present1 Blt rotating two back-buffer allocations: PresentCb status/failure/removal, device loss and destination destroy by a nested DDI, flush/pacing order, accepted-destination shadow and refused later presents");
   std::puts("PASS: production pfnBlt/copy_color and VkImage usage, full/offset/reverse, failed draw/retry, unchanged same-format copy and rejected controls");
}
