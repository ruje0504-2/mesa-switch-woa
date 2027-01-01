/* SPDX-License-Identifier: MIT
 * Submissions which tgd3d makes by itself: what the runtime gets and in which
 * order, when NVK has to do something first, how they get along with those of
 * NVK's queue, what is left when a call fails, and when one of them is over.
 * No real device, GPU or display is accessed.
 */
#include "tgd3d.h"
#include "gm20b/copies.h"
#include "gm20b/native.h"
#include "nouveau/vulkan/nvkmd/windows/submit_abi.h"
#include "vulkan/util/vk_internal_exts.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

void submit_contracts();

#ifdef TGD3D_CPU_SYNC_CONTROL
void submit_contracts() { } /* That build has no fences of the runtime's. */
#else
int program_fail_new_after(int count); /* contracts.cpp */
namespace {
template<typename T> T h(uintptr_t v) { return (T)v; }
using Words = std::vector<uint32_t>;
Words operator+(Words a, const Words &b) { a.insert(a.end(), b.begin(), b.end()); return a; }

/* The context of the runtime's, which also presents, and that of the queue.
 * The first one may also have to do for both. */
enum Context { RUNTIME, QUEUE };
bool one;
Context working() { return one ? RUNTIME : QUEUE; }
enum Fence { RENDER, INGRESS, PAGING };
constexpr uintptr_t DEVICE = 0x1000, CONTEXT = 0x2000, FENCE = 0x21, SEMAPHORE = 0x31;
constexpr uint64_t ADDRESS = UINT64_C(0x3f0010000);
const Words BEGIN = {gm20b::DROP_HEADERS[0], gm20b::DROP_HEADERS[1], gm20b::DROP_HEADERS[2], gm20b::DROP_CONSTANTS};
const Words COPIED(std::begin(gm20b::COPIES_DONE), std::end(gm20b::COPIES_DONE));
const Words END = {gm20b::WAIT_FOR_WRITES, gm20b::WAIT_FOR_ENGINES};

struct Step { char what; Fence fence; uint64_t value; }; /* (w)ait, (s)ignal or e(x)ecute */
struct Part { Words words; std::vector<uint32_t> written; };

struct State {
   /* A letter for each call, small ones for the context of the runtime: it
    * (i)ndicates that the queue may begin, NVK (P)repares, the queue (W)aits
    * for the start, takes (C)ommands and (S)ignals the end, for which the
    * context of the runtime has to (g)ate. Also submissions by (N)VK, and when
    * the CPU goes to sleep (Z). With one context for all of that there is
    * nothing to indicate, to wait for or to gate. The context of the runtime
    * may also wait for (m)emory, or if it cannot the CPU does (z). */
   std::string calls;
   Device *dev = nullptr;
   char failing = 0;
   unsigned after = 0;      /* so many which do not fail */
   HRESULT failure = E_FAIL;
   bool nvk = false;        /* may be called for anything but prepare() */
   uint64_t work = 1;       /* what it counts */
   std::vector<Part> parts; /* of the commands */
   Words appended;          /* to a command buffer of NVK's */
   UINT sequence = 0;
   void *token = nullptr;
   unsigned contexts = 0, fences = 0, errors = 0, resets = 0;
   HRESULT error = S_OK;
   uint32_t lastWord = 0x100000;

   alignas(8) uint64_t value[3] = {}; /* of the fences, the last one that of the paging queue */
   std::vector<Step> steps[2];        /* which each context has to do in order */
   size_t at[2] = {};

   bool fails(char call)
   {
      calls += call;
      return call == failing && !after--;
   }
   std::string take() { return std::exchange(calls, {}); }

