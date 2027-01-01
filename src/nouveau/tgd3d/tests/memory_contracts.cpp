/* SPDX-License-Identifier: MIT
 * Memory which tgd3d allocates and maps by itself: what it asks the runtime
 * for and in which order, what is left when any of that fails, and what NVK
 * still hears of it. No real device, GPU or display is accessed.
 */
#include "tgd3d.h"
#include "nouveau/vulkan/nvkmd/windows/allocation_abi.h"
#include "vulkan/util/vk_internal_exts.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

long program_live_allocations(); /* contracts.cpp */

using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)
namespace {
template<typename T> T h(uintptr_t v) { return (T)v; }
template<typename T> struct Stub;
template<typename R, typename... A> struct Stub<R(VKAPI_PTR *)(A...)> {
   static R VKAPI_CALL call(A...) { if constexpr (!std::is_void_v<R>) return R{}; }
};

constexpr uint64_t FIRST = 0x100000000, END = 0x4000000000, PIECE = 65536;
constexpr uint32_t KIND = 0xfe;

struct Block {
   std::vector<BYTE> cpu;
   uint64_t address = 0;
   uint32_t kind = 0;
   unsigned resident = 0, locks = 0;
   uint64_t paged = 0; /* the last thing the paging queue has to do with it */
   bool offered = false;
};
struct State {
   /* A letter for each callback: Allocate, make Resident, reserVe an address,
    * Map, Wait for the paging queue, or let the GPU do that, Lock, Unlock,
    * Evict, Free an address, Deallocate, or deallocate what may be in use.
    * Offer and reClaim are the same for all memory. */
   std::string calls;
   char failing = 0;
   HRESULT failure = E_OUTOFMEMORY;
   bool pending = true;     /* and otherwise all is done when a call returns */
   const char *atOnce = ""; /* or only what these want. Then there is no value to wait for. */
   uint64_t answer = 0;     /* instead of the address which it should be */
   uint64_t reserved = ~UINT64_C(0); /* instead of what is free */
   std::map<D3DKMT_HANDLE, Block> blocks;
   std::map<uint64_t, uint64_t> ranges;
   D3DKMT_HANDLE lastHandle = 0x500;
   uint64_t next = FIRST + PIECE, paging = 0, lastPaging = 0, gated = 0, render = 0;
   unsigned errors = 0;
   HRESULT error = S_OK;

   std::map<uintptr_t, uint64_t> buffers, images; /* and where they have been placed */
   uintptr_t lastObject = 0x700;
   unsigned memories = 0, bound = 0, unmapped = 0; /* which NVK has allocated */
   VkResult refused = VK_SUCCESS, unmappable = VK_SUCCESS; /* what it says when it does not */
   unsigned named = 0; /* commands and views of NVK's which name a buffer */
   bool noBuffer = false, noPlace = false, unusual = false;
   uint64_t alignment = 65536;

