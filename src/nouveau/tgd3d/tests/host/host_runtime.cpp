/* SPDX-License-Identifier: MIT
 *
 * Stands in for the parts of tgd3d which talk to the Direct3D runtime and the
 * kernel (tgd3d_runtime.cpp, tgd3d_runtime_queue.cpp, tgd3d_dxgi.cpp, the
 * video and Direct3D 9 paths), and opens devices for the host programs.
 *
 * An application resource gets its own allocation here too, as it does from
 * the runtime, and residency is tracked per allocation with the same lock.
 */
#include "host_support.h"

#include <unordered_map>
#include <unordered_set>

namespace host { RuntimeCounters runtime_counters; }
using host::runtime_counters;

namespace tgd3d {

struct RuntimeResource {
   SRWLOCK lock = SRWLOCK_INIT;
   Device *dev = nullptr;
   D3D10DDI_HRTRESOURCE runtime = {};
   uint64_t size = 0;
   bool resident = false, offered = false;
   RuntimeResource *nextUsed = nullptr, **usedLink = nullptr;
};
static std::unordered_set<const RuntimeResource *> alive;

/* build.py defines this for a tree which finds absent allocations by looking
 * through all resources before each submission instead of being told. */
#ifdef HOST_DRIVER_SCANS_RESIDENCY
static void residency_changed(Device *) {}
#else
static void residency_changed(Device *dev) { dev->residencyChanged = true; }
#endif

HRESULT runtime_device_create(Device *dev)
{
   dev->hContext = reinterpret_cast<HANDLE>(uintptr_t(0x3d));
   return S_OK;
}
void runtime_device_destroy(Device *dev) { dev->hContext = nullptr; }
void runtime_copy_callbacks(D3DDDI_DEVICECALLBACKS *out, const D3DDDI_DEVICECALLBACKS *in) { *out = *in; }

HRESULT runtime_private_create(Device *dev, D3D10DDI_HRTRESOURCE resource, uint64_t bytes, RuntimeResource **out)
{
   auto *p = new (std::nothrow) RuntimeResource;
   if (!p) return E_OUTOFMEMORY;
   p->dev = dev;
   p->runtime = resource;
   p->size = bytes;
   p->resident = true;
   ++runtime_counters.allocations;
   alive.insert(p);
   *out = p;
   return S_OK;
}
// A recording can be abandoned before residency is restored. Drop its
// pending entries on destruction too, as in tgd3d_runtime.cpp.
static void unlink_use(RuntimeResource *p)
{
   if (!p->usedLink) return;
   *p->usedLink = p->nextUsed;
   if (p->nextUsed) p->nextUsed->usedLink = p->usedLink;
   p->nextUsed = nullptr;
   p->usedLink = nullptr;
}
HRESULT runtime_destroy(RuntimeResource *p)
{
   ++runtime_counters.destroyed;
   HOST_CHECK(alive.erase(p));
   unlink_use(p);
   delete p;
   return S_OK;
}
HRESULT runtime_make_resident(Device *dev, RuntimeResource *p)
{
   if (!p) return S_OK;
   if (!dev || p->dev != dev) return E_INVALIDARG;
   ++runtime_counters.residency_checks;
   AcquireSRWLockExclusive(&p->lock);
   const HRESULT hr = p->offered ? DXGI_ERROR_INVALID_CALL : S_OK;
   if (SUCCEEDED(hr)) p->resident = true;
   ReleaseSRWLockExclusive(&p->lock);
   return hr;
}
HRESULT runtime_evict(RuntimeResource *p, uint64_t *bytes, uint64_t *remaining)
{
   *bytes = 0;
   if (remaining) *remaining = 0;
   if (!p || !p->resident || p->offered) return S_OK;
   p->resident = false;
   residency_changed(p->dev);
   *bytes = p->size;
   return S_OK;
}
#ifndef HOST_DRIVER_SCANS_RESIDENCY
void runtime_use(Device *dev, RuntimeResource *p)
{
   if (!p || p->usedLink || (p->resident && !p->offered)) return;
   p->nextUsed = dev->usedAbsent;
   if (p->nextUsed) p->nextUsed->usedLink = &p->nextUsed;
   p->usedLink = &dev->usedAbsent;
   dev->usedAbsent = p;
}
HRESULT prepare_resource_residency(Device *dev, ResidencyRestore *restore)
{
   if (restore) *restore = {};
   while (RuntimeResource *p = dev->usedAbsent) {
      const HRESULT hr = runtime_make_resident(dev, p);
      if (restore) ++restore->allocations;
      if (FAILED(hr)) return hr;
      unlink_use(p);
   }
   return S_OK;
}
#endif
HRESULT runtime_offer(Device *dev, RuntimeResource *const *list, UINT count, D3DDDI_OFFER_PRIORITY)
{
   if (count) residency_changed(dev);
   for (UINT i = 0; i < count; i++) { list[i]->offered = true; list[i]->resident = false; }
   return S_OK;
}
HRESULT runtime_reclaim(Device *, RuntimeResource *const *list, UINT count, BOOL *discarded)
{
   for (UINT i = 0; i < count; i++) { list[i]->offered = false; if (discarded) discarded[i] = FALSE; }
   return S_OK;
}
bool runtime_requires_resource_lifetime(const RuntimeResource *) { return false; }
bool runtime_is_offered(const RuntimeResource *p) { return p && p->offered; }
bool runtime_is_primary(const RuntimeResource *) { return false; }
bool runtime_primary_external(const RuntimeResource *) { return false; }
bool runtime_is_displayable(const RuntimeResource *) { return false; }
bool runtime_primary_compatible(const RuntimeResource *, const RuntimeResource *) { return false; }
bool runtime_is_tiled_shared(const RuntimeResource *) { return false; }
UINT runtime_shared_layers(const RuntimeResource *) { return 1; }
bool runtime_linear_back_buffer(const Device *, const D3D10DDIARG_CREATERESOURCE *) { return false; }
D3DKMT_HANDLE runtime_allocation(const RuntimeResource *) { return 0; }
void runtime_rebind(RuntimeResource *p, D3D10DDI_HRTRESOURCE runtime) { p->runtime = runtime; }

/* Sharing and scanout have no host counterpart. */
HRESULT runtime_shared_tiled_validate(Device *, const Resource *) { return DXGI_ERROR_UNSUPPORTED; }
HRESULT runtime_shared_tiled_create(Device *, const Resource *, const VkImageCreateInfo &,
                                    const VkMemoryRequirements &, RuntimeResource **) { return DXGI_ERROR_UNSUPPORTED; }
HRESULT runtime_shared_tiled_check(Device *, const RuntimeResource *, const VkImageCreateInfo &,
                                   const VkMemoryRequirements &) { return DXGI_ERROR_UNSUPPORTED; }
HRESULT runtime_shared_create(Device *, const D3D10DDIARG_CREATERESOURCE *, D3D10DDI_HRTRESOURCE,
                              RuntimeResource **, UINT *) { return DXGI_ERROR_UNSUPPORTED; }
HRESULT runtime_shared_open(Device *, const D3D10DDIARG_OPENRESOURCE *, D3D10DDI_HRTRESOURCE, RuntimeResource **,
                            RuntimeSharedDescription *) { return DXGI_ERROR_UNSUPPORTED; }
HRESULT runtime_primary_create(Device *, const D3D10DDIARG_CREATERESOURCE *, D3D10DDI_HRTRESOURCE, RuntimeResource **,
                               UINT *, UINT *, UINT *) { return DXGI_ERROR_UNSUPPORTED; }
HRESULT runtime_set_display_mode(RuntimeResource *, Device *, UINT) { return DXGI_ERROR_UNSUPPORTED; }
void park_image(Device *, ImageStorage &) { HOST_CHECK(!"no host image has a runtime lifetime"); }
void release_parked_images(Device *) {}
void seal_runtime_owners(Device *) {}

static HRESULT bind_memory(Device *dev, const VkMemoryRequirements &req, VkMemoryPropertyFlags flags,
                           VkDeviceMemory *memory)
{
   VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
   info.allocationSize = req.size;
   info.memoryTypeIndex = dev->adapter->vk.findMemoryType(req.memoryTypeBits, flags);
   HOST_CHECK(info.memoryTypeIndex != UINT32_MAX);
   VkMemoryAllocateFlagsInfo address = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
   address.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
   if (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) info.pNext = &address;
   return resource_result(dev->vk.AllocateMemory(dev->vkdev, &info, nullptr, memory));
}
HRESULT runtime_bind_image(Device *dev, RuntimeResource *, VkImage image, VkDeviceMemory *memory, uint32_t *)
{
   VkMemoryRequirements req;
   dev->vk.GetImageMemoryRequirements(dev->vkdev, image, &req);
   const HRESULT hr = bind_memory(dev, req, 0, memory);
   return FAILED(hr) ? hr : resource_result(dev->vk.BindImageMemory(dev->vkdev, image, *memory, 0));
}
HRESULT runtime_bind_buffer(Device *dev, RuntimeResource *, VkBuffer buffer, VkDeviceMemory *memory)
{
   VkMemoryRequirements req;
   dev->vk.GetBufferMemoryRequirements(dev->vkdev, buffer, &req);
   const HRESULT hr = bind_memory(dev, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, memory);
   return FAILED(hr) ? hr : resource_result(dev->vk.BindBufferMemory(dev->vkdev, buffer, *memory, 0));
}

/* The kernel queue belongs to the driver, as for clients without the
 * submission callbacks. */
HRESULT runtime_queue_prepare(Device *, wsi_win32_runtime *) { return DXGI_ERROR_UNSUPPORTED; }
HRESULT runtime_queue_quiesce(Device *) { return S_OK; }
HRESULT runtime_queue_finish(Device *) { return S_OK; }

void dxgi_fill_table(DXGI1_1_DDI_BASE_FUNCTIONS *, bool) {}
void dxgi_fill_presentation12(DXGI1_2_DDI_BASE_FUNCTIONS *table, bool) { dxgi_fill_residency12(table); }
void dxgi_fill_presentation14(DXGI1_4_DDI_BASE_FUNCTIONS *) {}
bool direct_flip_compatible(Device *, const Resource *, const Resource *) { return false; }

}