   /* The GPU works as far as it gets, or until the render fence is there. */
   void work_until(uint64_t target = UINT64_MAX)
   {
      for (bool moved = true; moved;) {
         moved = false;
         for (const Context c : {RUNTIME, QUEUE})
            for (; at[c] < steps[c].size(); ++at[c], moved = true) {
               if (value[RENDER] >= target) return;
               const Step &step = steps[c][at[c]];
               if (step.what == 'w' && value[step.fence] < step.value) break;
               if (step.what == 's') {
                  CHECK(value[step.fence] + 1 == step.value); /* each once, and in order */
                  value[step.fence] = step.value;
               }
            }
      }
   }
   /* Nothing waits for something which never comes. */
   bool ends()
   {
      work_until();
      return at[RUNTIME] == steps[RUNTIME].size() && at[QUEUE] == steps[QUEUE].size();
   }
} s;

std::string expected(std::string calls)
{
   if (one) calls.erase(std::remove_if(calls.begin(), calls.end(), [](char c) { return c == 'i' || c == 'W' || c == 'g'; }), calls.end());
   return calls;
}

Context context_at(HANDLE handle)
{
   CHECK(handle == h<HANDLE>(CONTEXT + RUNTIME) || handle == h<HANDLE>(CONTEXT + QUEUE));
   return Context((uintptr_t)handle - CONTEXT);
}
HRESULT sync(Context context, char what, UINT count, const D3DKMT_HANDLE *handles, const UINT64 *values)
{
   CHECK(count == 1);
   const Fence fence = Fence(handles[0] - FENCE);
   if (fence == PAGING) {
      CHECK(context == RUNTIME && what == 'w' && s.value[PAGING] < values[0]);
      if (s.fails('m')) return s.failure;
      s.steps[context].push_back({what, fence, values[0]});
      return S_OK;
   }
   /* Each of the four has one direction. */
   CHECK(one ? context == RUNTIME && what == 's' && fence == RENDER :
               fence == ((context == RUNTIME) == (what == 's') ? INGRESS : RENDER));
   if (s.fails(context == working() ? what == 's' ? 'S' : 'W' : what == 's' ? 'i' : 'g')) return s.failure;
   s.steps[context].push_back({what, fence, values[0]});
   return S_OK;
}

void callbacks(D3DDDI_DEVICECALLBACKS &cb)
{
   cb.pfnCreateContextVirtualCb = [](HANDLE d, D3DDDICB_CREATECONTEXTVIRTUAL *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(DEVICE) && !one); a->hContext = h<HANDLE>(CONTEXT + QUEUE); ++s.contexts; return S_OK;
   };
   cb.pfnDestroyContextCb = [](HANDLE, const D3DDDICB_DESTROYCONTEXT *a) APIENTRY -> HRESULT {
      CHECK(context_at(a->hContext) == working() && s.contexts--); return S_OK;
   };
   cb.pfnCreateSynchronizationObject2Cb = [](HANDLE, D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *a) APIENTRY -> HRESULT {
      CHECK(s.fences < 2); s.value[s.fences] = a->Info.MonitoredFence.InitialFenceValue;
      a->Info.MonitoredFence.FenceValueCPUVirtualAddress = &s.value[s.fences];
      a->hSyncObject = D3DKMT_HANDLE(FENCE + s.fences++); return S_OK;
   };
   cb.pfnDestroySynchronizationObjectCb = [](HANDLE, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *) APIENTRY -> HRESULT {
      CHECK(s.fences--); return S_OK;
   };
   cb.pfnSignalSynchronizationObjectFromGpuCb = [](HANDLE d, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(DEVICE));
      return sync(context_at(a->hContext), 's', a->ObjectCount, a->ObjectHandleArray, a->MonitoredFenceValueArray);
   };
   cb.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE d, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(DEVICE));
      return sync(context_at(a->hContext), 'w', a->ObjectCount, a->ObjectHandleArray, a->MonitoredFenceValueArray);
   };
   cb.pfnSignalSynchronizationObjectFromCpuCb = [](HANDLE, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU *) APIENTRY -> HRESULT {
      CHECK(!"the CPU never says that the GPU is done"); return E_FAIL;
   };
   cb.pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *a) APIENTRY -> HRESULT {
      if (a->ObjectCount == 1 && a->ObjectHandleArray[0] == FENCE + PAGING && !a->hAsyncEvent) {
         if (s.fails('z')) return s.failure;
         s.value[PAGING] = std::max(s.value[PAGING], a->FenceValueArray[0]); return S_OK;
      }
      CHECK(a->ObjectCount == 1 && a->ObjectHandleArray[0] == FENCE + RENDER && a->hAsyncEvent);
      if (s.fails('Z')) return s.failure;
      s.work_until(a->FenceValueArray[0]);
      CHECK(s.value[RENDER] >= a->FenceValueArray[0] && SetEvent(a->hAsyncEvent)); return S_OK;
   };
   cb.pfnSubmitCommandCb = [](HANDLE d, const D3DDDICB_SUBMITCOMMAND *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(DEVICE) && a->Commands == ADDRESS && !a->Flags.Value && !a->Reserved);
      CHECK(a->BroadcastContextCount == 1 && context_at(a->BroadcastContext[0]) == working() && a->RenderCBSequence == ++s.sequence);
      tg_gpu_submit_request request;
      CHECK(a->PrivateDriverDataSize > sizeof(request));
      std::memcpy(&request, a->pPrivateDriverData, sizeof(request));
      CHECK(request.version == TG_GPU_SUBMIT_ABI && !request.reserved && request.size == a->PrivateDriverDataSize);
      CHECK(request.command_bytes == a->CommandLength && request.size == sizeof(request) + request.command_bytes);
      CHECK(!(a->CommandLength & 3) && a->CommandLength <= TG_GPU_SUBMIT_MAX_BYTES && a->NumPrimaries <= D3DDDI_MAX_WRITTEN_PRIMARIES);
      if (s.fails('C')) return s.failure;
      Part part = {Words(a->CommandLength / 4), {a->WrittenPrimaries, a->WrittenPrimaries + a->NumPrimaries}};
      std::memcpy(part.words.data(), static_cast<const BYTE *>(a->pPrivateDriverData) + sizeof(request), a->CommandLength);
      s.parts.push_back(std::move(part));
      s.steps[working()].push_back({'x', RENDER, 0});
      return S_OK;
   };
}