   bool fails(char call) { calls += call; return call == failing; }
   std::string take() { return std::exchange(calls, {}); }
} s;

HRESULT page(Block &b, uint64_t *fence)
{
   if (!s.calls.empty() && std::strchr(s.atOnce, s.calls.back())) { *fence = 0; return S_OK; }
   *fence = b.paged = ++s.lastPaging;
   if (s.pending) return E_PENDING;
   s.paging = s.lastPaging;
   return S_OK;
}
/* Nobody touches what the paging queue is not done with. What could not be
 * waited for is given back as something which may be in use, unless the device
 * is gone. Then nothing is going to be done any more. */
bool is_removal(HRESULT hr) { return hr == D3DDDIERR_DEVICEREMOVED || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET; }
bool settled(const Block &b)
{
   return s.paging >= b.paged || b.paged == UINT64_MAX || (s.failing == 'W' && is_removal(s.failure));
}

Block &block_at(uint64_t address)
{
   for (auto &b : s.blocks) if (b.second.address && b.second.address == address) return b.second;
   CHECK(!"no memory there");
   std::abort();
}

void init(Device *dev, Adapter *adapter, UINT version)
{
   s = {};
   dev->adapter = adapter; dev->nvk = true; dev->interfaceVersion = version;
   dev->caps = &adapter->vk.caps;
   adapter->vk.caps.memory.memoryTypeCount = 1;
   adapter->vk.caps.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   dev->hRTDevice.handle = h<HANDLE>(0x1000); dev->vkdev = h<VkDevice>(1);
   dev->fence = h<VkSemaphore>(3); dev->runtimeFence = 0x90;
   dev->um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { ++s.errors; s.error = hr; };
#define X(n) dev->vk.n = Stub<PFN_vk##n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   auto &cb = dev->kt;
   cb.pfnCreateContextVirtualCb = [](HANDLE, D3DDDICB_CREATECONTEXTVIRTUAL *a) APIENTRY -> HRESULT {
      a->hContext = h<HANDLE>(0x2000); return S_OK;
   };
   cb.pfnDestroyContextCb = [](HANDLE, const D3DDDICB_DESTROYCONTEXT *) APIENTRY -> HRESULT { return S_OK; };
   cb.pfnCreatePagingQueueCb = [](HANDLE, D3DDDICB_CREATEPAGINGQUEUE *a) APIENTRY -> HRESULT {
      a->hPagingQueue = 0x40; a->hSyncObject = 0x41; a->FenceValueCPUVirtualAddress = &s.paging; return S_OK;
   };
   cb.pfnDestroyPagingQueueCb = [](HANDLE, const D3DDDI_DESTROYPAGINGQUEUE *) APIENTRY -> HRESULT { return S_OK; };
   cb.pfnAllocateCb = [](HANDLE d, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && !a->hResource && !a->pPrivateDriverData && a->NumAllocations == 1);
      auto &info = a->pAllocationInfo2[0];
      CHECK(info.PrivateDriverDataSize == sizeof(tg_gpu_allocation_request) && !info.Flags.Primary && !info.hSection);
      const auto *r = static_cast<const tg_gpu_allocation_request *>(info.pPrivateDriverData);
      CHECK(r->version == TG_GPU_ALLOCATION_ABI && r->flags == TG_GPU_ALLOCATION_CPU_VISIBLE && r->bytes && !(r->bytes & 4095));
      if (s.fails('A')) return s.failure;
      info.hAllocation = ++s.lastHandle; s.blocks[info.hAllocation].cpu.resize(r->bytes);
      return S_OK;
   };
   cb.pfnDeallocateCb = [](HANDLE d, const D3DDDICB_DEALLOCATE *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && !a->hResource && a->NumAllocations == 1);
      const Block &b = s.blocks.at(a->HandleList[0]);
      CHECK(!b.locks && settled(b));
      for (const auto &o : s.buffers) CHECK(!o.second || o.second != b.address); // They go before it.
      if (s.fails('D')) return s.failure;
      s.blocks.erase(a->HandleList[0]); return S_OK;
   };
   cb.pfnDeallocate2Cb = [](HANDLE d, const D3DDDICB_DEALLOCATE2 *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && !a->hResource && a->NumAllocations == 1 && !a->Flags.Value);
      CHECK(!s.blocks.at(a->HandleList[0]).locks);
      if (s.fails('d')) return s.failure;
      s.blocks.erase(a->HandleList[0]); return S_OK;
   };
   cb.pfnMakeResidentCb = [](HANDLE, D3DDDI_MAKERESIDENT *a) APIENTRY -> HRESULT {
      CHECK(a->hPagingQueue == 0x40 && a->NumAllocations == 1 && !a->Flags.MustSucceed);
      Block &b = s.blocks.at(a->AllocationList[0]); CHECK(!b.resident && !b.offered);
      if (s.fails('R')) return s.failure;
      ++b.resident; return page(b, &a->PagingFenceValue);
   };
   cb.pfnEvictCb = [](HANDLE, D3DDDICB_EVICT *a) APIENTRY -> HRESULT {
      CHECK(a->NumAllocations == 1);
      Block &b = s.blocks.at(a->AllocationList[0]); CHECK(b.resident == 1 && !b.offered && settled(b));
      if (s.fails('E')) return s.failure;
      --b.resident; a->NumBytesToTrim = 0; return S_OK;
   };
   cb.pfnReserveGpuVirtualAddressCb = [](HANDLE d, D3DDDI_RESERVEGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && !a->hAdapter && !a->BaseAddress && a->Size);
      CHECK(!((a->MinimumAddress | a->MaximumAddress | a->Size) % PIECE)); // Or it is refused.
      CHECK(a->MinimumAddress == FIRST && a->MaximumAddress > FIRST && a->MaximumAddress < END); // It may be used itself.
      if (s.fails('V')) return s.failure;
      a->VirtualAddress = s.reserved != ~UINT64_C(0) ? s.reserved : s.next; s.next += a->Size + PIECE;
      s.ranges[a->VirtualAddress] = a->VirtualAddress + a->Size;
      return S_OK;
   };
   cb.pfnMapGpuVirtualAddressCb = [](HANDLE, D3DDDI_MAPGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
      Block &b = s.blocks.at(a->hAllocation);
      CHECK(a->hPagingQueue == 0x40 && a->Protection.Write && !a->Protection.Execute && !a->Protection.NoAccess && !a->Protection.Zero);
      CHECK(!a->OffsetInPages && a->SizeInPages * 4096 == b.cpu.size() && !b.address);
      if (a->BaseAddress) {
         const auto r = std::prev(s.ranges.upper_bound(a->BaseAddress));
         CHECK(r->first <= a->BaseAddress && a->BaseAddress + b.cpu.size() <= r->second);
      } else {
         CHECK(a->MinimumAddress == FIRST && a->MaximumAddress > FIRST && a->MaximumAddress < END);
      }
      if (s.fails('M')) return s.failure;
      b.address = s.answer ? s.answer : a->BaseAddress ? a->BaseAddress : s.next + 4096;
      if (!a->BaseAddress) s.next += b.cpu.size() + PIECE;
      b.kind = a->DriverProtection;
      a->VirtualAddress = b.address; return page(b, &a->PagingFenceValue);
   };
   cb.pfnFreeGpuVirtualAddressCb = [](HANDLE, const D3DDDICB_FREEGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
      const auto r = s.ranges.find(a->BaseAddress); // What is mapped anywhere else goes with its allocation.
      CHECK(r != s.ranges.end() && r->second == a->BaseAddress + a->Size);
      for (const auto &b : s.blocks) CHECK(b.second.address < r->first || b.second.address >= r->second || settled(b.second));
      if (s.fails('F')) return s.failure;
      s.ranges.erase(r); return S_OK;
   };
   cb.pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *a) APIENTRY -> HRESULT {
      CHECK(a->ObjectCount == 1 && a->ObjectHandleArray[0] == 0x41 && a->FenceValueArray[0] <= s.lastPaging && !a->hAsyncEvent);
      if (s.fails('W')) return s.failure;
      s.paging = std::max(s.paging, a->FenceValueArray[0]); return S_OK;
   };
   cb.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE d, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && a->hContext == h<HANDLE>(0x2000) && a->ObjectCount == 1 && a->ObjectHandleArray[0] == 0x41);
      const UINT64 value = a->MonitoredFenceValueArray[0]; CHECK(value <= s.lastPaging && value > s.paging && value > s.gated);
      if (s.fails('G')) return s.failure;
      s.gated = value; return S_OK;
   };
   cb.pfnLock2Cb = [](HANDLE, D3DDDICB_LOCK2 *a) APIENTRY -> HRESULT {
      Block &b = s.blocks.at(a->hAllocation); CHECK(!b.locks && !b.offered && settled(b));
      if (s.fails('L')) return s.failure;
      ++b.locks; a->pData = b.cpu.data(); return S_OK;
   };
   cb.pfnUnlock2Cb = [](HANDLE, const D3DDDICB_UNLOCK2 *a) APIENTRY -> HRESULT {
      Block &b = s.blocks.at(a->hAllocation); CHECK(b.locks == 1);
      s.calls += 'U'; --b.locks; return S_OK;
   };
   cb.pfnOfferAllocationsCb = [](HANDLE, const D3DDDICB_OFFERALLOCATIONS *a) APIENTRY -> HRESULT {
      for (UINT i = 0; i < a->NumAllocations; ++i) {
         Block &b = s.blocks.at(a->HandleList[i]); CHECK(!b.locks && !b.offered && settled(b)); b.offered = true;
      }
      return S_OK;
   };
   cb.pfnReclaimAllocations2Cb = [](HANDLE, D3DDDICB_RECLAIMALLOCATIONS2 *a) APIENTRY -> HRESULT {
      HRESULT hr = S_OK;
      for (UINT i = 0; i < a->NumAllocations; ++i) {
         Block &b = s.blocks.at(a->HandleList[i]); CHECK(b.offered); b.offered = false; a->pDiscarded[i] = FALSE;
         hr = page(b, &a->PagingFenceValue);
      }
      return hr;
   };

   dev->vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
      if (s.noBuffer) return VK_ERROR_OUT_OF_HOST_MEMORY;
      *out = h<VkBuffer>(++s.lastObject); s.buffers[s.lastObject] = 0; return VK_SUCCESS;
   };
   dev->vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer, VkMemoryRequirements *a) VKAPI_CALL { *a = {1 << 20, 4096, 1}; };
   dev->vk.DestroyBuffer = [](VkDevice, VkBuffer b, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(s.buffers.erase((uintptr_t)b) == 1); };
   dev->vk.CreateImage = [](VkDevice, const VkImageCreateInfo *, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
      *out = h<VkImage>(++s.lastObject); s.images[s.lastObject] = 0; return VK_SUCCESS;
   };
   dev->vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *a) VKAPI_CALL { *a = {70000, s.alignment, 1}; };
   dev->vk.DestroyImage = [](VkDevice, VkImage i, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(s.images.erase((uintptr_t)i) == 1); };
   dev->vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *a, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
      CHECK(!a->pNext); // Nothing of the runtime's.
      if (s.refused != VK_SUCCESS) return s.refused;
      static BYTE memory[1 << 20];
      *out = h<VkDeviceMemory>((uintptr_t)memory); ++s.memories; return VK_SUCCESS;
   };
   dev->vk.MapMemory = [](VkDevice, VkDeviceMemory m, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **cpu) VKAPI_CALL {
      if (s.unmappable != VK_SUCCESS) return s.unmappable;
      *cpu = (void *)(uintptr_t)m; return VK_SUCCESS;
   };
   dev->vk.FreeMemory = [](VkDevice, VkDeviceMemory, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(s.memories--); };
   dev->vk.BindImageMemory = [](VkDevice, VkImage i, VkDeviceMemory, VkDeviceSize) VKAPI_CALL {
      CHECK(!s.images.at((uintptr_t)i)); ++s.bound; return VK_SUCCESS;
   };
   dev->vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *v) VKAPI_CALL { *v = s.render; return VK_SUCCESS; };
   dev->vk.UnmapMemory = [](VkDevice, VkDeviceMemory m) VKAPI_CALL { CHECK(m); ++s.unmapped; };
   dev->vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out) VKAPI_CALL {
      *out = h<VkCommandBuffer>(0x100); return VK_SUCCESS;
   };
   dev->vk.CmdCopyBuffer = [](VkCommandBuffer, VkBuffer a, VkBuffer b, uint32_t, const VkBufferCopy *) VKAPI_CALL { CHECK(a && b); ++s.named; };
   dev->vk.CmdFillBuffer = [](VkCommandBuffer, VkBuffer b, VkDeviceSize, VkDeviceSize, uint32_t) VKAPI_CALL { CHECK(b); ++s.named; };
   dev->vk.CmdCopyBufferToImage = [](VkCommandBuffer, VkBuffer b, VkImage, VkImageLayout, uint32_t, const VkBufferImageCopy *) VKAPI_CALL {
      CHECK(b); ++s.named;
   };
   dev->vk.CmdCopyImageToBuffer = [](VkCommandBuffer, VkImage, VkImageLayout, VkBuffer b, uint32_t, const VkBufferImageCopy *) VKAPI_CALL {
      CHECK(b); ++s.named;
   };
   dev->vk.CreateBufferView = [](VkDevice, const VkBufferViewCreateInfo *a, const VkAllocationCallbacks *, VkBufferView *out) VKAPI_CALL {
      CHECK(a->buffer); ++s.named; *out = h<VkBufferView>(0x600); return VK_SUCCESS;
   };

   auto &native = dev->vk.Native;
   native.owner = dev->vkdev; native.first_address = FIRST; native.end_address = END;
   native.get_memory = [](VkImage, nvk_tgd3d_native_memory *a) VKAPI_CALL -> VkBool32 {
      *a = {70000, s.alignment, KIND}; return !s.unusual;
   };
   native.place_image = [](VkImage i, uint64_t address) VKAPI_CALL {
      uint64_t &where = s.images.at((uintptr_t)i); CHECK(!where && address && !(address % s.alignment));
      CHECK(block_at(address).cpu.size() >= 70000 && block_at(address).kind == KIND); where = address;
   };
   native.place_buffer = [](VkBuffer b, uint64_t address) VKAPI_CALL -> VkResult {
      uint64_t &where = s.buffers.at((uintptr_t)b); CHECK(!where && !block_at(address).kind);
      if (s.noPlace) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
      where = address; return VK_SUCCESS;
   };
   CHECK(runtime_device_create(dev) == S_OK);
   dev->vk.NativeMemory = dev->runtimeQueueAccepted = true;
   CHECK(runtime_memory_usable(dev)); dev->ownMemory = true;
}

