/* SPDX-License-Identifier: MIT
 * Production private-allocation and DXGI offer/reclaim code with CPU runtime
 * and Vulkan substitutes. No real device, GPU or display is accessed.
 */
#include "tgd3d.h"
#include <d3d9.h>
#include "nouveau/vulkan/nvkmd/windows/allocation_abi.h"
#include "vulkan/util/vk_internal_exts.h"
#include "vulkan/util/vk_wsi_win32_memory.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <type_traits>
#include <utility>

using namespace tgd3d;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)
namespace {
template<typename T> T h(uintptr_t v) { return (T)v; }
template<typename T> struct Stub;
template<typename R, typename... A> struct Stub<R(VKAPI_PTR *)(A...)> {
   static R VKAPI_CALL call(A...) { if constexpr (!std::is_void_v<R>) return R{}; }
};
struct Allocation {
   std::vector<BYTE> cpu, old;
   bool offered = false;
   bool resident = false;
};
struct Memory {
   const wsi_win32_memory *owner;
   uint64_t address, extra = 0;
   bool mapped = false;
};
struct State {
   std::map<UINT, Allocation> allocations;
   std::map<uintptr_t, Memory> memory;
   std::map<uintptr_t, uint64_t> buffers;
   std::map<uintptr_t, std::vector<BYTE>> pooled; // memory of the driver itself, not the runtime's
   UINT pooledAllocations = 0;
   bool failPooled = false, failImport = false;
   UINT nextAllocation = 0x500, nextMemory = 0x100, nextBuffer = 0x700, nextView = 0x900;
   UINT offers = 0, reclaims = 0, deallocations = 0, pagingWaits = 0, renderWaits = 0;
   UINT locks = 0, unlocks = 0, unmaps = 0, kinds = 0, errors = 0;
   UINT residents = 0, evictions = 0;
   UINT residencyAttempts = 0, finalResidencyAttempts = 0;
   std::vector<uint64_t> residencyTrims;
   size_t nextResidencyTrim = 0;
   bool failResidency = false;
   uint64_t evictionBudget = 0;
   uint64_t paging = 0, nextPaging = 0, render = 0;
   bool failPaging = false;
   bool failMap = false;
   UINT discard = 0;
   HRESULT offerResult = S_OK;
   HRESULT evictResult = S_OK;
   std::vector<int> order;
} s;

void init(Device *dev, Adapter *adapter)
{
   s = {};
   dev->adapter = adapter; dev->nvk = true; dev->interfaceVersion = D3DWDDM1_3_DDI_INTERFACE_VERSION;
   dev->caps = &adapter->vk.caps; adapter->luid = 0x112233;
   adapter->vk.caps.memory.memoryTypeCount = 1;
   adapter->vk.caps.memory.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   dev->hRTDevice.handle = h<HANDLE>(0x1000); dev->vkdev = h<VkDevice>(1); dev->queue = h<VkQueue>(2);
   dev->fence = h<VkSemaphore>(3); dev->ingress = h<VkSemaphore>(4);
   dev->runtimeFence = 0x90; dev->runtimeIngress = 0x91; dev->cmdPool = h<VkCommandPool>(5);
   dev->um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY { ++s.errors; };
#define X(n) dev->vk.n = Stub<PFN_vk##n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   auto &cb = dev->kt;
   cb.pfnCreateContextVirtualCb = [](HANDLE d, D3DDDICB_CREATECONTEXTVIRTUAL *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000)); a->hContext = h<HANDLE>(0x2000); return S_OK;
   };
   cb.pfnDestroyContextCb = [](HANDLE, const D3DDDICB_DESTROYCONTEXT *) APIENTRY -> HRESULT { return S_OK; };
   cb.pfnCreatePagingQueueCb = [](HANDLE, D3DDDICB_CREATEPAGINGQUEUE *a) APIENTRY -> HRESULT {
      a->hPagingQueue = 0x40; a->hSyncObject = 0x41; a->FenceValueCPUVirtualAddress = &s.paging; return S_OK;
   };
   cb.pfnDestroyPagingQueueCb = [](HANDLE, const D3DDDI_DESTROYPAGINGQUEUE *) APIENTRY -> HRESULT { return S_OK; };
   cb.pfnAllocateCb = [](HANDLE d, D3DDDICB_ALLOCATE *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && !a->hResource && !a->pPrivateDriverData &&
            !a->PrivateDriverDataSize && a->NumAllocations == 1);
      auto &info = a->pAllocationInfo2[0];
      CHECK(info.PrivateDriverDataSize == sizeof(tg_gpu_allocation_request));
      const auto *r = static_cast<const tg_gpu_allocation_request *>(info.pPrivateDriverData);
      CHECK(r->version == TG_GPU_ALLOCATION_ABI && r->flags == TG_GPU_ALLOCATION_CPU_VISIBLE &&
            r->bytes && !(r->bytes & 4095));
      info.hAllocation = ++s.nextAllocation; s.allocations[info.hAllocation].cpu.resize(r->bytes);
      return S_OK;
   };
   cb.pfnDeallocateCb = [](HANDLE d, const D3DDDICB_DEALLOCATE *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && !a->hResource && a->NumAllocations == 1 && a->HandleList);
      for (const auto &m : s.memory) CHECK(m.second.owner->allocation != a->HandleList[0]);
      CHECK(s.allocations.erase(a->HandleList[0]) == 1); ++s.deallocations; return S_OK;
   };
   cb.pfnMakeResidentCb = [](HANDLE, D3DDDI_MAKERESIDENT *a) APIENTRY -> HRESULT {
      CHECK(a->hPagingQueue == 0x40 && a->NumAllocations == 1 && s.allocations.count(a->AllocationList[0]));
      auto &allocation = s.allocations.at(a->AllocationList[0]);
      CHECK(!allocation.resident && !a->Flags.MustSucceed && !a->Flags.Reserved);
      ++s.residencyAttempts; s.finalResidencyAttempts += a->Flags.CantTrimFurther;
      if (s.failResidency || s.nextResidencyTrim < s.residencyTrims.size()) {
         a->NumBytesToTrim = s.failResidency ? 4096 : s.residencyTrims[s.nextResidencyTrim++];
         return E_OUTOFMEMORY; // atomic failure: no residency reference acquired
      }
      allocation.resident = true; ++s.residents;
      a->PagingFenceValue = ++s.nextPaging; return E_PENDING;
   };
   cb.pfnEvictCb = [](HANDLE d, D3DDDICB_EVICT *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && a->NumAllocations == 1 && !a->Flags.Value);
      auto &allocation = s.allocations.at(a->AllocationList[0]);
      CHECK(allocation.resident && !allocation.offered);
      if (FAILED(s.evictResult)) return s.evictResult;
      allocation.resident = false; ++s.evictions;
      a->NumBytesToTrim = s.evictionBudget; return S_OK;
   };
   cb.pfnWaitForSynchronizationObjectFromCpuCb = [](HANDLE,
      const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *a) APIENTRY -> HRESULT {
      CHECK(a->ObjectCount == 1 && a->ObjectHandleArray[0] == 0x41); ++s.pagingWaits;
      if (s.failPaging) { s.failPaging = false; return E_FAIL; }
      s.paging = a->FenceValueArray[0]; return S_OK;
   };
   cb.pfnMapGpuVirtualAddressCb = [](HANDLE, D3DDDI_MAPGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
      CHECK(a->hPagingQueue == 0x40 && s.allocations.count(a->hAllocation) && a->Protection.Write);
      CHECK(a->DriverProtection == 0 || a->DriverProtection == 0xfe);
      s.kinds += a->DriverProtection != 0;
      a->VirtualAddress = a->BaseAddress; a->PagingFenceValue = ++s.nextPaging; return E_PENDING;
   };
   cb.pfnFreeGpuVirtualAddressCb = [](HANDLE, const D3DDDICB_FREEGPUVIRTUALADDRESS *a) APIENTRY -> HRESULT {
      CHECK(a->BaseAddress && a->Size && !(a->Size & 4095)); return S_OK;
   };
   cb.pfnLock2Cb = [](HANDLE, D3DDDICB_LOCK2 *a) APIENTRY -> HRESULT {
      auto &block = s.allocations.at(a->hAllocation); CHECK(!block.offered);
      a->pData = block.cpu.data(); ++s.locks; return S_OK;
   };
   cb.pfnUnlock2Cb = [](HANDLE, const D3DDDICB_UNLOCK2 *a) APIENTRY -> HRESULT {
      CHECK(s.allocations.count(a->hAllocation)); ++s.unlocks; return S_OK;
   };
   cb.pfnSignalSynchronizationObjectFromGpuCb = [](HANDLE,
      const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *a) APIENTRY -> HRESULT {
      CHECK(a->hContext == h<HANDLE>(0x2000) && a->ObjectHandleArray[0] == 0x91);
      s.order.push_back(1); return S_OK;
   };
   cb.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE,
      const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *a) APIENTRY -> HRESULT {
      CHECK(a->hContext == h<HANDLE>(0x2000) && a->ObjectHandleArray[0] == 0x90);
      s.order.push_back(3); return S_OK;
   };
   cb.pfnOfferAllocationsCb = [](HANDLE d, const D3DDDICB_OFFERALLOCATIONS *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && !a->pResources && a->NumAllocations);
      s.order.push_back(4); ++s.offers;
      for (UINT i = 0; i < a->NumAllocations; ++i) {
         for (UINT j = 0; j < i; ++j) CHECK(a->HandleList[j] != a->HandleList[i]);
         for (const auto &m : s.memory)
            if (m.second.owner->allocation == a->HandleList[i]) CHECK(!m.second.mapped);
      }
      if (FAILED(s.offerResult)) return s.offerResult;
      for (UINT i = 0; i < a->NumAllocations; ++i) s.allocations.at(a->HandleList[i]).offered = true;
      return S_OK;
   };
   cb.pfnReclaimAllocations2Cb = [](HANDLE, D3DDDICB_RECLAIMALLOCATIONS2 *a) APIENTRY -> HRESULT {
      CHECK(a->PagingQueue == 0x40 && !a->pResources && a->pDiscarded); ++s.reclaims;
      for (UINT i = 0; i < a->NumAllocations; ++i) {
         auto &block = s.allocations.at(a->HandleList[i]); CHECK(block.offered);
         for (UINT j = 0; j < i; ++j) CHECK(a->HandleList[i] != a->HandleList[j]);
         a->pDiscarded[i] = a->HandleList[i] == s.discard;
         if (a->pDiscarded[i]) {
            CHECK(s.render); // discard case runs only after this fixture completed its render work
            block.old = std::move(block.cpu); block.cpu.assign(block.old.size(), 0xcd);
         }
         block.offered = false;
      }
      a->PagingFenceValue = ++s.nextPaging; return E_PENDING;
   };
   dev->vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *a, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
      *out = h<VkBuffer>(++s.nextBuffer); s.buffers[(uintptr_t)*out] = a->size; return VK_SUCCESS;
   };
   dev->vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer b, VkMemoryRequirements *a) VKAPI_CALL {
      *a = {s.buffers.at((uintptr_t)b), 4096, 1};
   };
   dev->vk.CreateImage = [](VkDevice, const VkImageCreateInfo *a, const VkAllocationCallbacks *, VkImage *out) VKAPI_CALL {
      CHECK(a->tiling == VK_IMAGE_TILING_OPTIMAL && a->initialLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
            a->extent.width == 65 && a->extent.height == 17);
      *out = h<VkImage>(0x800); return VK_SUCCESS;
   };
   dev->vk.GetImageMemoryRequirements = [](VkDevice, VkImage, VkMemoryRequirements *a) VKAPI_CALL { *a = {16384, 4096, 1}; };
   dev->vk.AllocateMemory = [](VkDevice, const VkMemoryAllocateInfo *a, const VkAllocationCallbacks *, VkDeviceMemory *out) VKAPI_CALL {
      auto *import = static_cast<const wsi_memory_allocate_info *>(a->pNext);
      if (!import) {
         if (s.failPooled) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
         *out = h<VkDeviceMemory>(++s.nextMemory); ++s.pooledAllocations;
         s.pooled[(uintptr_t)*out].resize(a->allocationSize); return VK_SUCCESS;
      }
      CHECK(import->sType == VK_STRUCTURE_TYPE_WSI_MEMORY_ALLOCATE_INFO_MESA);
      const auto *owner = import->win32_memory;
      CHECK(owner && owner->adapter_luid == 0x112233 && a->allocationSize <= owner->size);
      if (s.failImport) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      *out = h<VkDeviceMemory>(++s.nextMemory);
      const uint64_t address = 0x100000 + ((uint64_t)s.nextMemory << 18);
      owner->retain(owner->context);
      s.memory.emplace((uintptr_t)*out, Memory{owner, address});
      CHECK(owner->map_gpu(owner->context, address, 0, owner->size, 0, false, address, owner->size) == VK_SUCCESS);
      *import->win32_imported = true; return VK_SUCCESS;
   };
   dev->vk.BindImageMemory = [](VkDevice, VkImage, VkDeviceMemory memory, VkDeviceSize) VKAPI_CALL {
      auto &m = s.memory.at((uintptr_t)memory); m.extra = m.address + 0x20000;
      CHECK(m.owner->map_gpu(m.owner->context, m.extra, 0, m.owner->size,
         0xfe, false, m.extra, m.owner->size) == VK_SUCCESS);
      return VK_SUCCESS;
   };
   dev->vk.MapMemory = [](VkDevice, VkDeviceMemory memory, VkDeviceSize, VkDeviceSize, VkMemoryMapFlags, void **cpu) VKAPI_CALL {
      if (auto own = s.pooled.find((uintptr_t)memory); own != s.pooled.end()) { *cpu = own->second.data(); return VK_SUCCESS; }
      auto &m = s.memory.at((uintptr_t)memory); CHECK(!m.mapped);
      if (s.failMap) { s.failMap = false; return VK_ERROR_MEMORY_MAP_FAILED; }
      VkResult result = m.owner->map_cpu(m.owner->context, cpu);
      m.mapped = result == VK_SUCCESS; return result;
   };
   dev->vk.UnmapMemory = [](VkDevice, VkDeviceMemory memory) VKAPI_CALL {
      auto &m = s.memory.at((uintptr_t)memory); CHECK(m.mapped);
      m.owner->unmap_cpu(m.owner->context); m.mapped = false; ++s.unmaps;
   };
   dev->vk.FreeMemory = [](VkDevice, VkDeviceMemory memory, const VkAllocationCallbacks *) VKAPI_CALL {
      if (s.pooled.erase((uintptr_t)memory)) return;
      auto m = s.memory.at((uintptr_t)memory);
      CHECK(m.owner->free_gpu(m.owner->context, m.address, m.owner->size) == VK_SUCCESS);
      if (m.extra) CHECK(m.owner->free_gpu(m.owner->context, m.extra, m.owner->size) == VK_SUCCESS);
      if (m.mapped) m.owner->unmap_cpu(m.owner->context);
      s.memory.erase((uintptr_t)memory); m.owner->release(m.owner->context);
   };
   dev->vk.DestroyBuffer = [](VkDevice, VkBuffer b, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(s.buffers.erase((uintptr_t)b) == 1); };
   dev->vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *v) VKAPI_CALL { *v = s.render; return VK_SUCCESS; };
   dev->vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *c) VKAPI_CALL {
      *c = h<VkCommandBuffer>(0x900); return VK_SUCCESS;
   };
   dev->vk.QueueSubmit2 = [](VkQueue, UINT count, const VkSubmitInfo2 *info, VkFence) VKAPI_CALL {
      CHECK(count == 1 && info->signalSemaphoreInfoCount == 1); s.order.push_back(2); return VK_SUCCESS;
   };
   dev->vk.WaitSemaphores = [](VkDevice, const VkSemaphoreWaitInfo *, uint64_t) VKAPI_CALL {
      ++s.renderWaits; CHECK(false); return VK_TIMEOUT;
   };
   CHECK(runtime_device_create(dev) == S_OK);
}