template<typename T> struct Stub;
template<typename R, typename... A> struct Stub<R(VKAPI_PTR *)(A...)> {
   static R VKAPI_CALL call(A...) { CHECK(s.nvk); if constexpr (!std::is_void_v<R>) return R{}; }
};

void vulkan(VkDeviceApi &vk)
{
#define X(n) vk.n = Stub<PFN_vk##n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out) VKAPI_CALL {
      CHECK(s.nvk); *out = h<VkCommandBuffer>(0x100); return VK_SUCCESS;
   };
   vk.ResetCommandBuffer = [](VkCommandBuffer, VkCommandBufferResetFlags) VKAPI_CALL { CHECK(s.nvk); ++s.resets; return VK_SUCCESS; };
   vk.QueueSubmit2 = [](VkQueue queue, uint32_t count, const VkSubmitInfo2 *a, VkFence fence) VKAPI_CALL -> VkResult {
      CHECK(s.nvk && queue == h<VkQueue>(2) && count == 1 && !fence && a->commandBufferInfoCount == 1);
      CHECK(!one || !a->waitSemaphoreInfoCount);
      if (s.fails('N')) return VK_ERROR_DEVICE_LOST;
      const auto add = [](char what, uint32_t n, const VkSemaphoreSubmitInfo *info) {
         for (uint32_t i = 0; i < n; ++i)
            s.steps[working()].push_back({what, Fence((uintptr_t)info[i].semaphore - SEMAPHORE), info[i].value});
      };
      add('w', a->waitSemaphoreInfoCount, a->pWaitSemaphoreInfos);
      s.steps[working()].push_back({'x', RENDER, 0});
      add('s', a->signalSemaphoreInfoCount, a->pSignalSemaphoreInfos);
      return VK_SUCCESS;
   };
   vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore semaphore, uint64_t *out) VKAPI_CALL {
      CHECK(s.nvk && semaphore == h<VkSemaphore>(SEMAPHORE + RENDER)); *out = s.value[RENDER]; return VK_SUCCESS;
   };
   auto &native = vk.Native;
   native.append = [](VkCommandBuffer, uint32_t *words, uint32_t count, uint32_t) VKAPI_CALL {
      CHECK(s.nvk); s.appended.insert(s.appended.end(), words, words + count);
   };
   native.take = [](VkCommandBuffer) VKAPI_CALL -> VkBool32 { CHECK(s.nvk); return false; };
   native.get_queue = [](VkQueue queue, nvk_tgd3d_native_queue *out) VKAPI_CALL -> VkBool32 {
      CHECK(s.nvk && queue == h<VkQueue>(2)); *out = {s.token, ADDRESS, &s.work}; return true;
   };
   native.prepare = [](VkQueue queue) VKAPI_CALL -> VkResult {
      CHECK(queue == h<VkQueue>(2)); return s.fails('P') ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
   };
}

struct Fixture {
   Adapter adapter;
   Device dev;

   explicit Fixture(void (*change)(Device &) = [](Device &) {})
   {
      s = {};
      s.dev = &dev;
      adapter.vk.caps.cbSlots = D3D_CB_SLOTS;
      dev.adapter = &adapter; dev.caps = &adapter.vk.caps; dev.nvk = true;
      dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
      dev.vkdev = h<VkDevice>(1); dev.queue = h<VkQueue>(2);
      dev.presentLatency = 2; // Whatever the environment says.
      dev.fence = h<VkSemaphore>(SEMAPHORE + RENDER);
      if (!one) dev.ingress = h<VkSemaphore>(SEMAPHORE + INGRESS);
      dev.hRTDevice.handle = h<HANDLE>(DEVICE); dev.hContext = h<HANDLE>(CONTEXT + RUNTIME);
      dev.shareContext = one;
      s.contexts = one; // That one will be the queue's, which destroys it.
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { ++s.errors; s.error = hr; };
      callbacks(dev.kt); vulkan(dev.vk);

      /* As device_create() and sync_create() do it. */
      CHECK(runtime_queue_prepare(&dev, &dev.runtimeTransport) == S_OK);
      const wsi_win32_runtime &runtime = dev.runtimeTransport;
      CHECK(runtime.create_context(runtime.context, WSI_WIN32_RUNTIME_3D | WSI_WIN32_RUNTIME_COMPUTE | WSI_WIN32_RUNTIME_COPY,
                                   &s.token) == VK_SUCCESS);
      CHECK(dev.oneContext == one && s.contexts == 1 && dev.hContext == h<HANDLE>(CONTEXT + RUNTIME));
      dev.runtimeQueueAccepted = true;
      for (int i = 0; i < 2 - one; ++i) CHECK(runtime.create_fence(runtime.context, 0, &dev.runtimeFenceOwners[i]) == VK_SUCCESS);
      dev.runtimeFence = dev.runtimeFenceOwners[RENDER].handle; dev.runtimeIngress = dev.runtimeFenceOwners[INGRESS].handle;
      dev.runtimeFenceValue = dev.runtimeFenceOwners[RENDER].value;
      dev.vk.Binding.owner = dev.vk.Native.owner = dev.vkdev;
      dev.vk.Binding.get_sampler_handle = [](VkSampler) VKAPI_CALL { return 1u << 20; };
      dev.vk.NativeCommands = dev.vk.NativeSubmit = true;
      change(dev);
      s.nvk = true; CHECK(device_layouts_create(&dev) == S_OK); s.nvk = false;
      CHECK(s.calls.empty());
   }
   ~Fixture()
   {
      s.nvk = true; cmd_destroy(&dev); device_layouts_destroy(&dev);
      const wsi_win32_runtime runtime = dev.runtimeTransport;
      for (auto &owner : dev.runtimeFenceOwners) runtime.release_fence(runtime.context, owner.token);
      CHECK(runtime.destroy_context(runtime.context, s.token) == VK_SUCCESS);
      CHECK(runtime_queue_finish(&dev) == S_OK && !s.contexts && !s.fences && !dev.oneContext && !dev.hContext == one);
   }
   Fixture(const Fixture &) = delete;