/* ------------------------------------------------------------------ */

namespace host {

Backing runtime_backing(const tgd3d::RuntimeResource *p)
{
   if (!p) return Backing::Usable;
   if (!tgd3d::alive.count(p)) return Backing::Destroyed;
   return p->offered ? Backing::Offered : p->resident ? Backing::Usable : Backing::Evicted;
}

static SRWLOCK async_lock = SRWLOCK_INIT;
static std::unordered_map<HANDLE, AsyncCallbacks *> async_devices;

AsyncCallbacks::AsyncCallbacks(HANDLE device) : m_device(device)
{
   AcquireSRWLockExclusive(&async_lock);
   HOST_CHECK(async_devices.emplace(device, this).second);
   ReleaseSRWLockExclusive(&async_lock);
}
AsyncCallbacks::~AsyncCallbacks()
{
   HOST_CHECK(!m_allowed && !m_inside && allowed == ended);
   AcquireSRWLockExclusive(&async_lock);
   HOST_CHECK(async_devices.erase(m_device) == 1);
   ReleaseSRWLockExclusive(&async_lock);
}
HRESULT AsyncCallbacks::set(BOOL allow)
{
   HOST_CHECK(NtCurrentTeb() == m_owner && !m_inside && m_allowed != bool(allow));
   if (allow && FAILED(refusal)) return refusal;
   ++(allow ? allowed : ended);
   m_allowed = allow;
   if (changed) changed(allow);
   return S_OK;
}
void AsyncCallbacks::enter()
{
   const bool other = NtCurrentTeb() != m_owner;
   HOST_CHECK(m_allowed == other && !m_inside++);
   foreign += other;
}
void AsyncCallbacks::leave() { HOST_CHECK(!--m_inside); }

/* A call back into the runtime. */
class FromDriver {
public:
   explicit FromDriver(HANDLE device)
   {
      AcquireSRWLockExclusive(&async_lock);
      if (const auto known = async_devices.find(device); known != async_devices.end()) m_rules = known->second;
      ReleaseSRWLockExclusive(&async_lock);
      if (m_rules) m_rules->enter();
   }
   ~FromDriver() { if (m_rules) m_rules->leave(); }

private:
   AsyncCallbacks *m_rules = nullptr;
};

static HRESULT APIENTRY create_fence(HANDLE h, D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *args)
{
   const FromDriver call(h);
   HOST_CHECK(args->Info.Type == D3DDDI_MONITORED_FENCE);
   Fence *f = fence_create();
   args->hSyncObject = f->handle;
   args->Info.MonitoredFence.FenceValueCPUVirtualAddress = const_cast<uint64_t *>(&f->value);
   return S_OK;
}
static HRESULT APIENTRY destroy_fence(HANDLE h, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *args)
{
   const FromDriver call(h);
   complete_submissions(0);
   fence_destroy(args->hSyncObject);
   return S_OK;
}
static HRESULT APIENTRY wait_fence(HANDLE h, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *args)
{
   const FromDriver call(h);
   ++runtime_counters.gates;
   for (UINT i = 0; i < args->ObjectCount; i++)
      runtime_wait(args->ObjectHandleArray[i], args->MonitoredFenceValueArray[i]);
   return S_OK;
}
static HRESULT APIENTRY signal_fence(HANDLE h, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *args)
{
   const FromDriver call(h);
   ++runtime_counters.signals;
   for (UINT i = 0; i < args->ObjectCount; i++)
      runtime_signal(args->ObjectHandleArray[i], args->MonitoredFenceValueArray[i]);
   return S_OK;
}
void fill_callbacks(D3DDDI_DEVICECALLBACKS *c)
{
   *c = {};
   c->pfnCreateSynchronizationObject2Cb = create_fence;
   c->pfnDestroySynchronizationObjectCb = destroy_fence;
   c->pfnWaitForSynchronizationObjectFromGpuCb = wait_fence;
   c->pfnSignalSynchronizationObjectFromGpuCb = signal_fence;
   /* Present, which is what the driver looks at. runtime_offer() and
    * runtime_evict() here do not go through them. */
   c->pfnOfferAllocationsCb = [](HANDLE, const D3DDDICB_OFFERALLOCATIONS *) APIENTRY -> HRESULT { return E_FAIL; };
   c->pfnEvictCb = [](HANDLE, D3DDDICB_EVICT *) APIENTRY -> HRESULT { return E_FAIL; };
}

Adapter::Adapter()
{
   state.luid = adapter_luid;
   if (FAILED(state.vk.open(adapter_luid))) {
      fprintf(stderr, "adapter: %s\n", state.vk.failure);
      abort();
   }
}
Adapter::~Adapter()
{
   HOST_CHECK(!state.undrainedDevices);
   state.vk.close();
}

static void APIENTRY set_error(D3D10DDI_HRTCORELAYER layer, HRESULT hr)
{
   auto *device = static_cast<Device11 *>(layer.handle);
   device->error = hr;
   ++device->errors;
}
static void APIENTRY amortize(D3D10DDI_HRTCORELAYER layer) { ++static_cast<Device11 *>(layer.handle)->amortized; }

Device11::Device11(Adapter &adapter, bool threads)
{
   fill_callbacks(&callbacks);
   core.pfnSetErrorCb = set_error;
   core.pfnPerformAmortizedProcessingCb = amortize;
   D3D10DDIARG_CREATEDEVICE args = {};
   args.hRTDevice.handle = this;
   args.Interface = D3D11_1_DDI_INTERFACE_VERSION;
   args.pKTCallbacks = &callbacks;
   args.p11_1DeviceFuncs = &ddi;
   args.hDrvDevice.pDrvPrivate = &slot;
   args.DXGIBaseDDI.pDXGIBaseCallbacks = &dxgi_callbacks;
   args.DXGIBaseDDI.pDXGIDDIBaseFunctions3 = &dxgi;
   args.hRTCoreLayer.handle = this;
   args.p11UMCallbacks = &core;
   args.Flags = 2u << 4 | (threads ? 0 : D3D10DDI_CREATEDEVICE_FLAG_DISABLE_EXTRA_THREAD_CREATION);
   args.ppfnRetrieveSubObject = &retrieve;
   const HRESULT hr = tgd3d::CreateDevice({&adapter.state}, &args);
   if (FAILED(hr)) {
      fprintf(stderr, "CreateDevice: 0x%08x\n", (unsigned)hr);
      abort();
   }
   handle.pDrvPrivate = &slot;
}
Device11::~Device11()
{
   ddi.pfnDestroyDevice(handle);
   HOST_CHECK(!slot.state);
}

}