/* Only on a device whose contexts NVK works with, and which has everything. */
void usable_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter, D3D11_1_DDI_INTERFACE_VERSION);
   const auto reserve = dev.kt.pfnReserveGpuVirtualAddressCb; const auto queue = dev.pagingQueue;
   dev.vk.NativeMemory = false; CHECK(!runtime_memory_usable(&dev)); dev.vk.NativeMemory = true;
   dev.vk.Native.owner = h<VkDevice>(2); CHECK(!runtime_memory_usable(&dev)); dev.vk.Native.owner = dev.vkdev;
   dev.runtimeQueueAccepted = false; CHECK(!runtime_memory_usable(&dev)); dev.runtimeQueueAccepted = true;
   dev.pagingQueue = 0; CHECK(!runtime_memory_usable(&dev)); dev.pagingQueue = queue;
   dev.kt.pfnReserveGpuVirtualAddressCb = nullptr; CHECK(!runtime_memory_usable(&dev)); dev.kt.pfnReserveGpuVirtualAddressCb = reserve;
   CHECK(runtime_memory_usable(&dev));
   RuntimeResource *p = nullptr;
   dev.ownMemory = false; CHECK(runtime_memory_create(&dev, 4096, 256, 0, &p) == S_FALSE && !p && s.take().empty());
   CHECK(runtime_private_create(&dev, {}, 4096, &p) == DXGI_ERROR_UNSUPPORTED && !p && s.take().empty()); // That is for resources.
   runtime_device_destroy(&dev);
}

void callback_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter, D3D11_1_DDI_INTERFACE_VERSION);
   RuntimeResource *p = nullptr;
   const auto create = [&](uint64_t alignment, uint64_t bytes = 70000) { return runtime_memory_create(&dev, bytes, alignment, KIND, &p); };
   for (const unsigned mode : {0, 1, 2, 3}) for (const uint64_t alignment : {256u, 4096u, 8192u, 65536u, 1u << 21}) {
      s.pending = mode & 1; dev.pagingOnGpu = mode & 2;
      const bool reserved = alignment > 4096;
      const std::string cpu_waits = mode == 1 ? "W" : "", gpu_waits = mode == 3 ? "G" : "";
      CHECK(create(alignment) == S_OK && s.take() == (reserved ? "ARVM" : "ARM") + cpu_waits);
      CHECK(gate_paging(&dev) == S_OK && s.take() == gpu_waits && !dev.pagingWanted);
      const uint64_t address = runtime_memory_address(p);
      const Block &b = block_at(address);
      CHECK(b.cpu.size() == 73728 && b.kind == KIND && b.resident == 1 && s.blocks.size() == 1);
      CHECK(!(address % alignment) && address >= FIRST && address + 73728 <= END);
      CHECK(s.ranges.size() == reserved);
      if (reserved) { // As much as it takes wherever the range begins, in whole pieces.
         const uint64_t size = s.ranges.begin()->second - s.ranges.begin()->first, before = std::max(alignment, PIECE) - PIECE;
         CHECK(size >= before + 73728 && size < before + 73728 + PIECE);
      }
      // The CPU reaches it once somebody wants to.
      uint8_t *cpu = nullptr;
      CHECK(runtime_memory_map(p, &cpu) == S_OK && cpu == b.cpu.data() && s.take() == (mode == 3 ? "WL" : "L"));
      CHECK(runtime_memory_map(p, &cpu) == S_OK && cpu == b.cpu.data() && s.take().empty());
      CHECK(runtime_destroy(p) == S_OK && s.take() == (reserved ? "FUD" : "UD") && s.blocks.empty() && s.ranges.empty());
   }
   s.pending = true; dev.pagingOnGpu = false;
   for (const char *call : {"R", "M"}) { // Then the other one is what counts.
      s.atOnce = call;
      CHECK(create(4096) == S_OK && s.take() == "ARMW" && s.paging == s.lastPaging && runtime_destroy(p) == S_OK && s.take() == "D");
      dev.pagingOnGpu = true;
      CHECK(create(4096) == S_OK && s.take() == "ARM" && dev.pagingWanted == s.lastPaging && s.paging < s.lastPaging);
      CHECK(runtime_destroy(p) == S_OK && s.take() == "WD" && s.paging == s.lastPaging && gate_paging(&dev) == S_OK && s.take().empty());
      dev.pagingOnGpu = false;
   }
   s.atOnce = "";
   for (const uint64_t bytes : {uint64_t(0), uint64_t(TG_GPU_MEMORY_BUDGET_BYTES) + 1, ~uint64_t(0)})
      CHECK(create(4096, bytes) == E_OUTOFMEMORY && !p && s.take().empty() && dev.ownMemory);

   // Whatever fails, nothing is left but addresses which could still be mapped:
   // nobody else may have them. NVK is only asked instead if nobody could have
   // expected that.
   for (const char step : {'A', 'R', 'V', 'M', 'W'})
      for (const HRESULT failure : {E_OUTOFMEMORY, D3DDDIERR_OUTOFVIDEOMEMORY, D3DDDIERR_DEVICEREMOVED, DXGI_ERROR_DEVICE_REMOVED,
                                    DXGI_ERROR_DEVICE_RESET, E_INVALIDARG}) {
         s.failing = step; s.failure = failure; dev.ownMemory = true;
         const HRESULT hr = create(65536);
         const bool unknown = step == 'W' && !is_removal(failure);
         CHECK(hr == (failure == E_INVALIDARG ? S_FALSE : failure == D3DDDIERR_OUTOFVIDEOMEMORY ? E_OUTOFMEMORY : failure));
         CHECK(!p && s.blocks.empty() && s.ranges.size() == unknown && dev.ownMemory == (hr != S_FALSE) && !s.errors && SUCCEEDED(dev.lost));
         s.ranges.clear();
         const std::string calls = s.take(); const char *all = "ARVMW";
         CHECK(calls.substr(0, std::strchr(all, step) - all + 1) == std::string(all, std::strchr(all, step) + 1));
         CHECK(std::count(calls.begin(), calls.end(), 'D') == (step != 'A' && !unknown) && std::count(calls.begin(), calls.end(), 'd') == unknown);
         CHECK(std::count(calls.begin(), calls.end(), 'F') == (step == 'M' || (step == 'W' && !unknown)));
         // And NVK it stays.
         if (hr == S_FALSE) { s.failing = 0; CHECK(create(65536) == S_FALSE && !p && s.take().empty()); }
      }
   dev.ownMemory = true;
   // If something is left after all, nobody can go on.
   s.failing = 'D'; s.failure = E_FAIL;
   { const auto map = dev.kt.pfnMapGpuVirtualAddressCb;
     dev.kt.pfnMapGpuVirtualAddressCb = [](HANDLE, D3DDDI_MAPGPUVIRTUALADDRESS *) APIENTRY -> HRESULT { return E_OUTOFMEMORY; };
     CHECK(create(4096) == D3DDDIERR_DEVICEREMOVED && !p && s.take() == "ARWD" && s.blocks.size() == 1);
     dev.kt.pfnMapGpuVirtualAddressCb = map; s.blocks.clear(); }
   s.failing = 0;
   // Not where it was to be, or where NVK has something: that is no address.
   for (const uint64_t alignment : {4096u, 65536u})
      for (const uint64_t answer : {FIRST - 4096, FIRST + 512, END - 4096, END - PIECE - 4096, FIRST + 4096}) {
         if (alignment == 4096 && answer == FIRST + 4096) continue; // Any page will do, if the last one is there as well.
         s.answer = answer; dev.ownMemory = true;
         CHECK(create(alignment) == S_FALSE && !p && s.blocks.empty() && s.ranges.empty() && !dev.ownMemory);
      }
   s.answer = 0; s.take();
   // Nor is there one in what has been reserved, if that is not in whole pieces or nothing at all.
   for (const uint64_t answer : {uint64_t(0), FIRST + 4096}) {
      s.reserved = answer; dev.ownMemory = true;
      CHECK(create(65536) == S_FALSE && !p && s.blocks.empty() && s.ranges.empty() && !dev.ownMemory);
      CHECK(s.take() == "ARVWFD");
   }
   s.reserved = ~UINT64_C(0); dev.ownMemory = true;
   dev.vkdev = VK_NULL_HANDLE; runtime_device_destroy(&dev);
}