   /* So many words of which nobody else has any. */
   Words record(unsigned count = 1)
   {
      Words words;
      CHECK(cmd_mark(&dev));
      while (count--) { words.push_back(++s.lastWord); native_words(&dev, s.lastWord); }
      return words;
   }
   /* As many as there is room for in the next piece, or in this one if it is the first. */
   Words fill()
   {
      const Words words = record();
      return words + record(unsigned(dev.commands.end - dev.commands.next));
   }
   bool nvk_records()
   {
      s.nvk = true;
      return cmd_begin(&dev) != VK_NULL_HANDLE;
   }
   bool submits(const char *all)
   {
      const std::string calls = expected(all);
      const uint64_t before = dev.submitted;
      s.parts.clear();
      const HRESULT hr = flush(&dev, false);
      const uint64_t gated = one ? 0 : dev.submitted;
      if (hr != S_OK || s.calls != calls || dev.submitted != before + 1 || dev.gated != gated || dev.recording())
         std::fprintf(stderr, "%08x after %s instead of %s\n", unsigned(hr), s.calls.c_str(), calls.c_str());
      return s.take() == calls && hr == S_OK && dev.submitted == before + 1 && dev.gated == gated && !dev.recording() &&
             !dev.cmd && !dev.cmdHasWork && !dev.writtenCount && dev.sharedImages.empty() && !dev.stats.parts && !dev.stats.submission;
   }
};

/* Less of each piece is in use, so that there are more of them. */
struct Short {
   explicit Short(uint32_t words) { CommandMemory::length = words; }
   ~Short() { CommandMemory::length = CommandMemory::PIECE_WORDS; }
   Short(const Short &) = delete;
};

/* The runtime gets what has been written, and NVK is asked for something only
 * if there is anything to do. */
void order()
{
   Fixture f; Device &dev = f.dev;
   CHECK(dev.nativeQueue.context == s.token && dev.nativeQueue.address == ADDRESS && dev.nativeQueue.work == &s.work);
   CHECK(flush(&dev, false) == S_OK && s.take().empty() && !dev.submitted); // There is nothing.
   CHECK(open_recording(&dev) && flush(&dev, false) == S_OK && s.take().empty() && !dev.submitted && dev.recording()); // Nor here.

   Words words = f.record(5);
   CHECK(f.submits("iPWCSg") && s.parts.size() == 1 && s.parts[0].words == BEGIN + words + END && s.parts[0].written.empty());
   words = f.record(300); // All of that again with nothing from the last one.
   CHECK(f.submits("iWCSg") && s.parts.size() == 1 && s.parts[0].words == BEGIN + words + END);
   s.work += 2; f.record(); CHECK(f.submits("iPWCSg"));
   f.record(); CHECK(f.submits("iWCSg") && dev.submitted == 4);
   CHECK(flush(&dev, true) == S_OK && s.take().empty() && dev.gated == (one ? 0 : 4)); // The last one is for everybody.

   /* Something may come while NVK is at work, and is for the next time. */
   ++s.work; f.record();
   dev.vk.Native.prepare = [](VkQueue) VKAPI_CALL -> VkResult { s.calls += 'P'; s.work += s.work == 4; return VK_SUCCESS; };
   CHECK(f.submits("iPWCSg") && (f.record(), f.submits("iPWCSg")) && (f.record(), f.submits("iWCSg")));
   CHECK(s.ends() && s.value[RENDER] == 7 && s.value[INGRESS] == (one ? 0 : 7) && !s.errors);
}