static void trim_contracts()
{
   Adapter adapter; Device dev; init(&dev, &adapter);
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   DXGI1_4_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_presentation14(&dxgi);
   alignas(Resource) BYTE storage[3][sizeof(Resource)];
   Resource *res[3];
   D3D10DDI_MIPINFO mip = {256,1,1,256,1,1};
   D3D11DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
   desc.Usage = D3D10_DDI_USAGE_DYNAMIC; desc.BindFlags = D3D10_DDI_BIND_VERTEX_BUFFER;
   desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   for (UINT i = 0; i < 3; ++i) {
      res[i] = reinterpret_cast<Resource *>(storage[i]);
      table.pfnCreateResource({&dev}, &desc, {res[i]}, {h<HANDLE>(i+1)});
   }
   CHECK(!s.errors && dev.resources == res[2] && s.residents == 3);
   res[2]->primary = true; // a rendering fence cannot decide scanout lifetime
   res[1]->sliceLastUse = 2; dev.submitted = 2; s.render = 1;
   DXGI_DDI_ARG_TRIMRESIDENCYSET trim = {};
   trim.hDevice = (DXGI_DDI_HDEVICE)&dev; trim.TrimFlags.RestartPeriodicTrim = 1;
   CHECK(dxgi.pfnTrimResidencySet(&trim) == S_OK && !s.evictions && dev.periodicTrimSequence == 1);
   trim.TrimFlags.Value = 0; trim.TrimFlags.PeriodicTrim = 1;
   CHECK(dxgi.pfnTrimResidencySet(&trim) == S_OK && s.evictions == 1 && !s.renderWaits);
   CHECK(dxgi.pfnTrimResidencySet(&trim) == S_OK && s.evictions == 1); // balanced reference
   CHECK(!s.allocations.at(runtime_allocation(resource_runtime(res[0]))).resident);
   CHECK(cmd_begin(&dev)); buffer_use(&dev, res[0]);
   const UINT paging = s.pagingWaits;
   CHECK(flush(&dev, false) == S_OK && dev.submitted == 3 && s.render == 1 &&
         s.residents == 4 && s.pagingWaits > paging && !s.renderWaits && !s.deallocations);
   s.render = 3;
   trim.TrimFlags.Value = 0; trim.TrimFlags.TrimToBudget = 1; trim.NumBytesToTrim = 4096;
   CHECK(dxgi.pfnTrimResidencySet(&trim) == S_OK && s.evictions == 2);
   // A failed paging wait may be retried without incrementing MakeResident's refcount twice.
   s.failPaging = true;
   CHECK(runtime_make_resident(&dev, resource_runtime(res[1])) == E_FAIL && s.residents == 5);
   CHECK(runtime_make_resident(&dev, resource_runtime(res[1])) == S_OK && s.residents == 5 && s.render == 3);
   // Eviction failure keeps residency and contents; an idle retry can succeed.
   s.evictResult = E_OUTOFMEMORY;
   CHECK(dxgi.pfnTrimResidencySet(&trim) == E_OUTOFMEMORY && s.evictions == 2);
   s.evictResult = S_OK;
   CHECK(dxgi.pfnTrimResidencySet(&trim) == S_OK && s.evictions == 3);
   // Destroy-before-submit restores the old backing, then retires it only after GPU completion.
   CHECK(cmd_begin(&dev)); buffer_use(&dev, res[1]);
   table.pfnDestroyResource({&dev}, {res[1]});
   CHECK(s.residents == 6 && !s.deallocations && dev.resources->next == res[0]);
   CHECK(flush(&dev, false) == S_OK && dev.submitted == 4 && s.render == 3);
   CHECK(!s.deallocations);
   s.render = 4; retire(&dev); CHECK(s.deallocations == 1);
   trim.TrimFlags.PeriodicTrim = trim.TrimFlags.RestartPeriodicTrim = 1;
   CHECK(dxgi.pfnTrimResidencySet(&trim) == E_INVALIDARG);
   table.pfnDestroyResource({&dev}, {res[0]}); table.pfnDestroyResource({&dev}, {res[2]});
   CHECK(!dev.resources && s.allocations.empty() && s.memory.empty() && !s.errors && !s.renderWaits);
   CHECK(table.pfnFlush({&dev}, D3DWDDM1_3DDI_TRIM_MEMORY | 0x1000)); // unknown flag conservatively flushes
   CHECK(dev.freePools.empty() && dev.freeCommands.empty());
   cmd_destroy(&dev); runtime_device_destroy(&dev);
   std::puts("PASS: periodic/budget Trim evicts only completed idle backing, preserves scanout and in-flight memory, restores paging before GPU use, balances retry references and handles destroy-before-submit (CPU control)");
}

/* A submission makes exactly those evicted allocations resident again which it
 * uses, however many others are evicted or resident. */
static void residency_use_contracts()
{
   for (unsigned failure = 0; failure < 3; ++failure) {
      Adapter adapter; Device dev; init(&dev, &adapter); dev.resourceSliceReusePolicy = 1;
      D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
      DXGI1_4_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_presentation14(&dxgi);
      constexpr UINT count = 7, image = count - 1;
      alignas(Resource) BYTE storage[count][sizeof(Resource)];
      Resource *res[count];
      D3D10DDI_MIPINFO mip = {256,1,1,256,1,1};
      D3D11DDIARG_CREATERESOURCE desc = {};
      desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
      desc.Usage = D3D10_DDI_USAGE_DYNAMIC; desc.BindFlags = D3D10_DDI_BIND_VERTEX_BUFFER;
      desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
      for (UINT i = 0; i < count; ++i) {
         res[i] = reinterpret_cast<Resource *>(storage[i]);
         if (i == image) {
            mip = {65,17,1,65,17,1}; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; desc.Usage = D3D10_DDI_USAGE_DEFAULT;
            desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET;
         }
         table.pfnCreateResource({&dev}, &desc, {res[i]}, {h<HANDLE>(i+1)});
      }
      CHECK(!s.errors && s.residents == count);
      auto resident = [&](const Resource *r) { return s.allocations.at(runtime_allocation(resource_runtime(r))).resident; };
      auto submit = [&](UINT restored) {
         const UINT attempts = s.residencyAttempts;
         CHECK(flush(&dev, false) == S_OK && s.residencyAttempts == attempts + restored && !dev.usedAbsent);
         s.render = dev.submitted;
      };
      // Uses are not looked at before anything was evicted or offered.
      CHECK(cmd_begin(&dev));
      for (UINT i = 0; i < image; ++i) buffer_use(&dev, res[i], i & 1);
      image_use(&dev, res[image]->storage, false); CHECK(res[image]->storage.layoutReady);
      submit(0);
      CHECK(cmd_begin(&dev));
      image_read(&dev, res[image]->storage); CHECK(res[image]->storage.lastUse == 2);
      CHECK(!dev.residencyChanged && !dev.usedAbsent);
      submit(0);
      for (UINT i = 0; i < image; ++i) CHECK(res[i]->sliceLastUse == 1 && res[i]->sliceLastWrite == (i & 1));
      auto evict = [&](UINT expected) {
         DXGI_DDI_ARG_TRIMRESIDENCYSET trim = {};
         trim.hDevice = (DXGI_DDI_HDEVICE)&dev; trim.TrimFlags.TrimToBudget = 1; trim.NumBytesToTrim = UINT64_MAX;
         const UINT before = s.evictions;
         CHECK(dxgi.pfnTrimResidencySet(&trim) == S_OK && s.evictions == before + expected);
      };
      evict(count); CHECK(dev.residencyChanged);
      // A copy uses two of them, no matter how often.
      table.pfnResourceCopy({&dev}, {res[0]}, {res[1]});
      table.pfnResourceCopy({&dev}, {res[0]}, {res[1]});
      evict(0); // nothing evicts what the recording uses
      submit(2);
      for (UINT i = 0; i < count; ++i) CHECK(resident(res[i]) == (i < 2));
      // Resident ones are not listed, an evicted one is, and only once.
      CHECK(cmd_begin(&dev));
      buffer_use(&dev, res[0]); CHECK(!dev.usedAbsent);
      buffer_use(&dev, res[2]); CHECK(dev.usedAbsent == resource_runtime(res[2]));
      if (failure) image_use(&dev, res[image]->storage, true);
      else image_read(&dev, res[image]->storage);
      CHECK(dev.usedAbsent == res[image]->storage.runtime && res[image]->storage.lastUse == dev.recordingSeq());
      buffer_use(&dev, res[2], true); buffer_use(&dev, res[1]);
      CHECK(!resident(res[2]) && !resident(res[image]));
      ResidencyRestore restore = {99, 99};
      const UINT attempts = s.residencyAttempts, paging = s.pagingWaits;
      CHECK(prepare_resource_residency(&dev, &restore) == S_OK && restore.allocations == 2);
      CHECK(s.residencyAttempts == attempts + 2 && s.pagingWaits > paging && !dev.usedAbsent);
      CHECK(prepare_resource_residency(&dev, &restore) == S_OK && !restore.allocations && !restore.ticks);
      submit(0);
      CHECK(resident(res[2]) && resident(res[image]) && !resident(res[3]));
      // Storage which is replaced after its use is restored too.
      CHECK(cmd_begin(&dev)); buffer_use(&dev, res[3]);
      RuntimeResource *old = resource_runtime(res[3]);
      const D3DKMT_HANDLE backing = runtime_allocation(old);
      D3D10DDI_MAPPED_SUBRESOURCE mapped = {};
      table.pfnDynamicIABufferMapDiscard({&dev}, {res[3]}, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &mapped);
      table.pfnDynamicIABufferUnmap({&dev}, {res[3]}, 0);
      CHECK(mapped.pData && resource_runtime(res[3]) != old && s.allocations.at(backing).resident);
      submit(0);
      retire(&dev); CHECK(!s.allocations.count(backing) && !s.errors && !s.renderWaits);
      if (failure == 1) {
         // Backing which cannot be restored removes the device instead of being used without it.
         CHECK(cmd_begin(&dev)); buffer_use(&dev, res[4]); buffer_use(&dev, res[5]);
         s.failPaging = true; s.order.clear();
         CHECK(FAILED(flush(&dev, false)) && FAILED(dev.lost) && s.order.empty() && dev.usedAbsent);
      } else if (failure == 2) {
         // So does a use of offered backing, which needs a reclaim.
         DXGI_DDI_HRESOURCE offered[] = {(DXGI_DDI_HRESOURCE)res[0]};
         DXGI_DDI_ARG_OFFERRESOURCES offer = {(DXGI_DDI_HDEVICE)&dev, offered, 1, D3DDDI_OFFER_PRIORITY_NORMAL};
         CHECK(dxgi.pfnOfferResources(&offer) == S_OK && cmd_begin(&dev) && !dev.usedAbsent);
         buffer_use(&dev, res[1]); CHECK(!dev.usedAbsent);
         buffer_use(&dev, res[0]); CHECK(dev.usedAbsent == resource_runtime(res[0]));
         s.order.clear();
         CHECK(FAILED(flush(&dev, false)) && FAILED(dev.lost) && s.order.empty());
      }
      // The list never names an allocation which is gone.
      for (auto *r : res) {
         table.pfnDestroyResource({&dev}, {r});
         if (dev.usedAbsent) CHECK(s.allocations.count(runtime_allocation(dev.usedAbsent)));
      }
      dev.lost = S_OK; dev.submitted = s.render; retire(&dev, true);
      CHECK(!dev.usedAbsent && !dev.resources && s.allocations.empty() && s.memory.empty() && !s.renderWaits);
      upload_destroy(&dev); cmd_destroy(&dev); runtime_device_destroy(&dev);
   }
   std::puts("PASS: a submission restores exactly the evicted allocations it uses, including replaced ones, and fails on offered or unrestorable backing (CPU control)");
}