/* A device which is gone releases whoever waits. Whoever asks for memory or
 * for its contents hears of that, no matter who waits for the paging queue and
 * whether there is anything to wait for. */
void gone_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter, D3D11_1_DDI_INTERFACE_VERSION);
   RuntimeResource *p = nullptr;
   uint8_t *cpu = nullptr;
   uint64_t bytes = 1;
   for (const bool gpu : {false, true}) for (const char *atOnce : {"", "R", "M", "RM"}) for (const uint64_t alignment : {4096u, 65536u}) {
      const char *const ends = alignment > 4096 ? "FD" : "D";
      const auto create = [&](bool gone) {
         s.paging = gone ? UINT64_MAX : s.lastPaging;
         dev.pagingWanted = 0; s.take();
         return runtime_memory_create(&dev, 70000, alignment, KIND, &p);
      };
      dev.pagingOnGpu = gpu; s.atOnce = atOnce;
      CHECK(create(true) == D3DDDIERR_DEVICEREMOVED && !p && s.take() == (alignment > 4096 ? "ARVM" : "ARM") + std::string(ends));
      CHECK(s.blocks.empty() && s.ranges.empty() && dev.ownMemory && !dev.pagingWanted);

      // Or it goes later. Then nobody gets any further with what there is, and
      // no submission either, whether there is anything to wait for or not.
      CHECK(create(false) == S_OK); s.take(); s.paging = UINT64_MAX;
      CHECK(!dev.pagingWanted == (!gpu || !std::strcmp(atOnce, "RM")));
      for (unsigned i = 0; i < 2; ++i) {
         CHECK(gate_paging(&dev) == D3DDDIERR_DEVICEREMOVED && s.take().empty());
         CHECK(runtime_memory_map(p, &cpu) == D3DDDIERR_DEVICEREMOVED && !cpu);
         CHECK(runtime_evict(p, &bytes) == D3DDDIERR_DEVICEREMOVED && !bytes);
         CHECK(runtime_offer(&dev, &p, 1, D3DDDI_OFFER_PRIORITY_NORMAL) == D3DDDIERR_DEVICEREMOVED && s.take().empty());
      }
      CHECK(runtime_destroy(p) == S_OK && s.take() == ends);

      // What has been evicted does not come back.
      CHECK(create(false) == S_OK && runtime_evict(p, &bytes) == S_OK && bytes == 73728);
      runtime_use(&dev, p); dev.pagingWanted = 0; s.take(); s.paging = UINT64_MAX;
      for (const char *calls : {"R", ""})
         CHECK(prepare_resource_residency(&dev) == D3DDDIERR_DEVICEREMOVED && s.take() == calls && dev.usedAbsent && !dev.pagingWanted);
      CHECK(runtime_destroy(p) == S_OK && s.take() == ends && !dev.usedAbsent && s.blocks.empty() && s.ranges.empty());
   }
   // Nor is a value of any use which a fence only has on such a device.
   s.atOnce = "";
   for (const bool gpu : {false, true}) {
      dev.pagingOnGpu = gpu; s.paging = 0; s.lastPaging = UINT64_MAX - 2;
      CHECK(runtime_memory_create(&dev, 70000, 4096, KIND, &p) == D3DDDIERR_DEVICEREMOVED && !p && s.lastPaging == UINT64_MAX);
      CHECK(s.take() == "ARMD" && s.blocks.empty() && !dev.pagingWanted);
   }
   CHECK(!s.errors && SUCCEEDED(dev.lost) && dev.pagingFenceValue);
   dev.vkdev = VK_NULL_HANDLE; runtime_device_destroy(&dev);
   CHECK(!dev.pagingQueue && !dev.pagingFenceValue); // One goes with the other.
}

/* The kernel writes the value of the fence while the driver reads it. One half
 * of a device which is gone and one of what was there before would look as if
 * the paging queue had got much further: then nobody would wait, and nobody
 * notice. Only 32-bit programs can read in halves. */
void whole_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter, D3D11_1_DDI_INTERFACE_VERSION);
   static unsigned waits;
   waits = 0;
   dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT {
      ++waits; return S_OK;
   };
   alignas(8) UINT64 value = 4;
   dev.pagingFenceValue = &value; dev.pagingOnGpu = true;
   std::atomic<bool> stop{false};
   std::thread kernel([&] {
      while (!stop.load(std::memory_order_relaxed))
         for (const UINT64 next : {UINT64_MAX, UINT64_C(4)}) __atomic_store_n(&value, next, __ATOMIC_RELEASE);
   });
   const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
   do {
      for (unsigned i = 0; i < 1000; ++i) {
         const unsigned before = waits;
         dev.pagingWanted = 5;
         const HRESULT hr = gate_paging(&dev);
         if (hr == S_OK) CHECK(waits == before + 1 && !dev.pagingWanted);
         else CHECK(hr == D3DDDIERR_DEVICEREMOVED && waits == before && dev.pagingWanted == 5);
      }
   } while (std::chrono::steady_clock::now() < end);
   stop = true; kernel.join();
   CHECK(!s.errors && SUCCEEDED(dev.lost));
}

/* An address which is not that of one value is not looked at. Then all goes by
 * what the callbacks say. */