/* A recording can have more words than a submission. None of these ends while
 * the copy engine is at work. */
void parts()
{
   {
      Fixture f; Device &dev = f.dev;
      const Short length(64);
      Words words;
      for (unsigned piece = 0; piece < 3; ++piece) words = words + f.fill();
      words = words + f.record(1);
      CHECK(f.submits("iPWCCCCSg") && s.parts.size() == 4);
      Words all;
      for (const Part &part : s.parts) { CHECK(part.words.size() <= 64); all = all + part.words; }
      CHECK(all == BEGIN + words + END);
      /* Whatever comes next begins in the first piece. */
      words = f.record(3);
      CHECK(f.submits("iWCSg") && s.parts[0].words == BEGIN + words + END);

      /* Each ends with the wait for that, and there is room for it. */
      for (const unsigned left : {0u, 1u, 3u, 4u, 5u, 6u, 7u}) {
         words = f.fill(); dev.commands.next -= left; words.resize(words.size() - left);
         dev.native.copying = true;
         const bool full = left < COPIED.size() + END.size();
         CHECK(f.submits(full ? "iWCCSg" : "iWCSg") && !dev.native.copying);
         CHECK(s.parts[0].words == BEGIN + words + COPIED + (full ? Words{} : END) && (!full || s.parts[1].words == END));
      }
      CHECK(s.ends());
   }
   {  /* As many as the kernel takes at a time. */
      Fixture f;
      Words words = f.fill(); f.dev.native.copying = true; words = words + COPIED;
      const Words next = f.record(2);
      CHECK(f.submits("iPWCCSg") && s.parts[0].words == BEGIN + words && s.parts[1].words == next + END);
      CHECK(s.parts[0].words.size() * sizeof(uint32_t) == TG_GPU_SUBMIT_MAX_BYTES);
   }
}

/* There is no room for the last words, and no memory for another piece. The
 * commands of this one are gone then, so nobody gets any of them. */
void no_room()
{
   for (const unsigned pieces : {1u, 3u}) for (const bool copying : {false, true}) for (const unsigned left : {0u, 1u, 3u, 5u}) {
      if (left >= (copying ? COPIED.size() : 0) + END.size()) continue;
      for (const bool memory : {true, false}) {
         Fixture f; Device &dev = f.dev;
         const Short length(64);
         f.record(); CHECK(f.submits("iPWCSg"));
         for (unsigned i = 0; i < pieces; ++i) f.fill();
         dev.commands.next -= left; dev.native.copying = copying;
         if (!memory) program_fail_new_after(0);
         const HRESULT hr = flush(&dev, false);
         program_fail_new_after(-1);
         const std::string calls = s.take();
         if (memory) { CHECK(hr == S_OK && dev.submitted == 2 && calls.size() == expected("iWCSg").size() + pieces && s.ends()); continue; }
         CHECK(FAILED(hr) && hr == dev.lost && calls.empty() && s.errors == 1 && s.error == D3DDDIERR_DEVICEREMOVED);
         CHECK(dev.submitted == 1 && dev.gated == !one && !dev.uncertainSubmit && s.ends() && s.value[RENDER] == 1);
         CHECK(FAILED(flush(&dev, false)) && FAILED(flush_present(&dev, nullptr)) && s.take().empty());
      }
   }
}

/* What the runtime can flip to is named with everything which writes it. */
void primaries()
{
   Fixture f; Device &dev = f.dev;
   ImageStorage images[20];
   std::vector<uint32_t> names;
   for (ImageStorage &image : images) {
      image.image = h<VkImage>(0x700 + uintptr_t(&image - images)); image.layoutReady = true;
      image.writtenAllocation = 0x60 + uint32_t(&image - images); names.push_back(image.writtenAllocation);
   }
   const Short length(64);
   f.record(); image_use(&dev, images[1], true); image_use(&dev, images[2], false);
   f.fill(); image_use(&dev, images[0], true); image_use(&dev, images[1], true); f.record();
   CHECK(f.submits("iPWCCSg"));
   for (const Part &part : s.parts) CHECK(part.written == (std::vector<uint32_t>{0x61, 0x60}));
   CHECK(images[0].lastUse == 1 && images[2].lastUse == 1);
   f.record(); CHECK(f.submits("iWCSg") && s.parts[0].written.empty());

   /* More than one submission can name are for more than one. */
   for (ImageStorage &image : images) {
      const ImageStorage *const next = &image;
      CHECK(prepare_image_writes(&dev, &next, 1)); f.record(); image_use(&dev, image, true);
   }
   CHECK(s.take() == expected("iWCSg") && s.parts.back().written == std::vector<uint32_t>(names.begin(), names.begin() + 16));
   CHECK(f.submits("iWCSg") && s.parts[0].written == std::vector<uint32_t>(names.begin() + 16, names.end()) && s.ends());
}