/* A buffer whose contents are replaced while the GPU may use them moves from
 * its runtime allocation into storage pooled by the driver. */
static void buffer_rename_contracts()
{
   Adapter adapter; Device dev; init(&dev, &adapter); dev.resourceSliceReusePolicy = 1;
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   DXGI1_3_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_presentation13(&dxgi);
   alignas(Resource) BYTE storage[4][sizeof(Resource)];
   auto *a = reinterpret_cast<Resource *>(storage[0]), *b = reinterpret_cast<Resource *>(storage[1]);
   auto *c = reinterpret_cast<Resource *>(storage[2]), *d = reinterpret_cast<Resource *>(storage[3]);
   D3D11DDIARG_CREATERESOURCE desc = {};
   desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
   desc.Usage = D3D10_DDI_USAGE_DYNAMIC; desc.BindFlags = D3D10_DDI_BIND_VERTEX_BUFFER;
   desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   auto create = [&](Resource *res, UINT size) {
      D3D10DDI_MIPINFO mip = {size,1,1,size,1,1};
      desc.pMipInfoList = &mip;
      table.pfnCreateResource({&dev}, &desc, {res}, {h<HANDLE>(1)});
      CHECK(!s.errors && res->slice.chunk->runtime && res->slice.chunk->kind == ChunkKind::Dedicated);
   };
   // The runtime chooses the entry by what the buffer is for. All do the same.
   const decltype(table.pfnResourceMap) maps[2][4] = {
      {table.pfnDynamicIABufferMapNoOverwrite, table.pfnDynamicConstantBufferMapNoOverwrite, table.pfnResourceMap,
       table.pfnDynamicIABufferMapNoOverwrite},
      {table.pfnDynamicIABufferMapDiscard, table.pfnDynamicConstantBufferMapDiscard, table.pfnDynamicResourceMapDiscard,
       table.pfnResourceMap}};
   const decltype(table.pfnResourceUnmap) unmaps[4] = {
      table.pfnDynamicIABufferUnmap, table.pfnDynamicConstantBufferUnmap, table.pfnDynamicResourceUnmap, table.pfnResourceUnmap};
   UINT entry = 0;
   auto map = [&](Resource *res, bool discard) {
      D3D10DDI_MAPPED_SUBRESOURCE result = {&entry, 77, 77};
      const UINT way = entry++ % 4;
      maps[discard][way]({&dev}, {res}, 0, discard ? D3D10_DDI_MAP_WRITE_DISCARD : D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &result);
      if (!result.pData) { CHECK(!result.RowPitch && !result.DepthPitch && !res->bufferMapped); return static_cast<BYTE *>(nullptr); }
      CHECK(res->bufferMapped && result.RowPitch == res->size && result.DepthPitch == res->size);
      unmaps[way]({&dev}, {res}, 0); CHECK(!res->bufferMapped);
      return static_cast<BYTE *>(result.pData);
   };
   // Neither of them maps the buffer or changes anything about it.
   auto refused = [&](Resource *res) {
      const Slice still = res->slice; const UINT renames = dev.renames;
      for (UINT i = 0; i < 8; ++i) {
         CHECK(!map(res, i / 4) && s.errors == 1); s.errors = 0;
         CHECK(res->slice.chunk == still.chunk && res->slice.offset == still.offset && dev.renames == renames);
      }
      return true;
   };
   create(a, 256); create(b, 200); create(c, 256);
   CHECK(s.allocations.size() == 3 && s.pooled.empty());
   // Nothing uses the buffer, so its storage stays.
   BYTE *home = a->slice.cpu();
   CHECK(map(a, true) == home && a->slice.chunk->runtime && !dev.renames);
   std::memset(home, 0x35, 256);
   // The GPU still reads the old contents. Only its completion frees them.
   dev.submitted = 1; a->sliceLastUse = 1;
   BYTE *fresh = map(a, true);
   CHECK(fresh && fresh != home && !a->slice.chunk->runtime && a->slice.chunk->kind == ChunkKind::Slab);
   CHECK(!a->sliceLastUse && home[0] == 0x35 && home[255] == 0x35 && s.pooledAllocations == 1);
   retire(&dev); CHECK(!s.deallocations && s.allocations.size() == 3);
   s.render = 1; retire(&dev);
   CHECK(s.deallocations == 1 && s.allocations.size() == 2 && !resource_runtime(a) && resource_runtime(b));
   // An entry does what the mode says, whatever it is called.
   for (UINT i = 0; i < 8; ++i) for (const bool discard : {false, true}) {
      D3D10DDI_MAPPED_SUBRESOURCE result = {}; BYTE *before = a->slice.cpu(); a->sliceLastUse = ++dev.submitted;
      maps[i / 4][i % 4]({&dev}, {a}, 0, discard ? D3D10_DDI_MAP_WRITE_DISCARD : D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &result);
      CHECK(result.pData == a->slice.cpu() && (result.pData != before) == discard && a->bufferMapped && !s.errors);
      unmaps[i % 4]({&dev}, {a}, 0); s.render = dev.submitted; retire(&dev);
   }
   dev.renames = 1;
   // From here on it costs no allocation. Two buffers share a slab, every
   // generation keeps its bytes while it is in use, slots are used again.
   struct Generation { BYTE *cpu; BYTE value; uint64_t seq; };
   std::vector<Generation> pending;
   for (UINT i = 0; i < 600; ++i) {
      Resource *res = i & 1 ? b : a;
      BYTE *old = map(res, false);
      CHECK(old == res->slice.cpu()); std::memset(old, BYTE(i), res->size);
      res->sliceLastUse = ++dev.submitted;
      pending.push_back({old, BYTE(i), dev.submitted});
      s.render = dev.submitted - 1 - i % 5;
      if (!(i % 3)) retire(&dev);
      BYTE *next = map(res, true);
      for (auto it = pending.begin(); it != pending.end();) {
         if (it->seq <= s.render) { it = pending.erase(it); continue; }
         CHECK(it->cpu != next && it->cpu[0] == it->value && it->cpu[199] == it->value); ++it;
      }
   }
   CHECK(s.pooledAllocations == 1 && dev.renames == 601 && dev.renameAllocations == 1 && !s.errors);
   s.render = dev.submitted; retire(&dev);
   CHECK(!resource_runtime(b) && s.allocations.size() == 1 && a->slice.chunk == b->slice.chunk && a->slice.chunk->live == 2);
   // All of these end with a slot for the buffer, whichever way they take.
   auto update = [&](Resource *res, UINT begin, UINT end, BYTE value) {
      std::vector<BYTE> bytes(end - begin, value);
      const D3D10_DDI_BOX box = {LONG(begin), 0, 0, LONG(end), 1, 1};
      table.pfnResourceUpdateSubresourceUP({&dev}, {res}, 0, begin || end != res->size ? &box : nullptr, bytes.data(), end - begin, end - begin, 0);
   };
   for (const bool atHand : {true, false}) for (UINT way = 0; way < 4; ++way) {
      std::vector<Slice> taken; // Leaves no slot in the slabs there are.
      while (!atHand && dev.slabs[a->slice.chunk->slabClass].partial.first) {
         taken.emplace_back(); CHECK(resource_slice_alloc(a, &taken.back()) == S_OK);
      }
      BYTE *before = a->slice.cpu(); std::memset(before, 0x21, 256);
      const UINT renames = dev.renames, allocations = s.pooledAllocations;
      if (way) a->sliceLastUse = ++dev.submitted; // Else nothing uses it.
      if (way == 3) { a->sliceLastWrite = a->sliceLastUse; a->sliceLastUse = 0; }
      if (way < 2 || way == 3) { CHECK(map(a, true)); std::memset(a->slice.cpu(), 0x43, 256); }
      else update(a, 0, 256, 0x43);
      CHECK((a->slice.cpu() == before) == !way && a->slice.cpu()[0] == 0x43 && a->slice.cpu()[255] == 0x43);
      CHECK(!way || (before[0] == 0x21 && before[255] == 0x21 && !a->sliceLastUse && !a->sliceLastWrite));
      CHECK(dev.renames == renames + !!way && s.pooledAllocations - allocations <= UINT(way && !atHand) && !s.errors);
      for (auto slice : taken) slice_release(&dev, slice, 0);
      s.render = dev.submitted; retire(&dev);
   }
   a->sliceLastUse = ++dev.submitted; BYTE *part = a->slice.cpu(); std::memset(part, 0x11, 256);
   update(a, 16, 32, 0x22); // The rest of the contents goes along.
   CHECK(a->slice.cpu() != part && a->slice.cpu()[15] == 0x11 && a->slice.cpu()[16] == 0x22 && a->slice.cpu()[31] == 0x22);
   CHECK(a->slice.cpu()[32] == 0x11 && a->slice.cpu()[255] == 0x11 && part[16] == 0x11 && !s.errors);
   s.render = dev.submitted; retire(&dev);
   // A device which is gone maps nothing and exchanges nothing.
   dev.lost = DXGI_ERROR_DEVICE_REMOVED; const Slice still = a->slice;
   for (const uint64_t use : {uint64_t(0), ++dev.submitted}) {
      a->sliceLastUse = use; CHECK(refused(a) && refused(c));
   }
   CHECK(!slab_exchange(&dev, &a->slice, dev.submitted) && a->slice.chunk == still.chunk && a->slice.offset == still.offset);
   dev.lost = S_OK; a->sliceLastUse = 0; s.render = dev.submitted;
   // Whoever reads the buffer has to look at it again, and nobody else.
   Shader reader; reader.dev = &dev; reader.stage = STAGE_PS; reader.cbMask = 1 << 2; reader.srvBufferMask[1] = 1 << 3;
   auto &ps = dev.stage[STAGE_PS]; ps.shader = &reader;
   auto bind = [&](UINT slot, Resource *res) {
      const D3D10DDI_HRESOURCE buffer = {res};
      table.pfnPsSetConstantBuffers({&dev}, slot, 1, &buffer, nullptr, nullptr);
   };
   auto renamed = [&](Resource *res) {
      dev.dirty = ps.cbDirty = 0; std::memset(ps.srvDirty, 0, sizeof(ps.srvDirty));
      res->sliceLastUse = ++dev.submitted;
      CHECK(map(res, true)); s.render = dev.submitted; return dev.dirty;
   };
   CHECK(renamed(a) == DIRTY_VERTEX_BUFFERS && !ps.cbDirty && !ps.srvDirty[1]);
   a->bind = D3D10_DDI_BIND_CONSTANT_BUFFER; bind(7, a);
   CHECK(!renamed(a) && ps.cbDirty == 1 << 7); // The shader does not read this slot.
   bind(2, a); CHECK(renamed(a) == dirty_constants(STAGE_PS) && ps.cbDirty == (1 << 7 | 1 << 2));
   CHECK(!(renamed(b) & DIRTY_CONSTANTS) && !ps.cbDirty);
   bind(2, nullptr); bind(7, nullptr); CHECK(!renamed(a) && !ps.cbDirty);
   a->bind = D3D10_DDI_BIND_SHADER_RESOURCE;
   CHECK(renamed(a) == DIRTY_TEXEL_BUFFERS);
   dev.directSrvs = 32; CHECK(renamed(a) == (DIRTY_TEXEL_BUFFERS | dirty_textures(STAGE_PS)));
   CHECK(ps.srvDirty[1] == 1 << 3 && !ps.srvDirty[0] && !ps.srvDirty[2]); dev.directSrvs = 0;
   a->bind = D3D10_DDI_BIND_INDEX_BUFFER; CHECK(renamed(a) == DIRTY_INDEX_BUFFER);
   a->bind = D3D10_DDI_BIND_VERTEX_BUFFER; ps.shader = nullptr;
   // A destroyed resource leaves its slot to the GPU, also when a new resource
   // gets the same private memory from the runtime.
   BYTE *last = a->slice.cpu(); std::memset(last, 0x77, 256);
   a->sliceLastUse = ++dev.submitted;
   table.pfnDestroyResource({&dev}, {a}); create(a, 256);
   a->sliceLastUse = dev.submitted;
   CHECK(map(a, true) != last && !a->slice.chunk->runtime && last[0] == 0x77);
   s.render = dev.submitted; retire(&dev);
   // NVK imports the memory of the runtime. That it has none left may be all
   // it says of a device which is gone, and then the fence knows better.
   for (const bool gone : {false, true}) {
      static HRESULT last; last = S_OK;
      const auto report = std::exchange(dev.um.pfnSetErrorCb, [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { last = hr; });
      const auto blocks = s.allocations.size();
      D3D10DDI_MIPINFO mip = {5000,1,1,5000,1,1}; desc.pMipInfoList = &mip;
      s.failImport = true; s.render = gone ? UINT64_MAX : dev.submitted;
      table.pfnCreateResource({&dev}, &desc, {d}, {h<HANDLE>(1)});
      CHECK(last == (gone ? D3DDDIERR_DEVICEREMOVED : E_OUTOFMEMORY) && FAILED(dev.lost) == gone && s.allocations.size() == blocks);
      s.failImport = false; s.render = dev.submitted; dev.lost = S_OK; dev.um.pfnSetErrorCb = report;
   }
   // Without memory for the pool the runtime may still find room.
   create(d, 5000); d->sliceLastUse = ++dev.submitted; s.failPooled = true;
   CHECK(map(d, true) && resource_runtime(d) && d->slice.chunk->kind == ChunkKind::Dedicated && !s.errors);
   s.failPooled = false; s.render = dev.submitted; retire(&dev);
   // A mapping which the runtime took back can fail to return, and be retried.
   for (UINT i = 0; i < 8; ++i) {
      slice_unmap(&dev, c->slice); CHECK(!c->slice.cpu());
      s.failMap = true; CHECK(!map(c, i / 4) && s.errors == 1 && SUCCEEDED(dev.lost)); ++entry;
      CHECK(map(c, i / 4) == c->slice.cpu() && c->slice.cpu() && s.errors == 1 && c->slice.chunk->runtime); s.errors = 0;
   }
   // The slab stays mapped: other buffers live there, too.
   slice_unmap(&dev, a->slice); CHECK(a->slice.cpu());

   // Offering a pooled buffer discards nothing, but it cannot be used.
   std::memset(a->slice.cpu(), 0x5a, 256); std::memset(b->slice.cpu(), 0x6b, 200);
   DXGI_DDI_HRESOURCE list[] = {(DXGI_DDI_HRESOURCE)a, (DXGI_DDI_HRESOURCE)c, (DXGI_DDI_HRESOURCE)a,
                                (DXGI_DDI_HRESOURCE)d, (DXGI_DDI_HRESOURCE)c};
   DXGI_DDI_ARG_OFFERRESOURCES offer = {(DXGI_DDI_HDEVICE)&dev, list, 5, D3DDDI_OFFER_PRIORITY_NORMAL};
   s.offerResult = E_OUTOFMEMORY;
   CHECK(dxgi.pfnOfferResources(&offer) == E_OUTOFMEMORY && !resource_is_offered(a) && !resource_is_offered(c));
   CHECK(map(a, false) && map(c, false) && !s.errors);
   s.offerResult = S_OK; s.offers = s.reclaims = 0; dev.vb[0].buffer = a;
   CHECK(dxgi.pfnOfferResources(&offer) == S_OK && s.offers == 1 && !dev.vb[0].buffer);
   CHECK(resource_is_offered(a) && resource_is_offered(c) && resource_is_offered(d) && !resource_is_offered(b));
   CHECK(!runtime_is_offered(resource_runtime(a)) && runtime_is_offered(resource_runtime(c)));
   CHECK(refused(a) && refused(c) && refused(d));
   b->sliceLastUse = ++dev.submitted;
   CHECK(map(b, true) && !s.errors); s.render = dev.submitted;
   CHECK(dxgi.pfnOfferResources(&offer) == E_INVALIDARG && s.offers == 1);
   s.discard = runtime_allocation(resource_runtime(c));
   BOOL discarded[5] = {77,77,77,77,77};
   DXGI_DDI_ARG_RECLAIMRESOURCES reclaim = {(DXGI_DDI_HDEVICE)&dev, list, discarded, 5};
   s.failPaging = true;
   CHECK(dxgi.pfnReclaimResources(&reclaim) == E_FAIL && resource_is_offered(a) && resource_is_offered(c));
   CHECK(dxgi.pfnReclaimResources(&reclaim) == S_OK && s.reclaims == 1);
   CHECK(!discarded[0] && discarded[1] && !discarded[2] && !discarded[3] && discarded[4]);
   CHECK(!resource_is_offered(a) && !resource_is_offered(c) && !resource_is_offered(d));
   BYTE *kept = map(a, false); CHECK(kept && kept[0] == 0x5a && kept[255] == 0x5a && !s.errors);
   // Alone it does not concern the runtime.
   offer.Resources = reclaim.Resources = 1; reclaim.pDiscarded = nullptr;
   CHECK(dxgi.pfnReclaimResources(&reclaim) == E_INVALIDARG);
   CHECK(dxgi.pfnOfferResources(&offer) == S_OK && resource_is_offered(a) && s.offers == 1);
   CHECK(dxgi.pfnReclaimResources(&reclaim) == S_OK && !resource_is_offered(a) && s.reclaims == 1);
   // The same holds for its priority.
   dev.kt.pfnSetPriorityCb = [](HANDLE, D3DDDICB_SETPRIORITY *v) APIENTRY -> HRESULT {
      CHECK(v->NumAllocations == 1 && s.allocations.count(v->HandleList[0]) && v->pPriorities[0] == 0x78000000); return E_FAIL;
   };
   DXGI_DDI_ARG_SETRESOURCEPRIORITY priority = {};
   priority.hDevice = (DXGI_DDI_HDEVICE)&dev; priority.Priority = 0x78000000;
   priority.hResource = (DXGI_DDI_HRESOURCE)a; CHECK(dxgi.pfnSetResourcePriority(&priority) == S_OK);
   priority.hResource = (DXGI_DDI_HRESOURCE)c; CHECK(dxgi.pfnSetResourcePriority(&priority) == E_FAIL);
   for (auto *res : {a, b, c, d}) table.pfnDestroyResource({&dev}, {res});
   CHECK(s.allocations.empty() && s.memory.empty() && s.pooled.size() == dev.chunks.size() && dev.idleSlabBytes == dev.slabBytes);
   CHECK(trim_memory(&dev) == S_OK && s.pooled.empty() && s.buffers.empty() && !dev.slabBytes && dev.chunks.empty());
   // A view can skip a generation while the buffer is used only as vertex data.
   // Have Vulkan recycle the original VkBuffer value at the same byte offset.
   adapter.vk.caps.uniformTexelAlignment = 4;
   adapter.vk.caps.maxTexelBufferElements = 65536;
   adapter.vk.vk.GetPhysicalDeviceFormatProperties = [](VkPhysicalDevice, VkFormat, VkFormatProperties *p) VKAPI_CALL {
      p->bufferFeatures = VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT;
   };
   dev.vk.CreateBufferView = [](VkDevice, const VkBufferViewCreateInfo *, const VkAllocationCallbacks *, VkBufferView *v) VKAPI_CALL {
      *v = h<VkBufferView>(++s.nextView); return VK_SUCCESS;
   };
   dev.vk.Binding.owner = dev.vkdev;
   dev.vk.Binding.get_buffer_address = [](VkBuffer) VKAPI_CALL { return uint64_t(s.nextMemory) << 20; };
   dev.vk.Binding.get_texel_buffer_handle = [](VkBufferView v) VKAPI_CALL { return uint32_t(uintptr_t(v)); };
   dev.directSrvs = 32;
   desc.BindFlags |= D3D10_DDI_BIND_SHADER_RESOURCE;
   create(a, 256 * 1024);
   alignas(View) BYTE viewBytes[sizeof(View)];
   auto *view = reinterpret_cast<View *>(viewBytes);
   create_buffer_srv11(&dev, a, view, 0, 32, DXGI_FORMAT_R32_UINT, 0);
   CHECK(!s.errors && a->views == view);
   const VkBuffer original = slice_buffer(&dev, a->slice);
   const uint64_t address = a->slice.address();
   uint32_t first = 0;
   CHECK(view_get_handle(view, 0, &first));
   CHECK(first && !a->slice.offset);
   a->sliceLastUse = ++dev.submitted;
   CHECK(map(a, true) && slice_buffer(&dev, a->slice) != original);
   s.render = dev.submitted; retire(&dev);
   CHECK(!s.buffers.count(uintptr_t(original)));
   s.nextBuffer = UINT(uintptr_t(original)) - 1;
   a->sliceLastUse = ++dev.submitted;
   CHECK(map(a, true) && slice_buffer(&dev, a->slice) == original && !a->slice.offset);
   CHECK(a->slice.address() != address);
   uint32_t second = 0;
   CHECK(view_get_handle(view, 0, &second));
   CHECK(second && second != first);
   table.pfnDestroyShaderResourceView({&dev}, {view});
   table.pfnDestroyResource({&dev}, {a});
   s.render = dev.submitted;
   CHECK(trim_memory(&dev) == S_OK && s.pooled.empty() && s.buffers.empty() && dev.chunks.empty());
   CHECK(!s.errors && !s.renderWaits);
   cmd_destroy(&dev); runtime_device_destroy(&dev);
   std::puts("PASS: renamed buffers keep bytes in use until real completion, reuse slots without allocation, share slabs, survive address reuse, pool exhaustion and remap failure, and offer/reclaim/prioritize without touching other owners (CPU control)");
}

/* Textures for video have neither an allocation of the runtime nor storage of
 * Vulkan. Offering one discards nothing, but it cannot be used. Trimming
 * leaves it alone. */
static void process_memory_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter);
   adapter.videoEnabled = true; adapter.videoFirmware.resize(128000);
   dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   DXGI1_4_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_presentation14(&dxgi);
   alignas(Resource) BYTE storage[3][sizeof(Resource)];
   auto *video = reinterpret_cast<Resource *>(storage[0]), *output = reinterpret_cast<Resource *>(storage[1]);
   auto *buffer = reinterpret_cast<Resource *>(storage[2]);
   D3D10DDI_MIPINFO mip = {1280,720,1,1280,720,1};
   D3D11DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Format = DXGI_FORMAT_NV12;
   desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   desc.Usage = D3D10_DDI_USAGE_STAGING; desc.MapFlags = D3D10_DDI_CPU_ACCESS_READ | D3D10_DDI_CPU_ACCESS_WRITE;
   table.pfnCreateResource({&dev}, &desc, {video}, {h<HANDLE>(1)});
   desc.Usage = D3D10_DDI_USAGE_DEFAULT; desc.MapFlags = 0; desc.BindFlags = D3D11_DDI_BIND_DECODER; desc.ArraySize = 2;
   table.pfnCreateResource({&dev}, &desc, {output}, {h<HANDLE>(2)});
   CHECK(!s.errors && s.allocations.empty() && s.buffers.empty() && s.pooled.empty() && s.memory.empty());
   mip = {256,1,1,256,1,1}; desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER; desc.Format = DXGI_FORMAT_UNKNOWN;
   desc.Usage = D3D10_DDI_USAGE_DYNAMIC; desc.MapFlags = D3D10_DDI_CPU_ACCESS_WRITE; desc.BindFlags = D3D10_DDI_BIND_VERTEX_BUFFER;
   desc.ArraySize = 1;
   table.pfnCreateResource({&dev}, &desc, {buffer}, {h<HANDLE>(3)});
   CHECK(!s.errors && s.allocations.size() == 1 && resource_runtime(buffer) && !resource_runtime(video) && !resource_runtime(output));
   auto map = [&](D3D10_DDI_MAP type) {
      D3D10DDI_MAPPED_SUBRESOURCE result = {&mip, 77, 77};
      table.pfnStagingResourceMap({&dev}, {video}, 0, type, 0, &result);
      CHECK(result.pData ? result.RowPitch == 1280 : !result.RowPitch && !result.DepthPitch);
      return static_cast<BYTE *>(result.pData);
   };
   BYTE *const cpu = map(D3D10_DDI_MAP_WRITE); CHECK(cpu);
   for (size_t i = 0; i < video->size; ++i) cpu[i] = BYTE(i * 7 + i / 1280);
   const auto kept = [&] { for (size_t i = 0; i < video->size; ++i) if (cpu[i] != BYTE(i * 7 + i / 1280)) return false; return true; };
   DXGI_DDI_HRESOURCE list[] = {(DXGI_DDI_HRESOURCE)video, (DXGI_DDI_HRESOURCE)buffer, (DXGI_DDI_HRESOURCE)output,
                                (DXGI_DDI_HRESOURCE)video};
   DXGI_DDI_ARG_OFFERRESOURCES offer = {(DXGI_DDI_HDEVICE)&dev, list, 4, D3DDDI_OFFER_PRIORITY_NORMAL};
   CHECK(dxgi.pfnOfferResources(&offer) == E_INVALIDARG && !s.offers); // It is mapped,
   table.pfnStagingResourceUnmap({&dev}, {video}, 0);
   ++output->slice.chunk->videoWrites;
   CHECK(dxgi.pfnOfferResources(&offer) == E_INVALIDARG && !s.offers); // or a decoder writes there.
   --output->slice.chunk->videoWrites;
   // Without private allocations of the runtime nothing can be offered at all.
   dev.interfaceVersion = D3D10_0_DDI_INTERFACE_VERSION;
   offer.Resources = 1; CHECK(dxgi.pfnOfferResources(&offer) == DXGI_ERROR_UNSUPPORTED && !resource_is_offered(video));
   dev.interfaceVersion = D3D11_1_DDI_INTERFACE_VERSION;
   // Nor can an image which has neither memory of the runtime nor of the process.
   Resource bare; bare.dev = &dev; bare.kind = ResKind::Image;
   DXGI_DDI_HRESOURCE only[] = {list[0], (DXGI_DDI_HRESOURCE)&bare}; offer.pResources = only; offer.Resources = 2;
   CHECK(dxgi.pfnOfferResources(&offer) == DXGI_ERROR_UNSUPPORTED && !resource_is_offered(video) && !s.offers);
   offer.pResources = list; offer.Resources = 4;
   CHECK(dxgi.pfnOfferResources(&offer) == S_OK && s.offers == 1);
   CHECK(resource_is_offered(video) && resource_is_offered(output) && resource_is_offered(buffer));
   CHECK(!map(D3D10_DDI_MAP_READ) && s.errors == 1 && SUCCEEDED(dev.lost));
   table.pfnResourceCopyRegion({&dev}, {video}, 0, 0, 0, 0, {output}, 0, nullptr, 0);
   CHECK(s.errors == 2 && FAILED(dev.lost) && kept()); // All that a copy may report is removal.
   dev.lost = S_OK; s.errors = 0;
   BOOL discarded[4] = {77,77,77,77}; s.discard = runtime_allocation(resource_runtime(buffer));
   s.render = ++dev.submitted; // The substitute discards only after some work was completed.
   DXGI_DDI_ARG_RECLAIMRESOURCES reclaim = {(DXGI_DDI_HDEVICE)&dev, list, discarded, 4};
   CHECK(dxgi.pfnReclaimResources(&reclaim) == S_OK && s.reclaims == 1);
   CHECK(!discarded[0] && discarded[1] == TRUE && !discarded[2] && !discarded[3]);
   CHECK(!resource_is_offered(video) && !resource_is_offered(output) && !resource_is_offered(buffer));
   CHECK(map(D3D10_DDI_MAP_READ) == cpu && kept()); table.pfnStagingResourceUnmap({&dev}, {video}, 0);
   // Neither residency nor priority of an allocation is there to ask about.
   dev.kt.pfnSetPriorityCb = [](HANDLE, D3DDDICB_SETPRIORITY *) APIENTRY -> HRESULT { return E_FAIL; };
   dev.kt.pfnQueryResidencyCb = [](HANDLE, const D3DDDICB_QUERYRESIDENCY *) APIENTRY -> HRESULT { return E_FAIL; };
   DXGI_DDI_ARG_SETRESOURCEPRIORITY priority = {};
   priority.hDevice = (DXGI_DDI_HDEVICE)&dev; priority.hResource = list[0]; priority.Priority = 0x78000000;
   CHECK(dxgi.pfnSetResourcePriority(&priority) == S_OK);
   DXGI_DDI_RESIDENCY residency = DXGI_DDI_RESIDENCY_EVICTED_TO_DISK;
   DXGI_DDI_ARG_QUERYRESOURCERESIDENCY query = {(DXGI_DDI_HDEVICE)&dev, list, &residency, 1};
   CHECK(dxgi.pfnQueryResourceResidency(&query) == S_OK && residency == DXGI_DDI_RESIDENCY_FULLY_RESIDENT);
   // Trimming evicts the buffer and nothing else.
   DXGI_DDI_ARG_TRIMRESIDENCYSET trim = {};
   trim.hDevice = (DXGI_DDI_HDEVICE)&dev; trim.TrimFlags.TrimToBudget = 1; trim.NumBytesToTrim = 1 << 30;
   CHECK(dxgi.pfnTrimResidencySet(&trim) == S_OK && s.evictions == 1 && dev.chunks.size() == 3);
   CHECK(map(D3D10_DDI_MAP_READ) == cpu && kept()); table.pfnStagingResourceUnmap({&dev}, {video}, 0);
   for (auto *res : {video, output, buffer}) table.pfnDestroyResource({&dev}, {res});
   s.render = dev.submitted; CHECK(trim_memory(&dev) == S_OK);
   CHECK(dev.chunks.empty() && s.allocations.empty() && s.memory.empty() && s.buffers.empty() && !s.errors && !s.renderWaits);
   cmd_destroy(&dev); runtime_device_destroy(&dev);
   std::puts("PASS: textures for video take no allocation, keep their contents through Offer, Reclaim and Trim, and cannot be used meanwhile (CPU control)");
}