void crooked_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter, D3D11_1_DDI_INTERFACE_VERSION);
   runtime_device_destroy(&dev);
   dev.kt.pfnCreatePagingQueueCb = [](HANDLE, D3DDDICB_CREATEPAGINGQUEUE *a) APIENTRY -> HRESULT {
      static const UINT64 gone[2] = {UINT64_MAX, UINT64_MAX};
      a->hPagingQueue = 0x40; a->hSyncObject = 0x41;
      a->FenceValueCPUVirtualAddress = const_cast<BYTE *>(reinterpret_cast<const BYTE *>(gone) + 4);
      return S_OK;
   };
   CHECK(runtime_device_create(&dev) == S_OK && dev.pagingQueue == 0x40 && dev.pagingFence == 0x41 && !dev.pagingFenceValue);
   RuntimeResource *p = nullptr;
   for (const bool gpu : {false, true}) {
      dev.pagingOnGpu = gpu;
      CHECK(runtime_memory_create(&dev, 70000, 4096, KIND, &p) == S_OK && s.take() == (gpu ? "ARM" : "ARMW"));
      CHECK(gate_paging(&dev) == S_OK && s.take() == (gpu ? "G" : ""));
      CHECK(runtime_destroy(p) == S_OK && s.take() == (gpu ? "WD" : "D"));
   }
}

/* The GPU waits for the paging queue instead of the CPU: once for everything
 * there has been since the last submission. */
void paging_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter, D3D11_1_DDI_INTERFACE_VERSION);
   dev.pagingOnGpu = true;
   RuntimeResource *p[4] = {};
   uint8_t *cpu = nullptr;
   uint64_t bytes = 0;
   for (RuntimeResource *&one : p) CHECK(runtime_memory_create(&dev, 70000, 65536, KIND, &one) == S_OK && s.take() == "ARVM");
   CHECK(dev.pagingWanted == s.lastPaging && !s.paging && !dev.stats.submission);
   CHECK(gate_paging(&dev) == S_OK && s.take() == "G" && s.gated == s.lastPaging && !dev.pagingWanted);
   CHECK(dev.stats.submission == FrameStats::PAGING && gate_paging(&dev) == S_OK && s.take().empty());

   // The CPU has to, before it gets to one or somebody takes it away. It does
   // so for that one only.
   CHECK(runtime_memory_map(p[0], &cpu) == S_OK && s.take() == "WL" && s.paging == 2);
   CHECK(runtime_evict(p[1], &bytes) == S_OK && s.take() == "WE" && bytes == 73728 && s.paging == 4);
   CHECK(runtime_offer(&dev, &p[2], 1, D3DDDI_OFFER_PRIORITY_NORMAL) == S_OK && s.take() == "W" && s.paging == 6);
   CHECK(runtime_destroy(p[3]) == S_OK && s.take() == "WFD" && s.paging == 8 && s.blocks.size() == 3);
   CHECK(runtime_reclaim(&dev, &p[2], 1, nullptr) == S_OK && s.take() == "W");

   // What has been evicted is brought back for the GPU as well, unless the CPU
   // could be writing there.
   for (const bool locked : {false, true}) {
      if (locked) CHECK(runtime_memory_map(p[1], &cpu) == S_OK && s.take() == "WL");
      CHECK(runtime_evict(p[1], &bytes) == S_OK && s.take() == (locked ? "E" : "") && bytes == (locked ? 73728u : 0u));
      runtime_use(&dev, p[1]); runtime_use(&dev, p[0]);
      CHECK(prepare_resource_residency(&dev) == S_OK && s.take() == (locked ? "RW" : "R") && !dev.usedAbsent);
      CHECK(dev.pagingWanted == (locked ? 0 : s.lastPaging) && gate_paging(&dev) == S_OK && s.take() == (locked ? "" : "G"));
      runtime_use(&dev, p[1]); CHECK(!dev.usedAbsent);
   }

   // By then the paging queue may be done.
   const auto create = [&] { s.take(); return runtime_memory_create(&dev, 70000, 4096, KIND, &p[3]); };
   dev.stats.submission = 0;
   CHECK(create() == S_OK && s.take() == "ARM"); s.paging = s.lastPaging;
   CHECK(gate_paging(&dev) == S_OK && s.take().empty() && !dev.pagingWanted && !dev.stats.submission);
   CHECK(runtime_destroy(p[3]) == S_OK && s.take() == "D");

   // What is there at once does not make up for what is not.
   RuntimeResource *other = nullptr;
   CHECK(create() == S_OK && s.take() == "ARM" && dev.pagingWanted == s.lastPaging);
   s.atOnce = "RM";
   CHECK(runtime_memory_create(&dev, 70000, 4096, KIND, &other) == S_OK && s.take() == "ARM" && dev.pagingWanted == s.lastPaging);
   CHECK(runtime_memory_map(other, &cpu) == S_OK && s.take() == "L" && s.paging < s.lastPaging);
   s.atOnce = "";
   CHECK(gate_paging(&dev) == S_OK && s.take() == "G" && s.gated == s.lastPaging);
   CHECK(runtime_destroy(other) == S_OK && s.take() == "UD" && runtime_destroy(p[3]) == S_OK && s.take() == "WD");
   dev.stats.submission = 0;

   // What the CPU could not wait for is as before, and it has to wait again.
   CHECK(create() == S_OK && s.take() == "ARM" && gate_paging(&dev) == S_OK && s.take() == "G");
   s.failing = 'W'; s.failure = E_OUTOFMEMORY;
   for (unsigned i = 0; i < 2; ++i) {
      CHECK(runtime_memory_map(p[3], &cpu) == E_OUTOFMEMORY && s.take() == "W");
      CHECK(runtime_evict(p[3], &bytes) == E_OUTOFMEMORY && s.take() == "W" && !bytes);
      CHECK(runtime_offer(&dev, &p[3], 1, D3DDDI_OFFER_PRIORITY_NORMAL) == E_OUTOFMEMORY && s.take() == "W");
   }
   s.failing = 0;
   CHECK(runtime_memory_map(p[3], &cpu) == S_OK && s.take() == "WL");
   CHECK(runtime_evict(p[3], &bytes) == S_OK && s.take() == "E" && bytes == 73728);
   runtime_use(&dev, p[3]); s.failing = 'W';
   for (const char *calls : {"RW", "W"}) // It is on its way, but not there yet.
      CHECK(prepare_resource_residency(&dev) == E_OUTOFMEMORY && s.take() == calls && dev.usedAbsent);
   s.failing = 0;
   CHECK(prepare_resource_residency(&dev) == S_OK && s.take() == "W" && !dev.usedAbsent && !dev.pagingWanted);
   CHECK(runtime_destroy(p[3]) == S_OK && s.take() == "UD");
   // NVK maps some of it, and the CPU has waited by then.
   CHECK(runtime_private_create(&dev, {h<HANDLE>(7)}, 5000, &other) == S_OK && s.take() == "ARW" && !dev.pagingWanted);
   CHECK(runtime_destroy(other) == S_OK && s.take() == "D");
   // Nobody waits if the GPU may never get through with its work there. What
   // becomes of the memory is up to the system then.
   ImageStorage image;
   CHECK(runtime_memory_create(&dev, 70000, 4096, KIND, &image.runtime) == S_OK && s.take() == "ARM" && s.paging < s.lastPaging);
   park_image(&dev, image); CHECK(!image.runtime && dev.parkedImages && s.take() == "d" && !s.errors);
   release_parked_images(&dev); CHECK(!dev.parkedImages && s.take().empty() && !s.errors);
   // So it is if the CPU cannot wait. What has been reserved for it remains.
   for (const uint64_t alignment : {4096u, 65536u}) {
      CHECK(runtime_memory_create(&dev, 70000, alignment, KIND, &other) == S_OK && s.paging < s.lastPaging && s.ranges.size() <= 4); s.take();
      const size_t ranges = s.ranges.size();
      s.failing = 'W'; CHECK(runtime_destroy(other) == S_OK && s.take() == "Wd" && s.ranges.size() == ranges); s.failing = 0;
   }
   CHECK(s.ranges.size() == 4); s.ranges.erase(std::prev(s.ranges.end()));
   CHECK(gate_paging(&dev) == S_OK && s.take() == "G"); dev.stats.submission = 0;

   // If the GPU cannot, the CPU does. If nobody can, it stays like that.
   CHECK(create() == S_OK && s.take() == "ARM");
   s.failing = 'G'; s.failure = E_INVALIDARG;
   CHECK(gate_paging(&dev) == S_OK && s.take() == "GW" && !dev.pagingWanted && s.paging == s.lastPaging && !dev.stats.submission);
   CHECK(runtime_destroy(p[3]) == S_OK && create() == S_OK && s.take() == "ARM");
   const auto wait = dev.kt.pfnWaitForSynchronizationObjectFromCpuCb;
   dev.kt.pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *) APIENTRY -> HRESULT {
      s.calls += 'W'; return E_OUTOFMEMORY;
   };
   for (unsigned i = 0; i < 2; ++i) CHECK(gate_paging(&dev) == E_OUTOFMEMORY && s.take() == "GW" && dev.pagingWanted == s.lastPaging);
   s.failing = 0; CHECK(gate_paging(&dev) == S_OK && s.take() == "G" && !dev.pagingWanted);
   dev.kt.pfnWaitForSynchronizationObjectFromCpuCb = wait;

   // A device which is gone releases whoever waits. That is noticed now.
   CHECK(runtime_destroy(p[3]) == S_OK && create() == S_OK && s.take() == "ARM");
   s.paging = UINT64_MAX;
   CHECK(gate_paging(&dev) == D3DDDIERR_DEVICEREMOVED && s.take().empty() && dev.pagingWanted == s.lastPaging);
   CHECK(runtime_memory_map(p[3], &cpu) == D3DDDIERR_DEVICEREMOVED && s.take().empty());
   CHECK(runtime_destroy(p[3]) == S_OK && s.take() == "D");
   s.paging = s.lastPaging; dev.pagingWanted = UINT64_MAX;
   CHECK(gate_paging(&dev) == D3DDDIERR_DEVICEREMOVED && s.take().empty());
   dev.pagingWanted = 0;
   for (unsigned i = 0; i < 3; ++i) CHECK(runtime_destroy(p[i]) == S_OK);
   CHECK(s.blocks.empty() && s.ranges.empty() && !s.errors);
   dev.vkdev = VK_NULL_HANDLE; runtime_device_destroy(&dev);
}