/* Both kinds of submissions are on one timeline, and each only has to care for
 * what it has made itself. */
void mixed()
{
   Fixture f; Device &dev = f.dev;
   const auto pool = h<VkDescriptorPool>(9);
   f.record(); dev.sharedImages.push_back(h<VkImage>(0x70)); // Nobody has to look at that again.
   CHECK(f.submits("iPWCSg"));

   const Words before = f.record(4);
   dev.framePools.push_back(pool);
   CHECK(f.nvk_records() && dev.cmd && s.appended == BEGIN + before); s.appended.clear();
   const Words behind = f.record(2);
   CHECK(f.submits("iNg") && s.appended == behind + END && s.parts.empty()); s.nvk = false;
   CHECK(dev.submittedCommands.size() == 1 && dev.submittedCommands.front().seq == 2 && dev.framePools.empty());

   /* What the draws of NVK's had from a pool is for its next submission. */
   dev.framePools.push_back(pool); f.record();
   CHECK(f.submits("iWCSg") && dev.framePools.size() == 1 && dev.submittedCommands.size() == 1);
   CHECK(f.nvk_records() && f.submits("iNg") && dev.framePools.empty() && dev.submittedCommands.size() == 2); s.nvk = false;
   f.record(); CHECK(f.submits("iWCSg"));

   /* Only those which had a command buffer give one back. */
   for (const auto &[done, resets] : {std::pair<uint64_t, unsigned>{1, 0}, {3, 1}, {5, 2}}) {
      s.work_until(done); CHECK(s.value[RENDER] == done);
      s.nvk = resets != 0; retire(&dev); s.nvk = false;
      CHECK(s.resets == resets && dev.submittedCommands.size() == 2 - resets && dev.completedCache == done);
   }
   CHECK(s.ends() && s.value[RENDER] == 5 && dev.freeCommands.size() == 2 && !s.errors);
}

/* Memory which the paging queue is not done with yet. Nothing that comes gets
 * ahead of it, whoever submits that, and not what the runtime does either. */
void paging()
{
   const auto change = [](Device &dev) {
      dev.pagingFence = FENCE + PAGING; dev.pagingFenceValue = &s.value[PAGING]; dev.pagingOnGpu = true;
   };
   {
      Fixture f(change); Device &dev = f.dev;
      f.record(); CHECK(f.submits("iPWCSg"));
      dev.pagingWanted = 3; f.record(); CHECK(f.submits("miWCSg") && !dev.pagingWanted);
      f.record(); CHECK(f.submits("iWCSg"));
      for (const uint64_t done : {0, 2}) { s.value[PAGING] = done; s.work_until(); CHECK(s.value[RENDER] == 1); }
      s.value[PAGING] = 3; CHECK(s.ends() && s.value[RENDER] == 3);
      dev.pagingWanted = 3; f.record(); CHECK(f.submits("iWCSg") && !dev.pagingWanted); // It is there.

      dev.pagingWanted = 5; CHECK(f.nvk_records() && f.submits("miNg") && !dev.pagingWanted); s.nvk = false;
      s.work_until(); CHECK(s.value[RENDER] == 4); s.value[PAGING] = 5; CHECK(s.ends() && s.value[RENDER] == 5);

      /* There is nothing to submit, but what comes in the same context could
       * be Present. That is not what the next submission has waited for. */
      s.nvk = true; // What it has submitted is over.
      dev.pagingWanted = 6; CHECK(flush_present(&dev, nullptr) == S_OK && s.take() == "m" && dev.submitted == 5 && !dev.pagingWanted);
      CHECK(!dev.stats.submission);
      CHECK(flush_present(&dev, nullptr) == S_OK && s.take().empty() && s.resets == 1 && !s.ends());
      s.nvk = false; s.value[PAGING] = 6; CHECK(s.ends());

      /* The CPU waits if the GPU cannot. */
      s.failing = 'm'; dev.pagingWanted = 8; f.record();
      CHECK(f.submits("mziWCSg") && s.value[PAGING] == 8 && s.ends() && !s.errors);
   }
   for (const bool work : {false, true}) for (const bool gone : {false, true}) for (const uint64_t wanted : {0, 1}) {
      if (!gone && !wanted) continue;
      Fixture f(change); Device &dev = f.dev;
      if (work) f.record();
      dev.pagingWanted = wanted;
      if (gone) s.value[PAGING] = UINT64_MAX;
      dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT { s.calls += 'm'; return E_FAIL; };
      s.failing = 'z';
      CHECK(flush(&dev, false) == D3DDDIERR_DEVICEREMOVED && s.take() == (gone ? "" : "mz") && s.errors == 1 && FAILED(dev.lost));
      CHECK(!dev.submitted && !dev.uncertainSubmit && s.ends());
   }
}