/* Every resource has its own state, and the result is that of the worst one,
 * whichever table the runtime has. Memory of the driver itself stays. */
static void residency_status_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter);
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   DXGI1_1_DDI_BASE_FUNCTIONS v11 = {}; dxgi_fill_table(&v11, true);
   DXGI1_2_DDI_BASE_FUNCTIONS v12 = {}; dxgi_fill_presentation12(&v12, false);
   DXGI1_3_DDI_BASE_FUNCTIONS v13 = {}; dxgi_fill_presentation13(&v13);
   DXGI1_4_DDI_BASE_FUNCTIONS v14 = {}; dxgi_fill_presentation14(&v14);
   D3D10DDI_MIPINFO mip = {256, 1, 1, 256, 1, 1};
   D3D11DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER; desc.Usage = D3D10_DDI_USAGE_DYNAMIC;
   desc.BindFlags = D3D10_DDI_BIND_VERTEX_BUFFER; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   alignas(Resource) BYTE bytes[3][sizeof(Resource)];
   Resource own; own.dev = &dev; own.kind = ResKind::Image;
   DXGI_DDI_HRESOURCE list[4] = {};
   static std::map<UINT, UINT> states;
   static UINT asked, failing; static HRESULT failure;
   UINT allocation[3];
   for (UINT i = 0; i < 3; ++i) {
      auto *res = reinterpret_cast<Resource *>(bytes[i]);
      table.pfnCreateResource({&dev}, &desc, {res}, {h<HANDLE>(i + 1)});
      CHECK(!s.errors && resource_runtime(res));
      allocation[i] = runtime_allocation(resource_runtime(res));
      list[i + (i > 0)] = (DXGI_DDI_HRESOURCE)res;
   }
   list[1] = (DXGI_DDI_HRESOURCE)&own;
   dev.kt.pfnQueryResidencyCb = [](HANDLE d, const D3DDDICB_QUERYRESIDENCY *a) APIENTRY -> HRESULT {
      CHECK(d == h<HANDLE>(0x1000) && !a->hResource && a->NumAllocations == 1);
      if (asked++ == failing) return failure;
      static_assert(sizeof(*a->pResidencyStatus) == sizeof(UINT)); // The type itself has no room for unknown ones.
      memcpy(a->pResidencyStatus, &states.at(a->HandleList[0]), sizeof(UINT)); return S_OK;
   };
   const UINT kinds[] = {D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY, D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY,
                         D3DDDI_RESIDENCYSTATUS_NOTRESIDENT};
   const DXGI_DDI_RESIDENCY reported[] = {DXGI_DDI_RESIDENCY_FULLY_RESIDENT, DXGI_DDI_RESIDENCY_RESIDENT_IN_SHARED_MEMORY,
                                          DXGI_DDI_RESIDENCY_EVICTED_TO_DISK};
   const HRESULT results[] = {S_OK, S_RESIDENT_IN_SHARED_MEMORY, S_NOT_RESIDENT};
   for (auto ask : {v11.pfnQueryResourceResidency, v12.pfnQueryResourceResidency, v13.pfnQueryResourceResidency,
                    v14.pfnQueryResourceResidency}) {
      DXGI_DDI_RESIDENCY status[4];
      DXGI_DDI_ARG_QUERYRESOURCERESIDENCY query = {(DXGI_DDI_HDEVICE)&dev, list, status, 4};
      failing = UINT_MAX;
      for (UINT mix = 0; mix < 27; ++mix) {
         const UINT kind[] = {mix % 3, mix / 3 % 3, mix / 9};
         for (UINT i = 0; i < 3; ++i) states[allocation[i]] = kinds[kind[i]];
         std::fill_n(status, 4, DXGI_DDI_RESIDENCY(0)); asked = 0;
         CHECK(ask(&query) == results[std::max({kind[0], kind[1], kind[2]})] && asked == 3);
         CHECK(status[0] == reported[kind[0]] && status[1] == DXGI_DDI_RESIDENCY_FULLY_RESIDENT &&
               status[2] == reported[kind[1]] && status[3] == reported[kind[2]]);
      }
      // The states before a failure do not make up for it, nor does one that nobody knows.
      for (auto &state : states) state.second = kinds[2];
      for (failing = 0; failing < 3; ++failing)
         for (HRESULT hr : {E_OUTOFMEMORY, D3DDDIERR_DEVICEREMOVED}) {
            failure = hr; asked = 0; CHECK(ask(&query) == hr && asked == failing + 1 && SUCCEEDED(dev.lost));
         }
      failing = UINT_MAX;
      for (UINT unknown : {0u, 4u, 99u, UINT_MAX}) { states[allocation[2]] = unknown; CHECK(ask(&query) == E_FAIL); }
      states[allocation[2]] = kinds[0];
      asked = 0; query.pResources = list + 1; query.Resources = 1; // Nobody has to be asked about this one,
      CHECK(ask(&query) == S_OK && !asked && status[0] == DXGI_DDI_RESIDENCY_FULLY_RESIDENT);
      query = {(DXGI_DDI_HDEVICE)&dev, nullptr, nullptr, 0}; CHECK(ask(&query) == S_OK && !asked); // or about none.
      query.Resources = 1; CHECK(ask(&query) == E_INVALIDARG && ask(nullptr) == E_INVALIDARG && !asked);
      query = {(DXGI_DDI_HDEVICE)&dev, list, status, 4};
      dev.lost = DXGI_ERROR_DEVICE_RESET; CHECK(ask(&query) == DXGI_ERROR_DEVICE_RESET && !asked); dev.lost = S_OK;
      own.dev = nullptr; CHECK(ask(&query) == E_INVALIDARG); own.dev = &dev;
      const auto callback = dev.kt.pfnQueryResidencyCb; dev.kt.pfnQueryResidencyCb = nullptr;
      CHECK(ask(&query) == DXGI_ERROR_UNSUPPORTED); dev.kt.pfnQueryResidencyCb = callback;
   }
   for (auto &b : bytes) table.pfnDestroyResource({&dev}, {b});
   CHECK(s.allocations.empty() && !s.errors); cmd_destroy(&dev); runtime_device_destroy(&dev);
   std::puts("PASS: residency of 4 x 27 mixtures, failures, unknown states and lost devices, with the state of the worst as the result of DXGI 1.1 to 1.4 (CPU control)");
}