void done(Device &dev)
{
   s.render = dev.submitted;
   retire(&dev);
   CHECK(trim_memory(&dev) == S_OK);
   CHECK(dev.chunks.empty() && !dev.resources && s.blocks.empty() && s.ranges.empty() && s.buffers.empty() && s.images.empty() && !s.memories);
   CHECK(!dev.unqueuedDeferredHandles && dev.deferred.empty());
   upload_destroy(&dev);
   runtime_device_destroy(&dev);
}

/* Memory of NVK's. Of a device which is gone, "out of memory" may be all that
 * comes through. The fence says what it is, and is asked only then. */
void refused_contract()
{
   for (const bool gone : {false, true})
      for (const VkResult answer : {VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_MEMORY_MAP_FAILED, VK_ERROR_DEVICE_LOST}) {
         Adapter adapter; Device dev; init(&dev, &adapter, D3D10_0_7_DDI_INTERFACE_VERSION);
         dev.ownMemory = false;
         D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
         D3D10DDI_MIPINFO mip = {65, 17, 1, 65, 17, 1};
         D3D10DDIARG_CREATERESOURCE desc = {};
         desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
         desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
         desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET;
         alignas(Resource) BYTE storage[sizeof(Resource)];
         const HRESULT expected = gone || answer == VK_ERROR_DEVICE_LOST ? D3DDDIERR_DEVICEREMOVED : E_OUTOFMEMORY;
         const bool asks = gone && answer != VK_ERROR_DEVICE_LOST;
         Slice slice, mapped;
         CHECK(slice_alloc(&dev, 2 << 20, 256, &mapped) == S_OK && s.memories == 1 && s.buffers.size() == 1);
         for (unsigned what = 0; what < 4; ++what) {
            dev.lost = S_OK; s.errors = 0; s.render = gone ? UINT64_MAX : 0;
            (what % 2 ? s.unmappable : s.refused) = answer;
            switch (what) {
            case 0: case 1: CHECK(slice_alloc(&dev, 2 << 20, 256, &slice) == expected && !slice); break;
            case 2:
               table.pfnCreateResource({&dev}, &desc, {storage}, {h<HANDLE>(1)});
               CHECK(s.error == expected);
               break;
            case 3: {
               uint8_t *const cpu = std::exchange(mapped.chunk->cpu, nullptr);
               CHECK(slice_map(&dev, mapped) == expected && !mapped.chunk->cpu);
               mapped.chunk->cpu = cpu;
               break;
            }
            }
            s.refused = s.unmappable = VK_SUCCESS;
            CHECK(s.errors == unsigned(asks) + (what == 2)); // The DDI of a resource reports what it is told, others return it.
            CHECK(FAILED(dev.lost) == (asks || (what == 2 && expected == D3DDDIERR_DEVICEREMOVED)));
            CHECK(s.memories == 1 && s.buffers.size() == 1 && s.images.empty() && dev.chunks.size() == 1 && !dev.resources && s.take().empty());
         }
         dev.lost = S_OK; s.render = 0;
         slice_release(&dev, mapped, 0);
         done(dev);
      }
}