/* Nothing comes behind a call which fails, and nobody waits for it. */
void failures()
{
   struct Case { char call; unsigned after; const char *calls; bool uncertain; };
   for (const Case &c : {Case{'i', 0, "i", false}, {'P', 0, "iP", true}, {'W', 0, "iPW", true}, {'C', 0, "iPWC", true}, {'C', 1, "iPWCC", true},
                         {'S', 0, "iPWCCCS", true}, {'g', 0, "iPWCCCSg", false}})
      for (const HRESULT failure : {E_FAIL, E_OUTOFMEMORY, D3DDDIERR_DEVICEREMOVED, E_INVALIDARG}) {
         if (expected({c.call}).empty()) continue; // There is no such call.
         Fixture f; Device &dev = f.dev;
         const Short length(64);
         f.fill(); f.fill(); f.record();
         dev.framePools.push_back(h<VkDescriptorPool>(9));
         s.failing = c.call; s.after = c.after; s.failure = failure;
         const bool submitted = c.call == 'g';
         CHECK(flush(&dev, false) == D3DDDIERR_DEVICEREMOVED && s.take() == expected(c.calls));
         CHECK(s.errors == 1 && s.error == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && dev.uncertainSubmit == c.uncertain);
         CHECK(dev.submitted == submitted && !dev.gated && dev.framePools.size() == 1 && dev.submittedCommands.empty());
         CHECK(s.ends() && s.value[RENDER] == submitted);
         /* That is the end of it. */
         CHECK(!cmd_mark(&dev) && FAILED(flush(&dev, false)) && FAILED(flush_present(&dev, nullptr)) && s.take().empty());
         /* Nobody knows what the GPU still does, until there is no context. */
         s.nvk = true; CHECK(cleanup_idle(&dev) && s.contexts == !c.uncertain && !dev.hContext == (one && c.uncertain));
      }
   /* Neither does anything once the context is gone. */
   Fixture f;
   f.record(); CHECK(runtime_queue_quiesce(&f.dev) == S_OK && !s.contexts);
   CHECK(FAILED(flush(&f.dev, false)) && s.take() == expected("iP") && f.dev.uncertainSubmit && s.value[RENDER] == 0);
}

/* Only the fence says that a submission is over, and nobody asks Vulkan. */
void completion()
{
   static unsigned waits, timeouts;
   static VkResult last;
   {
      Fixture f; Device &dev = f.dev;
      for (unsigned i = 0; i < 4; ++i) { f.record(); CHECK(f.submits(i ? "iWCSg" : "iPWCSg")); }
      CHECK(!sequence_done(&dev, 1) && dev.completed() == 0);
      s.work_until(2); CHECK(sequence_done(&dev, 2) && !sequence_done(&dev, 3) && dev.completedCache == 2 && !s.errors);
      CHECK(wait_sequence(&dev, 2, TGD3D_WAIT_BACKPRESSURE) == S_OK && s.take().empty());
      CHECK(wait_sequence(&dev, 3, TGD3D_WAIT_BACKPRESSURE) == S_OK && s.take() == "Z" && s.value[RENDER] == 3);
      f.record(); // And if it is not submitted yet:
      CHECK(wait_sequence(&dev, 5, TGD3D_WAIT_BACKPRESSURE) == S_OK && s.take() == expected("iWCSgZ") && s.value[RENDER] == 5);

      /* Frames wait for the one before the last. */
      for (unsigned i = 0; i < 4; ++i) {
         f.record(); CHECK(flush_present(&dev, nullptr) == S_OK && s.take() == expected(i < 2 ? "iWCSg" : "iWCSgZ"));
         CHECK(s.value[RENDER] == (i < 2 ? 5 : 4 + i));
      }
      /* An application which does not wait for anything has to, sometime. */
      const uint64_t done = s.value[RENDER];
      do { f.record(); CHECK(flush(&dev, true) == S_OK && dev.submitted <= done + 9); } while (s.take() == expected("iWCSg"));
      CHECK(dev.submitted == done + 9 && s.value[RENDER] == done + 1 && s.ends() && !s.errors);
   }
   for (const unsigned times : {0u, 1u, 29u, 30u}) { // seconds
      Fixture f; Device &dev = f.dev;
      f.record(); CHECK(f.submits("iPWCSg"));
      waits = 0; timeouts = times;
      dev.runtimeTransport.wait_cpu = [](void *, void *token, uint64_t value, uint32_t milliseconds) -> VkResult {
         CHECK(token == s.dev->runtimeFenceOwners[RENDER].token && value == 1 && milliseconds == 1000);
         if (waits++ < timeouts) return VK_TIMEOUT;
         s.work_until(value); return VK_SUCCESS;
      };
      const HRESULT hr = wait_sequence(&dev, 1, TGD3D_WAIT_BACKPRESSURE);
      CHECK(times < 30 ? hr == S_OK && waits == times + 1 && !s.errors : FAILED(hr) && waits == 30 && s.errors == 1);
   }
   for (const VkResult result : {VK_SUCCESS, VK_ERROR_DEVICE_LOST, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_UNKNOWN}) {
      Fixture f; Device &dev = f.dev;
      f.record(); CHECK(f.submits("iPWCSg"));
      last = result; // whatever it says: the fence has not got there
      dev.runtimeTransport.wait_cpu = [](void *, void *, uint64_t, uint32_t) -> VkResult { return last; };
      CHECK(FAILED(wait_sequence(&dev, 1, TGD3D_WAIT_BACKPRESSURE)) && FAILED(dev.lost) && s.errors == 1 && !s.value[RENDER]);
   }
   /* The system releases everybody who waits when the device is gone. That is no completion. */
   for (const bool waits_for_it : {false, true}) {
      Fixture f; Device &dev = f.dev;
      const auto view = (uint64_t)0x77;
      f.record(); defer(&dev, DeferredType::ImageView, view, 1); CHECK(f.submits("iPWCSg"));
      s.value[RENDER] = UINT64_MAX;
      if (waits_for_it) CHECK(FAILED(wait_sequence(&dev, 1, TGD3D_WAIT_BACKPRESSURE)));
      else retire(&dev);
      CHECK(s.errors == 1 && FAILED(dev.lost) && dev.deferred.size() == 1 && !sequence_done(&dev, 1) && !dev.completedCache);
      dev.deferred.clear();
   }
}