/* Random sizes, lifetimes and completions against a model of who owns what.
 * More submissions in flight than there are lists for them must only delay a
 * release. */
static void buffer_pool_contents_contract(UINT inFlight)
{
   Adapter adapter; Device dev; init(&dev, &adapter); dev.resourceSliceReusePolicy = 1;
   std::mt19937 random(5);
   auto pick = [&](UINT n) { return UINT(random() % n); };
   struct Held { Slice slice; BYTE value; uint64_t seq; bool released; };
   std::vector<Held> held;
   Chunk home; UINT slabs = 0;
   auto same = [](const Held &h) {
      for (VkDeviceSize i = 0; i < h.slice.size; i += h.slice.size > 64 ? h.slice.size / 7 : 1)
         if (h.slice.cpu()[i] != h.value) return false;
      return h.slice.cpu()[h.slice.size - 1] == h.value;
   };
   auto apart = [&](const Slice &slice, size_t except) {
      for (size_t i = 0; i < held.size(); ++i) {
         const Slice &other = held[i].slice;
         if (i != except && other.chunk == slice.chunk && other.offset < slice.offset + slice.size &&
             slice.offset < other.offset + other.size) return false;
      }
      return true;
   };
   UINT exchanged = 0;
   for (UINT step = 0; step < 40000; ++step) {
      const UINT action = pick(100);
      if (action < 45 && held.size() < 300) {
         Resource res; res.dev = &dev; res.hRT.handle = h<HANDLE>(1); res.usage = D3D10_DDI_USAGE_DYNAMIC;
         res.size = pick(20) ? 1 + pick(1u << (1 + pick(14))) : 1 + pick(400 * 1024);
         res.slice = {&home, 0, res.size};
         Held entry{{}, BYTE(step * 31 + 1), 0, false};
         CHECK(resource_slice_alloc(&res, &entry.slice) == S_OK && entry.slice && entry.slice.size == res.size);
         res.slice = {};
         const Chunk *chunk = entry.slice.chunk;
         const VkDeviceSize first = entry.slice.offset, end = first + entry.slice.size;
         CHECK(!(first & 255) && end <= chunk->size && !chunk->runtime);
         CHECK((chunk->kind == ChunkKind::Slab) == (res.size < 256 * 1024));
         if (chunk->kind == ChunkKind::Slab)
            CHECK(res.size <= chunk->slotSize && !(first % chunk->slotSize) &&
                  (chunk->slotSize <= 1024 ? chunk->slotSize - res.size < 256 : 4 * (chunk->slotSize - res.size) < chunk->slotSize));
         CHECK(apart(entry.slice, held.size()));
         std::memset(entry.slice.cpu(), entry.value, entry.slice.size);
         held.push_back(entry);
      } else if (action < 85 && !held.empty()) {
         const size_t index = pick(UINT(held.size()));
         auto &entry = held[index];
         if (entry.released) continue;
         CHECK(same(entry));
         if (pick(2)) {
            // The buffer goes on in another slot if one is at hand.
            Held old = entry;
            const Chunk *slab = old.slice.chunk->kind == ChunkKind::Slab ? dev.slabs[old.slice.chunk->slabClass].partial.first : nullptr;
            const UINT allocations = s.pooledAllocations;
            old.seq = s.render + 1 + pick(UINT(dev.submitted + 1 - s.render)); // not over yet
            CHECK(slab_exchange(&dev, &entry.slice, old.seq) == (slab != nullptr) && s.pooledAllocations == allocations);
            CHECK(entry.slice.size == old.slice.size && entry.slice.chunk == (slab ? slab : old.slice.chunk));
            if (!slab) { CHECK(entry.slice.offset == old.slice.offset); continue; }
            ++exchanged;
            CHECK(!(entry.slice.offset % slab->slotSize) && entry.slice.offset + slab->slotSize <= slab->size);
            old.released = true;
            entry.value = BYTE(step * 31 + 1);
            const Slice fresh = entry.slice;
            const BYTE value = entry.value;
            held.push_back(old); // Its bytes stay until that use is over.
            CHECK(apart(fresh, index));
            std::memset(fresh.cpu(), value, fresh.size);
            continue;
         }
         // Never used, used by finished or unfinished work or the current recording.
         entry.seq = pick(4) ? dev.submitted + 1 - std::min<uint64_t>(dev.submitted, pick(inFlight)) : 0;
         entry.released = true;
         slice_release(&dev, entry.slice, entry.seq);
      } else if (action < 95) {
         ++dev.submitted;
         if (dev.submitted > s.render + inFlight) s.render = dev.submitted - inFlight;
      } else {
         s.render += pick(UINT(dev.submitted - s.render) * 8 / inFlight + 1);
         if (pick(2)) retire(&dev);
      }
      // Released bytes may only change once their last use has completed.
      for (auto it = held.begin(); it != held.end();)
         if (it->released && it->seq <= s.render) it = held.erase(it);
         else ++it;
      if (!(step % 97)) for (const auto &entry : held) CHECK(same(entry));
      slabs = std::max(slabs, UINT(dev.chunks.size()));
      CHECK(dev.idleSlabBytes <= 32u << 20 && dev.idleSlabBytes <= dev.slabBytes && dev.idleDedicatedBytes <= 32u << 20);
   }
   for (const auto &entry : held) {
      CHECK(same(entry));
      if (!entry.released) slice_release(&dev, entry.slice, dev.submitted);
   }
   ++dev.submitted; s.render = dev.submitted; retire(&dev);
   VkDeviceSize charge = 0;
   for (const auto *chunk : dev.chunks) { CHECK(!chunk->live && !chunk->retiring); charge += chunk->charge; }
   CHECK(charge == dev.idleSlabBytes + dev.idleDedicatedBytes && dev.slabBytes == dev.idleSlabBytes);
   CHECK(slabs > 20 && exchanged > 1000 && s.pooledAllocations < dev.renames / 20 && !s.errors);
   CHECK(trim_memory(&dev) == S_OK && dev.chunks.empty() && s.pooled.empty() && s.buffers.empty());
   for (const auto &sizes : dev.slabs) CHECK(!sizes.count && !sizes.partial.first && !sizes.idle.first);
   runtime_device_destroy(&dev);
   std::puts("PASS: random renames never overlap storage in use, keep released bytes until completion, round sizes by less than a quarter and return everything (CPU control)");
}