void buffer_contract()
{
   /* Who waits for new images makes no difference here. */
   for (const bool gpu : {false, true}) for (const UINT version : {UINT(D3D9_RUNTIME_INTERFACE), UINT(D3D11_1_DDI_INTERFACE_VERSION)}) {
      Adapter adapter; Device dev; init(&dev, &adapter, version);
      dev.pagingOnGpu = gpu;
      Slice a, b, c;
      CHECK(slice_alloc(&dev, 1000, 256, &a) == S_OK && s.take() == "ARMWL");
      CHECK(slice_alloc(&dev, 2000, 256, &b) == S_OK && b.chunk == a.chunk && s.take().empty()); // One allocation for many.
      const Block &shared = block_at(a.chunk->address);
      CHECK(a.chunk->cpu == shared.cpu.data() && a.chunk->backing && !a.chunk->runtime && !a.chunk->memory);
      CHECK(b.address() == shared.address + b.offset && b.cpu() == shared.cpu.data() + b.offset && !s.memories);
      CHECK(dev.stats.nativeMemories == 1 && !dev.stats.otherMemories);
      // NVK has a name for it once one of its commands needs that.
      CHECK(!a.chunk->buffer && s.buffers.empty());
      const VkBuffer buffer = slice_buffer(&dev, a);
      CHECK(buffer && s.buffers.size() == 1 && s.buffers.begin()->second == shared.address);
      CHECK(slice_buffer(&dev, b) == buffer && s.buffers.size() == 1 && dev.stats.otherMemories == 1 && !s.errors);

      // A large one, which is in use when it is given back.
      CHECK(slice_alloc(&dev, 3 << 20, 256, &c) == S_OK && c.chunk != a.chunk && s.take() == "ARMWL");
      CHECK(slice_buffer(&dev, c) != buffer && s.buffers.size() == 2 && c.chunk->charge == 3 << 20);
      dev.submitted = 5;
      slice_release(&dev, a, 0); slice_release(&dev, b, 3); slice_release(&dev, c, 5);
      s.render = 4; retire(&dev); CHECK(trim_memory(&dev) == S_OK);
      CHECK(s.blocks.size() == 1 && s.buffers.size() == 1 && s.take() == "UD"); // The buffer went first, see pfnDeallocateCb.

      if (version == D3D11_1_DDI_INTERFACE_VERSION) { // The runtime can offer the storage of its buffers.
         Resource res; res.dev = &dev; res.hRT.handle = h<HANDLE>(7); res.size = 5000;
         CHECK(resource_slice_alloc(&res, &res.slice) == S_OK && s.take() == "ARMWL");
         RuntimeResource *own = res.slice.chunk->runtime;
         CHECK(own && !res.slice.chunk->backing && res.slice.chunk->kind == ChunkKind::Dedicated && resource_runtime(&res) == own);
         CHECK(res.slice.chunk->charge == 8192); // Whole pages count.
         std::memset(res.slice.cpu(), 0x5a, 5000);
         slice_unmap(&dev, res.slice);
         CHECK(!res.slice.chunk->cpu && runtime_offer(&dev, &own, 1, D3DDDI_OFFER_PRIORITY_NORMAL) == S_OK && s.take() == "U");
         CHECK(slice_map(&dev, res.slice) == DXGI_ERROR_INVALID_CALL && runtime_reclaim(&dev, &own, 1, nullptr) == S_OK && s.take() == "W");
         CHECK(slice_map(&dev, res.slice) == S_OK && res.slice.cpu()[4999] == 0x5a && s.take() == "L" && !s.memories);
         slice_release(&dev, res.slice, 0);
      }
      s.take();

      { // Small ones which change their place share a chunk, which is no number of pages and counts as the next one.
         Resource res; res.dev = &dev; res.hRT.handle = h<HANDLE>(8); res.size = 600;
         Slice next;
         CHECK(slice_alloc(&dev, 600, 256, &res.slice) == S_OK); s.take();
         CHECK(resource_slice_alloc(&res, &next) == S_OK && next.chunk->kind == ChunkKind::Slab && next.chunk->backing && s.take() == "ARMWL");
         CHECK(next.chunk->size == 85 * 768 && next.chunk->charge == 65536 && dev.slabBytes == 65536);
         slice_release(&dev, next, 0); slice_release(&dev, res.slice, 0);
         retire(&dev); CHECK(trim_memory(&dev) == S_OK && !dev.slabBytes); s.take();
      }

      // No memory: nothing is left, and the next one may have some.
      for (const char step : {'A', 'R', 'M', 'W', 'L'}) {
         s.failing = step; s.failure = E_OUTOFMEMORY;
         const size_t chunks = dev.chunks.size(), blocks = s.blocks.size();
         CHECK(slice_alloc(&dev, 2 << 20, 256, &a) == E_OUTOFMEMORY && !a && dev.chunks.size() == chunks && s.blocks.size() == blocks);
         s.failing = 0; CHECK(!s.errors && dev.ownMemory && !s.memories);
      }
      // On a device which is gone it is the same with all of it.
      for (const char *atOnce : {"", "RM"}) {
         const size_t chunks = dev.chunks.size(), blocks = s.blocks.size();
         const uint64_t before = std::exchange(s.paging, UINT64_MAX);
         s.atOnce = atOnce;
         CHECK(slice_alloc(&dev, 2 << 20, 256, &a) == D3DDDIERR_DEVICEREMOVED && !a && dev.chunks.size() == chunks && s.blocks.size() == blocks);
         s.atOnce = ""; s.paging = before; CHECK(!s.errors && dev.ownMemory && !s.memories);
      }
      // What cannot be undone removes the device.
      { const auto deallocate = dev.kt.pfnDeallocateCb; s.failing = 'L';
        dev.kt.pfnDeallocateCb = [](HANDLE, const D3DDDICB_DEALLOCATE *a) APIENTRY -> HRESULT { s.blocks.erase(a->HandleList[0]); return E_FAIL; };
        CHECK(slice_alloc(&dev, 2 << 20, 256, &a) == D3DDDIERR_DEVICEREMOVED && !a);
        dev.kt.pfnDeallocateCb = deallocate; s.failing = 0; }

      // NVK cannot have a name for it. Then one of its commands is missing.
      for (bool *no : {&s.noBuffer, &s.noPlace}) {
         CHECK(slice_alloc(&dev, 2 << 20, 256, &a) == S_OK);
         *no = true; const size_t before = s.buffers.size();
         CHECK(!slice_buffer(&dev, a) && s.errors == 1 && s.error == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost));
         CHECK(!a.chunk->buffer && s.buffers.size() == before);
         *no = false; dev.lost = S_OK; s.errors = 0;
         slice_release(&dev, a, 0);
      }

      // The system does not do it like that: from now on NVK does.
      s.render = dev.submitted; retire(&dev);
      CHECK(trim_memory(&dev) == S_OK && s.blocks.empty()); // What is idle would be used again.
      const uint32_t others = dev.stats.otherMemories;
      s.failing = 'M'; s.failure = E_INVALIDARG;
      CHECK(slice_alloc(&dev, 2 << 20, 256, &a) == S_OK && a.chunk->memory && a.chunk->buffer && !a.chunk->backing && !a.chunk->runtime);
      CHECK(slice_buffer(&dev, a) == a.chunk->buffer && s.memories == 1 && !dev.ownMemory && dev.stats.otherMemories == others + 1);
      s.failing = 0; s.take();
      CHECK(slice_alloc(&dev, 2 << 20, 256, &b) == S_OK && s.memories == 2 && s.take().empty() && !s.errors);
      // What NVK has mapped for the runtime it unmaps as well.
      Chunk mapped; uint8_t byte = 0;
      mapped.runtime = h<RuntimeResource *>(0x30); mapped.memory = h<VkDeviceMemory>(0x31); mapped.cpu = &byte;
      CHECK(!s.unmapped); slice_unmap(&dev, {&mapped, 0, 1}); CHECK(!mapped.cpu && s.unmapped == 1);
      slice_release(&dev, a, 0); slice_release(&dev, b, 0);
      done(dev);
   }
}

/* A command of NVK's names a buffer. If there is none, nothing comes of it and
 * the device is lost. */
void missing_buffer_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter, D3D11_1_DDI_INTERFACE_VERSION);
   D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
   Slice named, other, process;
   CHECK(slice_alloc(&dev, 2 << 20, 256, &named) == S_OK && slice_buffer(&dev, named) && slice_alloc(&dev, 2 << 20, 256, &other) == S_OK);
   ImageStorage image; image.image = h<VkImage>(0x300); image.aspects = VK_IMAGE_ASPECT_COLOR_BIT; image.layoutReady = true;
   Resource res; res.dev = &dev; res.slice = other; res.size = other.size;
   View view; view.dev = &dev; view.res = &res; view.bufferFormat = VK_FORMAT_R32_UINT; view.bufferRange = 256;
   const VkBufferImageCopy region = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {4, 4, 1}};
   const CopyRange bytes = bytes_of(other, 0, 64), texels = {(uint64_t)image.image, 0, {}, {4, 4, 1}};
   const auto record = [&](unsigned i) -> bool {
      switch (i) {
      case 0: return copy_bytes(&dev, other, 0, named, 0, 64);
      case 1: return copy_bytes(&dev, named, 0, other, 0, 64);
      case 2: return fill_bytes(&dev, other, 0, 64, 0);
      case 3: return copy_to_image(&dev, image, other, region, texels, bytes);
      case 4: return copy_from_image(&dev, other, image, region, bytes, texels);
      default: return view_get_buffer(&view) != VK_NULL_HANDLE;
      }
   };
   for (const bool none : {true, false}) for (unsigned i = 0; i < 6; ++i) {
      s.noBuffer = none; s.errors = s.named = 0;
      CHECK(record(i) == !none && s.named == !none && !other.chunk->buffer == none);
      CHECK(s.errors == none && FAILED(dev.lost) == none && (!none || s.error == D3DDDIERR_DEVICEREMOVED));
      dev.lost = S_OK;
   }
   // There never is one for what only the CPU reaches: that is the caller's mistake.
   CHECK(process_slice_alloc(&dev, 64, &process) == S_OK);
   Resource cpu, gpu; cpu.dev = gpu.dev = &dev; cpu.size = gpu.size = 64; cpu.slice = process; gpu.slice = named;
   s.named = 0;
   for (const bool reads : {false, true}) {
      s.errors = 0;
      table.pfnResourceCopy({&dev}, {reads ? &gpu : &cpu}, {reads ? &cpu : &gpu});
      CHECK(s.errors == 1 && s.error == E_INVALIDARG && SUCCEEDED(dev.lost) && !s.named && !process.chunk->buffer);
   }
   for (const Slice &slice : {named, other, process}) slice_release(&dev, slice, 0);
   dev.cmd = VK_NULL_HANDLE; dev.cmdHasWork = false; // Nothing is going to be submitted.
   done(dev);
}