/* Whatever is missing, NVK's queue submits as it always did. */
void ordinary()
{
   static unsigned asked;
   static void (*const missing[])(Device &) = {
      [](Device &dev) { dev.vk.NativeSubmit = false; }, [](Device &dev) { dev.vk.NativeCommands = false; },
      [](Device &dev) { dev.runtimeQueueAccepted = false; },
      [](Device &dev) { dev.vk.Native.get_queue = [](VkQueue, nvk_tgd3d_native_queue *out) VKAPI_CALL -> VkBool32 {
         ++asked; *out = {s.token, ADDRESS, &s.work}; return false; }; },
      [](Device &dev) { dev.vk.Native.get_queue = [](VkQueue, nvk_tgd3d_native_queue *out) VKAPI_CALL -> VkBool32 {
         ++asked; *out = {nullptr, ADDRESS, &s.work}; return true; }; },
      [](Device &dev) { dev.vk.Native.get_queue = [](VkQueue, nvk_tgd3d_native_queue *out) VKAPI_CALL -> VkBool32 {
         ++asked; *out = {s.token, 0, &s.work}; return true; }; },
      [](Device &dev) { dev.vk.Native.get_queue = [](VkQueue, nvk_tgd3d_native_queue *out) VKAPI_CALL -> VkBool32 {
         ++asked; *out = {s.token, ADDRESS, nullptr}; return true; }; },
   };
   asked = 0;
   for (const auto change : missing) {
      Fixture f(change); Device &dev = f.dev;
      CHECK(!dev.nativeQueue.context && !dev.nativeQueue.address && !dev.nativeQueue.work);
      s.nvk = true;
      const bool own = dev.commands.usable();
      if (own) f.record(3); else CHECK(f.nvk_records());
      CHECK(f.submits("iNg") && s.parts.empty() && dev.submittedCommands.size() == 1 && s.appended.size() == (own ? 9 : 0));
      if (own) f.record(); else CHECK(f.nvk_records());
      CHECK(f.submits("iNg") && dev.completed() == 0 && s.ends() && dev.completed() == 2);
      static unsigned waits; waits = 0;
      dev.vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) VKAPI_CALL -> VkResult { ++waits; return VK_SUCCESS; };
      s.value[RENDER] = 1; CHECK(FAILED(wait_sequence(&dev, 2, TGD3D_WAIT_BACKPRESSURE)) && waits == 1 && s.take().empty());
   }
   CHECK(asked == 4);
   /* Nor can it be done without one of the fences, if it takes both. */
   {
      Fixture f([](Device &dev) { dev.runtimeIngress = 0; });
      CHECK(!f.dev.nativeQueue.context == !one);
   }
   static void *token;
   Fixture f([](Device &dev) { token = std::exchange(dev.runtimeFenceOwners[RENDER].token, nullptr); });
   CHECK(!f.dev.nativeQueue.context);
   f.dev.runtimeFenceOwners[RENDER].token = token;
}
}

void submit_contracts()
{
   for (const bool context : {false, true}) {
      one = context;
      order();
      parts();
      no_room();
      primaries();
      mixed();
      paging();
      failures();
      completion();
      ordinary();
   }
   std::puts("PASS: submissions without NVK's queue, in a context of its own and in the one which presents: order of the calls, words and "
             "requests, more than one part, written primaries, what NVK prepares, one timeline with its own, memory which is not there yet, every failure, completion by "
             "the fence alone, and the ordinary way where something is missing (CPU control)");
}
#endif