static void buffer_pool_limits_contracts()
{
   Chunk home;
   auto rename = [&](Resource &res, Slice *out) {
      res.slice = {&home, 0, res.size};
      const HRESULT hr = resource_slice_alloc(&res, out);
      res.slice = {}; return hr;
   };
   for (UINT size : {256u, 200u * 1024, 1024u * 1024}) {
      Adapter adapter; Device dev; init(&dev, &adapter); dev.resourceSliceReusePolicy = 1;
      Resource res; res.dev = &dev; res.hRT.handle = h<HANDLE>(1); res.size = size; res.usage = D3D10_DDI_USAGE_DYNAMIC;
      // A peak far above the limit leaves 32 MiB behind.
      std::vector<Slice> slices(size == 256 ? 200000 : size == 1024 * 1024 ? 48 : 200);
      for (auto &slice : slices) CHECK(rename(res, &slice) == S_OK);
      for (auto slice : slices) slice_release(&dev, slice, 0);
      const VkDeviceSize idle = dev.idleSlabBytes + dev.idleDedicatedBytes;
      CHECK(idle > 31u << 20 && idle <= 32u << 20 && s.pooled.size() == dev.chunks.size());
      if (size < 256 * 1024) {
         // That goes as well when only a few slots are needed for long enough.
         CHECK(dev.slabBytes == idle && dev.peakSlabBytes > idle);
         for (UINT i = 0; i < 256 * 36 * 3; ++i) {
            Slice slice; CHECK(rename(res, &slice) == S_OK);
            slice_release(&dev, slice, ++dev.submitted);
            s.render = dev.submitted - std::min<uint64_t>(dev.submitted, 2); retire(&dev);
         }
         CHECK(dev.slabBytes < idle && !s.errors);
      }
      CHECK(trim_memory(&dev) == S_OK && !dev.idleSlabBytes && !dev.idleDedicatedBytes);
      s.render = dev.submitted; CHECK(trim_memory(&dev) == S_OK);
      CHECK(dev.chunks.empty() && s.pooled.empty() && s.buffers.empty() && !s.errors);
      runtime_device_destroy(&dev);
   }
   {
      // Idle slabs live for 256 submissions; one per size goes at a time.
      Adapter adapter; Device dev; init(&dev, &adapter); dev.resourceSliceReusePolicy = 1;
      Resource res; res.dev = &dev; res.hRT.handle = h<HANDLE>(1); res.size = 64 * 1024; res.usage = D3D10_DDI_USAGE_DYNAMIC;
      std::vector<Slice> slices(40);
      for (auto &slice : slices) CHECK(rename(res, &slice) == S_OK);
      const size_t peak = dev.chunks.size(); CHECK(peak > 3);
      for (auto slice : slices) slice_release(&dev, slice, 0);
      auto submissions = [&](UINT count) {
         while (count--) {
            Slice slice; CHECK(rename(res, &slice) == S_OK);
            slice_release(&dev, slice, ++dev.submitted); s.render = dev.submitted; retire(&dev);
         }
      };
      submissions(255); CHECK(dev.chunks.size() == peak);
      submissions(36); CHECK(dev.chunks.size() == peak - 1);
      submissions(36 * UINT(peak)); CHECK(dev.chunks.size() == 1 && s.pooledAllocations == peak);
      // A full slab returns to the list with its first free slot.
      Slice one; std::vector<Slice> all(dev.chunks[0]->size / dev.chunks[0]->slotSize);
      for (auto &slice : all) CHECK(rename(res, &slice) == S_OK && slice.chunk == all[0].chunk);
      slice_release(&dev, all[1], 0);
      CHECK(rename(res, &one) == S_OK && one.chunk == all[1].chunk && one.offset == all[1].offset);
      CHECK(rename(res, &all[1]) == S_OK && all[1].chunk != one.chunk);
      for (auto slice : all) slice_release(&dev, slice, 0);
      slice_release(&dev, one, 0);
      CHECK(trim_memory(&dev) == S_OK && dev.chunks.empty());
      runtime_device_destroy(&dev);
   }
   {
      // Finished work is noticed before another slab is allocated.
      Adapter adapter; Device dev; init(&dev, &adapter); dev.resourceSliceReusePolicy = 1;
      Resource res; res.dev = &dev; res.hRT.handle = h<HANDLE>(1); res.size = 200 * 1024; res.usage = D3D10_DDI_USAGE_DYNAMIC;
      for (UINT i = 0; i < 100; ++i) {
         Slice slice; CHECK(rename(res, &slice) == S_OK && s.pooledAllocations == 1);
         slice_release(&dev, slice, ++dev.submitted); s.render = dev.submitted - 1;
      }
      s.render = dev.submitted; CHECK(trim_memory(&dev) == S_OK && dev.chunks.empty());
      runtime_device_destroy(&dev);
   }
   {
      // Whatever its size, the slot which comes back is the one at that offset.
      Adapter adapter; Device dev; init(&dev, &adapter); dev.resourceSliceReusePolicy = 1;
      Resource res; res.dev = &dev; res.hRT.handle = h<HANDLE>(1); res.usage = D3D10_DDI_USAGE_DYNAMIC;
      for (UINT index = 0; index < std::size(dev.slabs); ++index) {
         const UINT slot = index < 4 ? (index + 1) * 256 : (index % 4 + 5) * 256 << (index / 4 - 1);
         res.size = slot - 1;
         std::vector<Slice> slices;
         while (dev.slabs[index].count < 6) { // The fifth is as large as they get.
            slices.emplace_back(); CHECK(rename(res, &slices.back()) == S_OK);
         }
         for (const auto &slice : slices) {
            const Chunk *slab = slice.chunk; const bool last = slab->live == 1;
            CHECK(slab->slotSize == slot && !(slice.offset % slot));
            slice_release(&dev, slice, 0);
            CHECK(last || slab->freeSlots == &slab->slots[slice.offset / slot]);
         }
         CHECK(trim_memory(&dev) == S_OK && dev.chunks.empty());
      }
      runtime_device_destroy(&dev);
   }
   {
      // The limits count what the memory really takes.
      Adapter adapter; Device dev; init(&dev, &adapter); dev.resourceSliceReusePolicy = 1;
      dev.vk.GetBufferMemoryRequirements = [](VkDevice, VkBuffer buffer, VkMemoryRequirements *req) VKAPI_CALL {
         *req = {s.buffers.at((uintptr_t)buffer) + 1, 4096, 1};
      };
      Resource res; res.dev = &dev; res.hRT.handle = h<HANDLE>(1); res.size = 256; res.usage = D3D10_DDI_USAGE_DYNAMIC;
      Slice slice; CHECK(rename(res, &slice) == S_OK && slice.chunk->charge == slice.chunk->size + 4096);
      slice_release(&dev, slice, 0); CHECK(dev.idleSlabBytes == 64 * 1024 + 4096);
      CHECK(trim_memory(&dev) == S_OK && dev.chunks.empty() && !dev.slabBytes);
      runtime_device_destroy(&dev);
   }
   /* The first storage of every resource and all storage of those which others
    * can name, or with the pool switched off, belongs to the runtime. */
   for (unsigned excluded = 0; excluded < 6; ++excluded) {
      Adapter adapter; Device dev; init(&dev, &adapter); dev.resourceSliceReusePolicy = excluded ? 1 : 0;
      Resource res; res.dev = &dev; res.hRT.handle = h<HANDLE>(1); res.size = 256; res.usage = D3D10_DDI_USAGE_DYNAMIC;
      if (excluded == 1) res.misc = D3D10_DDI_RESOURCE_MISC_SHARED;
      if (excluded == 2) res.opened = true;
      if (excluded == 3) res.primary = true;
      if (excluded == 4) res.kind = ResKind::Staging;
      Slice slice;
      if (excluded == 5) CHECK(resource_slice_alloc(&res, &slice) == S_OK);
      else CHECK(rename(res, &slice) == S_OK);
      CHECK(slice.chunk->runtime && slice.chunk->kind == ChunkKind::Dedicated && s.pooled.empty());
      slice_release(&dev, slice, 0);
      CHECK(dev.chunks.empty() && !dev.renames && s.allocations.empty() && s.memory.empty() && !s.errors);
      runtime_device_destroy(&dev);
   }
   std::puts("PASS: the buffer pool bounds idle memory by its real size, returns peaks after 256 submissions and on Trim, looks for finished work before it grows, and leaves shared/opened/primary/staging/first storage to the runtime (CPU control)");
}