void image_contract()
{
   for (const bool gpu : {false, true}) for (const UINT version : {UINT(D3D10_0_7_DDI_INTERFACE_VERSION), UINT(D3D11_1_DDI_INTERFACE_VERSION)}) {
      const bool offered = version == D3D11_1_DDI_INTERFACE_VERSION; // Each image is an allocation the runtime can offer.
      for (const uint64_t alignment : {uint64_t(4096), uint64_t(1) << 17}) {
         Adapter adapter; Device dev; init(&dev, &adapter, version);
         dev.pagingOnGpu = gpu;
         D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
         D3D10DDI_MIPINFO mip = {65, 17, 1, 65, 17, 1};
         D3D10DDIARG_CREATERESOURCE desc = {};
         desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
         desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
         desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET;
         alignas(Resource) BYTE storage[2][sizeof(Resource)];
         Resource *res[2];
         const auto create = [&](unsigned i) {
            s.take(); s.errors = 0;
            table.pfnCreateResource({&dev}, &desc, {storage[i]}, {h<HANDLE>(1 + i)});
            res[i] = reinterpret_cast<Resource *>(storage[i]);
         };
         s.alignment = alignment;
         const std::string made = std::string(alignment > 4096 ? "ARVM" : "ARM") + (gpu ? "" : "W"), gone = alignment > 4096 ? "FD" : "D";
         create(0); CHECK(!s.errors && s.take() == made && s.images.size() == 1 && !s.memories && !s.bound);
         create(1); CHECK(!s.errors && s.take() == made && s.images.size() == 2);
         // Each has one place in the list of what waits for the GPU, and one if its memory has an owner.
         CHECK(dev.deferredReserved == (offered ? 4u : 2u));
         for (const auto *r : res) {
            const ImageStorage &own = r->storage;
            CHECK(s.images.at((uintptr_t)own.image) && !own.memory && !own.writtenAllocation && !r->slice);
            CHECK(offered ? own.runtime && !own.slice : !own.runtime && own.slice && own.slice.chunk->kind == ChunkKind::Image);
         }
         CHECK(dev.stats.nativeMemories == 2 && !dev.stats.otherMemories && dev.chunks.size() == (offered ? 0u : 2u));
         CHECK(!dev.frame.chunkCreate); // That is the number of those for buffers.
         CHECK(dev.pagingWanted == (gpu ? s.lastPaging : 0) && gate_paging(&dev) == S_OK && s.take() == (gpu ? "G" : "")); s.paging = s.lastPaging;
         // The memory stays for as long as the GPU may be at work there.
         dev.submitted = 7; res[0]->storage.lastUse = 7; res[1]->storage.lastUse = 6; s.render = 6; retire(&dev);
         table.pfnDestroyResource({&dev}, {res[1]});
         CHECK(s.take() == gone && s.blocks.size() == 1 && s.images.size() == 1);
         table.pfnDestroyResource({&dev}, {res[0]});
         CHECK(s.take().empty() && s.blocks.size() == 1 && s.images.size() == 1 && !dev.resources);
         s.render = 7; retire(&dev);
         CHECK(s.take() == gone && s.blocks.empty() && s.images.empty() && !dev.unqueuedDeferredHandles && !dev.deferredReserved);

         // Without memory there is no image, but the device is as before.
         for (const char step : {'A', 'R', 'V', 'M', 'W'}) {
            if ((step == 'V' && alignment <= 4096) || (step == 'W' && gpu)) continue;
            s.failing = step; s.failure = E_OUTOFMEMORY; create(0); s.failing = 0;
            CHECK(s.errors == 1 && s.error == E_OUTOFMEMORY && SUCCEEDED(dev.lost) && !dev.resources && s.images.empty() && s.blocks.empty());
            CHECK(s.ranges.size() == (step == 'W' && alignment > 4096)); s.ranges.clear(); // see callback_contract()
            CHECK(dev.chunks.empty() && !dev.unqueuedDeferredHandles && dev.ownMemory && !s.memories && !dev.deferredReserved);
         }
         // And if the device is gone, the application hears of it at once,
         // although there may be nothing to wait for.
         for (const char *atOnce : {"", "RM"}) {
            s.paging = UINT64_MAX; s.atOnce = atOnce; create(0); s.atOnce = ""; s.paging = s.lastPaging;
            CHECK(s.errors == 1 && s.error == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost) && !dev.resources && s.images.empty() && s.blocks.empty());
            CHECK(s.ranges.empty() && dev.chunks.empty() && !dev.unqueuedDeferredHandles && !dev.pagingWanted && !s.memories && !dev.deferredReserved);
            dev.lost = S_OK;
         }
         // Nothing of it is left on the CPU's side either, and a lost device does not ask.
         { const nvk_tgd3d_native_memory need = {70000, alignment, KIND};
           Slice slice; long left = 1;
           s.failing = 'A'; s.take();
           for (unsigned i = 0; i < 3; ++i) { // The first one may make room for the list.
              const long before = program_live_allocations();
              CHECK(image_slice_alloc(&dev, need, &slice) == E_OUTOFMEMORY && !slice && s.take() == "A");
              left = program_live_allocations() - before;
           }
           s.failing = 0; CHECK(!left);
           dev.lost = E_FAIL; CHECK(image_slice_alloc(&dev, need, &slice) == E_FAIL && !slice && s.take().empty()); dev.lost = S_OK; }
         // NVK allocates for images which are more than some texels, and for
         // all of them once the system has refused to do it like this.
         if (!offered) {
            s.unusual = true; create(0); s.unusual = false;
            CHECK(!s.errors && s.take().empty() && s.memories == 1 && s.bound == 1 && dev.ownMemory && !res[0]->storage.slice);
            s.failing = 'M'; s.failure = E_INVALIDARG; create(1); s.failing = 0;
            CHECK(!s.errors && s.memories == 2 && s.bound == 2 && !dev.ownMemory && s.blocks.empty());
            CHECK(res[0]->storage.memory && res[1]->storage.memory && dev.stats.otherMemories == 2);
            for (auto *r : res) table.pfnDestroyResource({&dev}, {r});
         }
         done(dev);
      }
   }
}
}

void memory_contracts()
{
   usable_contract();
   callback_contract();
   gone_contract();
   whole_contract();
   crooked_contract();
   refused_contract();
   paging_contract();
   buffer_contract();
   missing_buffer_contract();
   image_contract();
   std::puts("PASS: buffers and images in memory of tgd3d's own: order and arguments of the callbacks, one wait of the CPU's or the GPU's, "
             "every failure, a device which is gone, what NVK gets a name for and when, memory in use, NVK's memory where that is needed and "
             "what it says when there is none "
             "(CPU control)");
}