static void budget_failure_contracts()
{
   Adapter adapter; Device dev; init(&dev, &adapter);
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   alignas(Resource) BYTE storage[6][sizeof(Resource)];
   Resource *res[6];
   D3D10DDI_MIPINFO mip = {256,1,1,256,1,1};
   D3D11DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
   desc.Usage = D3D10_DDI_USAGE_DYNAMIC; desc.BindFlags = D3D10_DDI_BIND_VERTEX_BUFFER;
   desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   for (UINT i = 0; i < 6; ++i) {
      res[i] = reinterpret_cast<Resource *>(storage[i]);
      table.pfnCreateResource({&dev}, &desc, {res[i]}, {h<HANDLE>(i+1)});
   }
   CHECK(!s.errors && s.residents == 6);
   auto resident = [&](UINT i) { return s.allocations.at(runtime_allocation(resource_runtime(res[i]))).resident; };
   dev.submitted = 1; res[3]->sliceLastUse = 1; // GPU has not completed this batch
   res[4]->bufferMapped = true; res[5]->primary = true;
   uint64_t bytes = 0;
   CHECK(runtime_evict(resource_runtime(res[0]), &bytes) == S_OK && bytes == 4096);
   // The budget changes between attempts: each failure must trigger a fresh
   // trim, without evicting the target, mapped, in-flight or scanout resources.
   s.residencyTrims = {4096, 4096};
   UINT attempts = s.residencyAttempts;
   CHECK(runtime_make_resident(&dev, resource_runtime(res[0])) == S_OK);
   CHECK(s.residencyAttempts == attempts + 3 && s.evictions == 3 && !s.finalResidencyAttempts);
   CHECK(resident(0) && !resident(1) && !resident(2) && resident(3) && resident(4) && resident(5));
   // No eligible backing remains. One final CantTrimFurther request fails
   // cleanly; there is no endless retry or forced MustSucceed allocation.
   res[0]->sliceLastUse = 1; s.failResidency = true; attempts = s.residencyAttempts;
   CHECK(runtime_make_resident(&dev, resource_runtime(res[1])) == E_OUTOFMEMORY);
   CHECK(s.residencyAttempts == attempts + 2 && s.finalResidencyAttempts == 1 && !resident(1));
   CHECK(!s.renderWaits && !s.render && !s.errors && s.order.empty());
   // A paging wait retry still reuses the one successful residency reference.
   s.failResidency = false; s.failPaging = true; attempts = s.residencyAttempts;
   CHECK(runtime_make_resident(&dev, resource_runtime(res[1])) == E_FAIL);
   CHECK(runtime_make_resident(&dev, resource_runtime(res[1])) == S_OK);
   CHECK(s.residencyAttempts == attempts + 1);
   // A zero trim estimate exhausts idle backing instead of treating zero as
   // successful residency. Keep the render fence and protected objects intact.
   res[4]->bufferMapped = false; s.residencyTrims = {0}; s.nextResidencyTrim = 0;
   CHECK(runtime_make_resident(&dev, resource_runtime(res[2])) == S_OK);
   CHECK(!resident(1) && !resident(4) && resident(0) && resident(2) && resident(3) && resident(5));
   CHECK(!s.renderWaits && !s.render && s.order.empty());
   // Evict's updated budget can require more than the first allocation.
   CHECK(runtime_make_resident(&dev, resource_runtime(res[1])) == S_OK);
   CHECK(runtime_make_resident(&dev, resource_runtime(res[4])) == S_OK);
   s.evictionBudget = 8192;
   uint64_t released = 0;
   CHECK(trim_residency_for_allocation(&dev, resource_runtime(res[2]), 4096, &released) == S_OK);
   CHECK(released == 8192 && !resident(1) && !resident(4) && resident(2));
   s.evictionBudget = 0; s.render = dev.submitted;
   for (auto *r : res) { r->primary = false; table.pfnDestroyResource({&dev}, {r}); }
   CHECK(!dev.resources && s.allocations.empty() && s.memory.empty() && !s.errors && !s.renderWaits);
   cmd_destroy(&dev); runtime_device_destroy(&dev);
   std::puts("PASS: MakeResident budget failures trim/retry, follow changing estimates, preserve protected backing, terminate irreducible OOM and balance paging references (CPU control)");
}
}

/* The registers of Direct3D 9 shaders go one behind the other into the chunk
 * of transient uploads, and at once into the open command buffer. */
static void constants_replace_contract()
{
   Adapter adapter; Device dev; init(&dev, &adapter);
   static std::vector<nvk_tgd3d_constant_buffer> bound; bound.clear();
   auto &binding = dev.vk.Binding;
   binding.owner = dev.vkdev;
   binding.get_buffer_address = [](VkBuffer buffer) VKAPI_CALL { return uint64_t(uintptr_t(buffer)) << 32; };
   binding.set_constant_buffers = [](VkCommandBuffer cmd, uint32_t set, uint32_t count, const nvk_tgd3d_constant_buffer *buffers) VKAPI_CALL {
      CHECK(cmd == h<VkCommandBuffer>(0x77) && set == SET_CB && count == 1);
      bound.push_back(*buffers);
   };
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   constexpr UINT bank = 4096;
   alignas(Resource) BYTE storage[3][sizeof(Resource)];
   Resource *res[3];
   D3D11DDIARG_CREATERESOURCE desc = {};
   D3D10DDI_MIPINFO mip = {bank, 1, 1, bank, 1, 1};
   desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER; desc.pMipInfoList = &mip;
   desc.Usage = D3D10_DDI_USAGE_DYNAMIC; desc.BindFlags = D3D10_DDI_BIND_CONSTANT_BUFFER;
   desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   for (UINT i = 0; i < 3; ++i) {
      res[i] = reinterpret_cast<Resource *>(storage[i]);
      table.pfnCreateResource({&dev}, &desc, {res[i]}, {h<HANDLE>(1)});
   }
   CHECK(!s.errors && s.allocations.size() == 3 && !dev.currentChunk);
   Shader vs; vs.dev = &dev; vs.stage = STAGE_VS; vs.cbMask = 1 << 0 | 1 << 2;
   auto &stage = dev.stage[STAGE_VS]; stage.shader = &vs;
   dev.dirty = stage.cbDirty = 0;
   const auto bytes = [](UINT count, BYTE value) { return std::vector<BYTE>(count, value); };
   const auto replace = [&](Resource *r, UINT slot, UINT count, BYTE value) {
      return constants_replace(&dev, STAGE_VS, slot, r, bytes(count, value).data(), count);
   };
   const auto holds = [](const Slice &slice, UINT count, BYTE value) {
      for (UINT i = 0; i < count; ++i) if (slice.cpu()[i] != value) return false;
      return true;
   };
   const auto bind = [&](UINT slot, Resource *r) {
      const D3D10DDI_HRESOURCE buffer = {r};
      table.pfnVsSetConstantBuffers({&dev}, slot, 1, &buffer, nullptr, nullptr);
      dev.dirty = stage.cbDirty = 0;
   };
   auto *a = res[0], *b = res[1], *c = res[2];
   // Nothing is bound and nothing used the storage of the runtime.
   CHECK(replace(a, 0, 64, 1) == S_OK && holds(a->slice, 64, 1) && a->size == 256 && !a->slice.offset);
   CHECK(a->slice.chunk == dev.currentChunk && !resource_runtime(a) && s.allocations.size() == 2);
   CHECK(!dev.dirty && !stage.cbDirty && bound.empty() && !a->sliceLastUse && dev.currentChunk->live == 1);
   // Without an open command buffer or direct bindings the next draw binds it, if its shader reads the slot.
   bind(0, a); bind(1, b);
   CHECK(replace(a, 0, 272, 2) == S_OK && a->slice.offset == 256 && a->size == 512 && holds(a->slice, 272, 2));
   CHECK(dev.dirty == dirty_constants(STAGE_VS) && stage.cbDirty == 1 << 0 && bound.empty() && !a->sliceLastUse);
   dev.cmd = h<VkCommandBuffer>(0x77); dev.dirty = stage.cbDirty = 0;
   binding.owner = VK_NULL_HANDLE;
   CHECK(replace(a, 0, 16, 3) == S_OK && dev.dirty == dirty_constants(STAGE_VS) && stage.cbDirty == 1 << 0 && bound.empty());
   binding.owner = dev.vkdev; dev.dirty = 0;
   CHECK(replace(b, 1, 16, 4) == S_OK && !dev.dirty && stage.cbDirty == (1 << 0 | 1 << 1) && bound.empty());
   // The command buffer has it, and only its slot is no longer to be bound.
   stage.cbDirty |= 1 << 2; dev.submitted = 4;
   CHECK(replace(a, 0, 4096, 5) == S_OK && !dev.dirty && stage.cbDirty == (1 << 1 | 1 << 2) && a->sliceLastUse == 5);
   CHECK(bound.size() == 1 && bound[0].address == a->slice.address() && bound[0].size == 4096 && bound[0].slot == STAGE_VS * dev.caps->cbSlots);
   CHECK(a->slice.address() == (uint64_t(uintptr_t(slice_buffer(&dev, a->slice))) << 32) + a->slice.offset && !(a->slice.offset & 255));
   stage.shader = nullptr; stage.cbDirty = 0;
   // The chunk learns of the last use with the next slice it gets back.
   CHECK(replace(a, 0, 32, 6) == S_OK && !dev.dirty && stage.cbDirty == 1 << 0 && bound.size() == 1);
   CHECK(std::max(a->sliceLastUse, a->slice.chunk->lastUse) == 5);
   // A reflected prefix can end inside a register. Exercise both the short
   // copy and the tail after a 64-byte block on the same upload chunk.
   for (UINT n : {12u, 76u}) {
      const Slice old = a->slice;
      CHECK(replace(a, 0, n, 0xab) == S_OK && a->slice.chunk == old.chunk && holds(a->slice, n, 0xab));
   }
   stage.shader = &vs;
   // A failure leaves the old contents, storage and bindings alone.
   bind(2, c);
   CHECK(replace(c, 2, 48, 7) == S_OK && bound.size() == 2 && bound[1].slot == STAGE_VS * dev.caps->cbSlots + 2);
   const auto fill = [&] { // With storage which the GPU never uses.
      while (dev.currentChunk->used + bank <= dev.currentChunk->size) CHECK(replace(b, 1, bank, 8) == S_OK);
   };
   fill();
   CHECK(dev.currentChunk->used + 256 <= dev.currentChunk->size); // There would be room, but the device is lost.
   for (const bool lost : {true, false}) {
      const Slice old = c->slice; const Chunk *chunk = dev.currentChunk;
      const uint32_t live = chunk ? chunk->live : 0;
      dev.dirty = stage.cbDirty = 0;
      s.failPooled = !lost; if (lost) dev.lost = DXGI_ERROR_DEVICE_REMOVED;
      CHECK(FAILED(replace(c, 2, lost ? 16 : bank, 9)) && s.errors == 1 && !dev.dirty && !stage.cbDirty && bound.size() == 2);
      CHECK(c->slice.chunk == old.chunk && c->slice.offset == old.offset && c->size == 256 && c->sliceLastUse == 5 && holds(old, 48, 7));
      CHECK(!lost || !chunk || chunk->live == live);
      s.failPooled = false; dev.lost = S_OK; s.errors = 0;
   }
   // A chunk waits for the last use of any part of it, however the last part leaves it.
   const auto complete = [&] { s.render = ++dev.submitted; retire(&dev); };
   for (const bool late : {false, true}) {
      CHECK(replace(b, 1, bank, 8) == S_OK);
      fill();
      complete();
      for (UINT i = 0; i < 3; ++i) CHECK(replace(res[i], i, bank, 10) == S_OK);
      Chunk *const chunk = dev.currentChunk;
      CHECK(chunk->live == 3 && a->slice.chunk == chunk && b->slice.chunk == chunk && c->slice.chunk == chunk);
      CHECK(a->sliceLastUse == dev.recordingSeq() && !b->sliceLastUse && c->sliceLastUse == dev.recordingSeq());
      if (late) { complete(); a->sliceLastUse = dev.recordingSeq(); } // A draw found it bound.
      fill();
      for (const UINT i : late ? std::array<UINT, 3>{2, 1, 0} : std::array<UINT, 3>{0, 2, 1}) {
         CHECK(chunk->live && dev.currentChunk->live);
         CHECK(replace(res[i], i, bank, 11) == S_OK && res[i]->slice.chunk != chunk);
      }
      CHECK(!chunk->live);
      fill();
      CHECK(replace(b, 1, bank, 8) == S_OK && dev.currentChunk != chunk); // The GPU may still read it.
      complete();
      fill();
      CHECK(replace(b, 1, bank, 8) == S_OK && dev.currentChunk == chunk);
   }
   // Only the chunk of transient uploads gives storage in this way, not a slab.
   a->sliceLastUse = dev.recordingSeq();
   D3D10DDI_MAPPED_SUBRESOURCE mapped = {};
   table.pfnDynamicConstantBufferMapDiscard({&dev}, {a}, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &mapped);
   table.pfnDynamicConstantBufferUnmap({&dev}, {a}, 0);
   Chunk *const slab = a->slice.chunk;
   CHECK(mapped.pData == a->slice.cpu() && slab->kind == ChunkKind::Slab && slab->live == 1 && slab->used + bank <= slab->size);
   CHECK(replace(a, 0, 16, 12) == S_OK && holds(a->slice, 16, 12));
   CHECK(a->slice.chunk == dev.currentChunk && !slab->live && !slab->used); // Its only slot is free again.
   // Everything stays as long as the GPU may read it, and goes round then. What
   // the driver notes itself may be later than the last use, but never earlier.
   struct Generation { Slice slice; UINT bytes; BYTE value; uint64_t seq; };
   std::vector<Generation> pending;
   Generation now[3];
   std::mt19937 random(9);
   const auto pick = [&](UINT n) { return UINT(random() % n); };
   for (UINT i = 0; i < 3; ++i) { now[i] = {{}, 16, BYTE(20 + i), 0}; CHECK(replace(res[i], i, 16, now[i].value) == S_OK); }
   for (UINT step = 0; step < 20000; ++step) {
      const UINT i = pick(3), count = 16 * (1 + pick(pick(4) ? 16 : 256));
      auto *r = res[i];
      now[i].slice = r->slice;
      CHECK(std::max(r->sliceLastUse, r->slice.chunk->lastUse) >= now[i].seq);
      if (now[i].seq) pending.push_back(now[i]);
      const size_t calls = bound.size();
      if (pick(9)) dev.cmd = h<VkCommandBuffer>(0x77); else dev.cmd = VK_NULL_HANDLE;
      CHECK(replace(r, i, count, BYTE(step)) == S_OK && !(r->slice.offset & 255) && r->size == ((count + 255) & ~255u));
      CHECK(r->slice.size == r->size);
      CHECK(bound.size() == calls + (dev.cmd && i != 1));
      now[i] = {r->slice, count, BYTE(step), dev.cmd && i != 1 ? dev.recordingSeq() : 0};
      if (!pick(3)) now[i].seq = r->sliceLastUse = dev.recordingSeq(); // A draw found it bound.
      for (const auto &old : pending) {
         if (old.seq <= s.render) continue;
         CHECK(old.slice.chunk != r->slice.chunk || old.slice.offset >= r->slice.offset + r->size || r->slice.offset >= old.slice.offset + old.bytes);
         CHECK(old.slice.cpu()[0] == old.value && old.slice.cpu()[old.bytes - 1] == old.value);
      }
      for (UINT j = 0; j < 3; ++j) CHECK(holds(res[j]->slice, now[j].bytes, now[j].value));
      if (!pick(20)) {
         ++dev.submitted;
         s.render = std::max<uint64_t>(s.render, dev.submitted - 1 - pick(3));
         retire(&dev);
         pending.erase(std::remove_if(pending.begin(), pending.end(), [&](const Generation &g) { return g.seq <= s.render; }), pending.end());
      }
   }
   CHECK(!s.errors && s.pooledAllocations < 12 && dev.chunks.size() < 12);
   for (auto *r : res) table.pfnDestroyResource({&dev}, {r});
   dev.cmd = VK_NULL_HANDLE; s.render = ++dev.submitted; retire(&dev);
   for (const auto *chunk : dev.chunks) CHECK(!chunk->live && !chunk->retiring);
   CHECK(s.allocations.empty() && s.memory.empty() && !s.errors && !s.renderWaits);
   stage.shader = nullptr;
   upload_destroy(&dev); CHECK(s.pooled.empty() && s.buffers.empty());
   cmd_destroy(&dev); runtime_device_destroy(&dev);
   std::puts("PASS: replaced constants lie apart one behind the other, stay until the last use of their storage is over and reach the open command buffer; a failure changes nothing (CPU control)");
}

void offer_contracts()
{
#ifdef TGD3D_CPU_SYNC_CONTROL
   return; // this fixture verifies the production bidirectional path
#else
   Adapter adapter; Device dev; init(&dev, &adapter);
   D3D11_1DDI_DEVICEFUNCS table = {}; device_fill_table11(&table);
   DXGI1_3_DDI_BASE_FUNCTIONS dxgi = {}; dxgi_fill_presentation13(&dxgi);
   alignas(Resource) BYTE aBytes[sizeof(Resource)], bBytes[sizeof(Resource)], imageBytes[sizeof(Resource)];
   Resource *a = reinterpret_cast<Resource *>(aBytes), *b = reinterpret_cast<Resource *>(bBytes);
   Resource *image = reinterpret_cast<Resource *>(imageBytes);
   BYTE initial[256]; std::memset(initial, 0x42, sizeof(initial));
   D3D10DDI_MIPINFO mip = {256, 1, 1, 256, 1, 1};
   D3D10_DDIARG_SUBRESOURCE_UP data = {initial, 256, 256};
   D3D11DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.pInitialDataUP = &data;
   desc.ResourceDimension = D3D10DDIRESOURCE_BUFFER; desc.Usage = D3D10_DDI_USAGE_DYNAMIC;
   desc.BindFlags = D3D10_DDI_BIND_VERTEX_BUFFER | D3D10_DDI_BIND_SHADER_RESOURCE;
   desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
   table.pfnCreateResource({&dev}, &desc, {a}, {h<HANDLE>(1)});
   table.pfnCreateResource({&dev}, &desc, {b}, {h<HANDLE>(2)});
   CHECK(!s.errors && a->slice.chunk != b->slice.chunk &&
         a->slice.chunk->kind == ChunkKind::Dedicated && b->slice.chunk->kind == ChunkKind::Dedicated);
   CHECK(a->slice.chunk->runtime && !std::memcmp(a->slice.cpu(), initial, sizeof(initial)));
   const UINT aHandle = runtime_allocation(resource_runtime(a)), bHandle = runtime_allocation(resource_runtime(b));
   BYTE *oldCpu = a->slice.cpu();
   mip = {65,17,1,65,17,1}; desc.pInitialDataUP = nullptr;
   desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
   desc.Usage = D3D10_DDI_USAGE_DEFAULT; desc.BindFlags = D3D10_DDI_BIND_RENDER_TARGET;
   table.pfnCreateResource({&dev}, &desc, {image}, {h<HANDLE>(3)});
   CHECK(!s.errors && s.kinds == 1 && image->storage.runtime && !image->storage.preinitialized);
   CHECK(!runtime_requires_resource_lifetime(image->storage.runtime));
   View view; view.res = a; dev.stage[STAGE_PS].srv[0] = &view;
   dev.vb[0].buffer = a; dev.indexBuffer = a;
   const D3D10DDI_HRESOURCE constants[] = {{a}, {b}, {a}};
   const UINT firstConstant[] = {0, 0, 0}, numConstants[] = {16, 16, 16};
   table.pfnVsSetConstantBuffers({&dev}, 0, 3, constants, firstConstant, numConstants);
   CHECK(a->cbSlots[STAGE_VS] == 5 && b->cbSlots[STAGE_VS] == 2);
   CHECK(cmd_begin(&dev)); buffer_use(&dev, a); image_use(&dev, image->storage, false);
   DXGI_DDI_HRESOURCE resources[] = {(DXGI_DDI_HRESOURCE)a, (DXGI_DDI_HRESOURCE)image, (DXGI_DDI_HRESOURCE)a};
   DXGI_DDI_ARG_OFFERRESOURCES offer = {(DXGI_DDI_HDEVICE)&dev, resources, 3, D3DDDI_OFFER_PRIORITY_NORMAL};
   s.order.clear(); const unsigned waits = s.pagingWaits;
   CHECK(dxgi.pfnOfferResources(&offer) == S_OK && s.order == (std::vector<int>{1,2,3,4}));
   CHECK(!s.renderWaits && s.pagingWaits == waits && !s.render && s.offers == 1);
   CHECK(runtime_is_offered(resource_runtime(a)) && !a->slice.chunk->cpu && !s.allocations.at(bHandle).offered);
   CHECK(!dev.stage[STAGE_PS].srv[0] && !dev.vb[0].buffer && !dev.indexBuffer);
   CHECK(!dev.stage[STAGE_VS].cb[0] && dev.stage[STAGE_VS].cb[1] == b && !dev.stage[STAGE_VS].cb[2] && !a->cbSlots[STAGE_VS]);
   CHECK(slice_map(&dev, a->slice) == DXGI_ERROR_INVALID_CALL && !s.errors);
   BOOL discarded[3] = {77,77,77};
   DXGI_DDI_ARG_RECLAIMRESOURCES reclaim = {(DXGI_DDI_HDEVICE)&dev, resources, discarded, 3};
   s.failPaging = true;
   CHECK(dxgi.pfnReclaimResources(&reclaim) == E_FAIL && s.reclaims == 1 && discarded[0] == 77);
   CHECK(runtime_is_offered(resource_runtime(a)) && !s.render);
   CHECK(dxgi.pfnReclaimResources(&reclaim) == S_OK && s.reclaims == 1);
   CHECK(!discarded[0] && !discarded[1] && !discarded[2] && !a->slice.chunk->cpu && !s.render);
   // Paging completion must not release backing still held by render sequence 1.
   table.pfnDestroyResource({&dev}, {image}); retire(&dev);
   CHECK(!s.deallocations && !s.renderWaits && s.allocations.size() == 3);
   s.render = dev.submitted; retire(&dev); CHECK(s.deallocations == 1);
   offer.Resources = 1; reclaim.Resources = 1; s.discard = aHandle;
   CHECK(dxgi.pfnOfferResources(&offer) == S_OK);
   CHECK(dxgi.pfnReclaimResources(&reclaim) == S_OK && discarded[0]);
   D3D10DDI_MAPPED_SUBRESOURCE mapped = {};
   table.pfnDynamicIABufferMapNoOverwrite({&dev}, {a}, 0, D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &mapped);
   CHECK(mapped.pData && mapped.pData != oldCpu && *(BYTE *)mapped.pData == 0xcd && a->bufferMapped);
   const unsigned offered = s.offers;
   CHECK(dxgi.pfnOfferResources(&offer) == E_INVALIDARG && s.offers == offered);
   table.pfnDynamicIABufferUnmap({&dev}, {a}, 0);
   s.offerResult = E_OUTOFMEMORY;
   CHECK(dxgi.pfnOfferResources(&offer) == E_OUTOFMEMORY && !a->slice.chunk->cpu && !runtime_is_offered(resource_runtime(a)));
   table.pfnResourceUpdateSubresourceUP({&dev}, {a}, 0, nullptr, initial, 256, 256, 0);
   CHECK(!s.errors && !std::memcmp(a->slice.cpu(), initial, 256) && !std::memcmp(b->slice.cpu(), initial, 256));
   s.offerResult = S_OK;
   const auto attempts = s.offers;
   // A foreign owner may carry opaque storage for another device. Error
   // diagnostics must not dereference it or submit an offer for this device.
   auto savedSlice = a->slice;
   a->dev = nullptr; a->slice.chunk = reinterpret_cast<Chunk *>(uintptr_t(1));
   CHECK(dxgi.pfnOfferResources(&offer) == E_INVALIDARG && s.offers == attempts);
   a->slice = savedSlice; a->dev = &dev;
   a->usage = D3D10_DDI_USAGE_IMMUTABLE;
   CHECK(dxgi.pfnOfferResources(&offer) == E_INVALIDARG);
   a->usage = D3D10_DDI_USAGE_DYNAMIC; a->misc = D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE;
   CHECK(dxgi.pfnOfferResources(&offer) == E_INVALIDARG && s.offers == attempts);
   a->misc = 0;
   table.pfnDestroyResource({&dev}, {a}); table.pfnDestroyResource({&dev}, {b});
   CHECK(s.allocations.empty() && s.memory.empty() && s.buffers.empty() && !s.errors && !s.renderWaits);
   CHECK(dev.chunks.empty()); cmd_destroy(&dev); runtime_device_destroy(&dev);
   std::puts("PASS: runtime-owned private image/buffer backing, optimal PTE kind, distinct buffers, GPU-gated Offer, deduplication, paging-retry Reclaim, stale CPU remapping and real render retirement (CPU control)");
   residency_status_contract();
   trim_contracts();
   residency_use_contracts();
   budget_failure_contracts();
   process_memory_contract();
   buffer_rename_contracts();
   for (UINT inFlight : {8u, 200u}) buffer_pool_contents_contract(inFlight);
   buffer_pool_limits_contracts();
   constants_replace_contract();
#endif
}
