/* SPDX-License-Identifier: MIT
 *
 * build.py ... shim_contracts. What the stream checks take for granted: that
 * the stand-ins for the GPU's contexts and memory notice what they are there
 * for, and that the driver gets along with them when something does not work.
 * Include the Vulkan layer here to substitute the underlying submit without
 * opening a device or adding test entry points to the layer.
 */
#include "host_vulkan.cpp"

#include "nouveau/vulkan/nvkmd/windows/allocation_abi.h"

#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static VkResult VKAPI_CALL submit(VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence)
{
   static unsigned attempts;
   return attempts++ ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static void submit_contract()
{
   using namespace host;
   driver_submit = submit;
   VkSemaphore first{}, second{}, alias{};
   for (auto out : {&first, &second, &alias})
      HOST_CHECK(create_semaphore({}, nullptr, nullptr, out) == VK_SUCCESS);
   Fence *f = S(first)->fence, *g = S(second)->fence;
   VkImportSemaphoreWin32HandleInfoKHR imported{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
   imported.semaphore = alias;
   imported.handle = reinterpret_cast<HANDLE>(reinterpret_cast<uintptr_t>(f) | 1);
   HOST_CHECK(import_semaphore({}, &imported) == VK_SUCCESS && S(alias)->fence == f);
   VkSemaphoreSignalInfo initial{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
   initial.semaphore = first;
   initial.value = 2;
   HOST_CHECK(signal_semaphore({}, &initial) == VK_SUCCESS);
   Batch pending;
   HOST_CHECK(!pending.can_signal(f, 2) && pending.can_signal(f, 3));
   pending.signals.push_back({f, 3});
   HOST_CHECK(!pending.can_signal(S(alias)->fence, 3) && !pending.can_signal(S(alias)->fence, 4));
   HOST_CHECK(pending.can_signal(g, 3));

   VkSemaphoreSubmitInfo signals[2]{};
   for (auto &s : signals) {
      s.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
      s.value = 3;
      s.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
   }
   signals[0].semaphore = alias;
   signals[1].semaphore = second;
   VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
   info.signalSemaphoreInfoCount = 2;
   info.pSignalSemaphoreInfos = signals;
   kernel_config.latency = 1;
   HOST_CHECK(queue_submit2({}, 1, &info, {}) == VK_ERROR_OUT_OF_HOST_MEMORY);
   HOST_CHECK(f->value == 2 && f->queued == 2 && !g->value && !g->queued);
   HOST_CHECK(!submissions && !outstanding_submissions());
   HOST_CHECK(queue_submit2({}, 1, &info, {}) == VK_SUCCESS);
   HOST_CHECK(submissions == 1 && outstanding_submissions() == 1);
   HOST_CHECK(f->value == 2 && f->queued == 3 && !g->value && g->queued == 3);
   complete_submissions(0);
   HOST_CHECK(f->value == 3 && g->value == 3 && !outstanding_submissions());
   destroy_semaphore({}, alias, nullptr);
   destroy_semaphore({}, second, nullptr);
   destroy_semaphore({}, first, nullptr);
}

/* Each context does one thing after the other, whatever the others do. */
static void context_contract()
{
   using namespace host;
   const HANDLE a = context_create(nullptr), b = context_create(nullptr);
   HOST_CHECK(a != b && newest_context() == b);
   Fence *f = fence_create(), *g = fence_create();
   std::vector<uint64_t> done;
   hooks.completing = [&](uint64_t number) { done.push_back(number); };
   const uint64_t first = submissions + 1;
   context_work(a);
   context_signal(a, f, 1);
   context_wait(b, f, 1);
   context_work(b);
   context_signal(b, g, 1);
   context_wait(a, g, 1);
   context_work(a);
   complete_submissions(3);
   HOST_CHECK(done.empty() && !f->value && outstanding_submissions() == 3);
   complete_submissions(2);
   HOST_CHECK(done == std::vector<uint64_t>{first} && f->value == 1 && !g->value);
   HOST_CHECK(fence_wait(g, 1) && done.size() == 2 && done[1] == first + 1 && outstanding_submissions() == 1);
   /* Nobody has promised this one, and looking for it leaves nothing to do. */
   HOST_CHECK(!fence_wait(g, 2) && done.size() == 3 && !outstanding_submissions());
   context_destroy(b);
   context_destroy(a);
   fence_destroy(g->handle);
   fence_destroy(f->handle);
   hooks.completing = nullptr;
}

/* Does it stop the program? That is tried with another one. */
static bool refused(const std::function<void()> &what)
{
   fflush(nullptr);
   const pid_t other = fork();
   HOST_CHECK(other >= 0);
   if (!other) {
      const rlimit none = {};
      if (setrlimit(RLIMIT_CORE, &none) || !freopen("/dev/null", "w", stderr)) _exit(1);
      what();
      _exit(0);
   }
   int status;
   HOST_CHECK(waitpid(other, &status, 0) == other);
   return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}

/* The runtime gets its turn in the order in which a device has been asked for
 * things, or that is an error. Two devices have nothing to do with each other
 * unless there is a fence between them. */
static void device_contract()
{
   using namespace host;
   int one, other;
   const HANDLE a = context_create(&one), b = context_create(&other), c = context_create(&one);
   HOST_CHECK(context_device(a) == &one && context_device(b) == &other && context_device(c) == &one);
   Fence *f = fence_create(), *g = fence_create();
   std::vector<uint64_t> done;
   hooks.completing = [&](uint64_t number) { done.push_back(number); };

   /* A Flush without anything to submit, while the other device is late. */
   const uint64_t first = submissions + 1;
   context_work(a);
   context_runtime(b);
   context_signal(b, g, 1);
   complete_submissions(outstanding_submissions());
   HOST_CHECK(g->value == 1 && done.empty() && outstanding_submissions() == 1);
   /* One with something before it, which the other device overtakes. */
   context_work(b);
   context_runtime(b);
   context_work(a);
   complete_submissions(1);
   HOST_CHECK(done == std::vector<uint64_t>({first, first + 2}));
   complete_submissions(0);
   HOST_CHECK(done.size() == 3 && done[2] == first + 1);
   /* A fence between them counts. */
   context_work(a);
   context_signal(a, f, 1);
   context_wait(b, f, 1);
   context_runtime(b);
   context_signal(b, g, 2);
   complete_submissions(outstanding_submissions());
   HOST_CHECK(g->value == 1 && outstanding_submissions() == 1);
   complete_submissions(0);
   HOST_CHECK(g->value == 2 && done.size() == 4);

   /* Two contexts of one device need them. */
   HOST_CHECK(refused([&] {
      context_work(a);
      context_runtime(c);
   }));
   HOST_CHECK(refused([&] {
      context_work(b);
      context_signal(b, f, 2);
      context_wait(c, f, 2);
      context_runtime(c);
      context_work(a);
      complete_submissions(0);
   }));
   context_work(a);
   context_signal(a, f, 2);
   context_wait(c, f, 2);
   context_runtime(c);
   context_signal(c, g, 3);
   context_wait(a, g, 3);
   context_work(a);
   complete_submissions(0);
   HOST_CHECK(g->value == 3 && done.size() == 6 && !outstanding_submissions());

   hooks.completing = nullptr;
   HOST_CHECK(newest_context() == c);
   for (const HANDLE h : {c, b, a}) context_destroy(h);
   HOST_CHECK(!newest_context());
   fence_destroy(g->handle);
   fence_destroy(f->handle);
   kernel_check_device(&one);
   kernel_check_device(&other);
}

/* A device of the runtime's without a driver. */
struct Runtime {
   D3DDDI_DEVICECALLBACKS kt;
   D3DDDICB_CREATEPAGINGQUEUE queue = {};
   std::map<uint64_t, void *> reached; /* what the GPU gets to, and where that is for the CPU */

   Runtime()
   {
      host::fill_callbacks(&kt);
      HOST_CHECK(kt.pfnCreatePagingQueueCb(this, &queue) == S_OK);
      host::hooks.mapped = [this](uint64_t address, uint64_t, void *cpu) {
         HOST_CHECK(cpu ? reached.emplace(address, cpu).second : reached.erase(address) == 1);
      };
      from_now_on();
   }
   ~Runtime()
   {
      D3DDDI_DESTROYPAGINGQUEUE args = {};
      args.hPagingQueue = queue.hPagingQueue;
      HOST_CHECK(kt.pfnDestroyPagingQueueCb(this, &args) == S_OK && reached.empty());
      host::hooks.mapped = nullptr;
      host::kernel_check_device(this);
   }
   /* The next three operations are not over before somebody waits for them. */
   void from_now_on() { host::kernel_counters.paging = 0; }

   D3DKMT_HANDLE allocate(uint64_t bytes)
   {
      tg_gpu_allocation_request request = {TG_GPU_ALLOCATION_ABI, TG_GPU_ALLOCATION_CPU_VISIBLE, bytes};
      D3DDDI_ALLOCATIONINFO2 info = {};
      info.pPrivateDriverData = &request;
      info.PrivateDriverDataSize = sizeof(request);
      D3DDDICB_ALLOCATE args = {};
      args.NumAllocations = 1;
      args.pAllocationInfo2 = &info;
      HOST_CHECK(kt.pfnAllocateCb(this, &args) == S_OK && info.hAllocation);
      return info.hAllocation;
   }
   void deallocate(D3DKMT_HANDLE a)
   {
      D3DDDICB_DEALLOCATE args = {};
      args.NumAllocations = 1;
      args.HandleList = &a;
      HOST_CHECK(kt.pfnDeallocateCb(this, &args) == S_OK);
   }
   void deallocate_in_use(D3DKMT_HANDLE a)
   {
      D3DDDICB_DEALLOCATE2 args = {};
      args.NumAllocations = 1;
      args.HandleList = &a;
      HOST_CHECK(kt.pfnDeallocate2Cb(this, &args) == S_OK);
   }
   HRESULT resident(D3DKMT_HANDLE a, D3DDDI_MAKERESIDENT *args, bool final = false)
   {
      *args = {};
      args->hPagingQueue = queue.hPagingQueue;
      args->NumAllocations = 1;
      args->AllocationList = &a;
      args->Flags.CantTrimFurther = final;
      return kt.pfnMakeResidentCb(this, args);
   }
   void evict(D3DKMT_HANDLE a)
   {
      D3DDDICB_EVICT args = {};
      args.NumAllocations = 1;
      args.AllocationList = &a;
      HOST_CHECK(kt.pfnEvictCb(this, &args) == S_OK);
   }
   HRESULT map(D3DKMT_HANDLE a, uint64_t address, uint64_t pages, D3DDDI_MAPGPUVIRTUALADDRESS *args)
   {
      *args = {};
      args->hPagingQueue = queue.hPagingQueue;
      args->hAllocation = a;
      args->BaseAddress = address;
      args->SizeInPages = pages;
      return kt.pfnMapGpuVirtualAddressCb(this, args);
   }
   HRESULT reserve(uint64_t bytes, uint64_t *address)
   {
      D3DDDI_RESERVEGPUVIRTUALADDRESS args = {};
      args.MaximumAddress = UINT64_C(1) << 39;
      args.Size = bytes;
      const HRESULT hr = kt.pfnReserveGpuVirtualAddressCb(this, &args);
      *address = args.VirtualAddress;
      return hr;
   }
   void free(uint64_t address, uint64_t bytes)
   {
      D3DDDICB_FREEGPUVIRTUALADDRESS args = {};
      args.BaseAddress = address;
      args.Size = bytes;
      HOST_CHECK(kt.pfnFreeGpuVirtualAddressCb(this, &args) == S_OK);
   }
   void wait(uint64_t value)
   {
      D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU args = {};
      args.ObjectCount = 1;
      args.ObjectHandleArray = &queue.hSyncObject;
      args.FenceValueArray = &value;
      HOST_CHECK(kt.pfnWaitForSynchronizationObjectFromCpuCb(this, &args) == S_OK);
   }
};

static void paging_contract()
{
   using namespace host;
   Runtime r;
   D3DDDI_MAKERESIDENT there;
   D3DDDI_MAPGPUVIRTUALADDRESS at, other;
   const D3DKMT_HANDLE a = r.allocate(8192), b = r.allocate(8192);

   /* Nothing before somebody waits, and then only what comes first. */
   HOST_CHECK(backing(a) == Backing::Evicted && r.resident(a, &there) == E_PENDING);
   HOST_CHECK(r.map(a, 0, 2, &at) == E_PENDING && at.PagingFenceValue > there.PagingFenceValue);
   HOST_CHECK(backing(a) == Backing::Evicted && r.reached.empty());
   r.wait(there.PagingFenceValue);
   HOST_CHECK(backing(a) == Backing::Usable && r.reached.empty());
   r.wait(at.PagingFenceValue);
   HOST_CHECK(r.reached.size() == 1 && r.reached.count(at.VirtualAddress));
   /* It is there as long as anybody wants it, see evict(). */
   HOST_CHECK(r.resident(a, &there) == E_PENDING && r.resident(a, &there) == S_OK);
   r.evict(a);
   r.evict(a);
   HOST_CHECK(backing(a) == Backing::Usable && r.reached.size() == 1);
   r.evict(a);
   HOST_CHECK(backing(a) == Backing::Evicted && r.reached.empty());

   /* Offered is something else: the work before that can use it. */
   r.from_now_on();
   HOST_CHECK(r.resident(a, &there) == E_PENDING);
   r.wait(there.PagingFenceValue);
   D3DDDICB_OFFERALLOCATIONS offer = {};
   offer.HandleList = &a;
   offer.NumAllocations = 1;
   const HANDLE context = context_create(&r);
   std::vector<size_t> during;
   hooks.completing = [&](uint64_t) { during.push_back(r.reached.size()); };
   context_work(context);
   HOST_CHECK(r.kt.pfnOfferAllocationsCb(&r, &offer) == S_OK && backing(a) == Backing::Offered && r.reached.size() == 1);
   context_work(context);
   complete_submissions(0);
   HOST_CHECK(during == std::vector<size_t>({1, 0}) && r.reached.empty());
   hooks.completing = nullptr;
   context_destroy(context);
   BOOL discarded = TRUE;
   D3DDDICB_RECLAIMALLOCATIONS2 reclaim = {};
   reclaim.PagingQueue = r.queue.hPagingQueue;
   reclaim.HandleList = &a;
   reclaim.NumAllocations = 1;
   reclaim.pDiscarded = &discarded;
   HOST_CHECK(r.kt.pfnReclaimAllocations2Cb(&r, &reclaim) == E_PENDING && backing(a) == Backing::Offered);
   r.wait(reclaim.PagingFenceValue);
   HOST_CHECK(!discarded && backing(a) == Backing::Usable && r.reached.size() == 1);
   /* There is nothing to wait for, this is the work of another device. */
   int other_device;
   const HANDLE foreign = context_create(&other_device);
   context_work(foreign);
   HOST_CHECK(r.kt.pfnOfferAllocationsCb(&r, &offer) == S_OK && r.reached.empty() && outstanding_submissions() == 1);
   context_destroy(foreign);
   HOST_CHECK(SUCCEEDED(r.kt.pfnReclaimAllocations2Cb(&r, &reclaim)) || reclaim.PagingFenceValue);
   r.wait(reclaim.PagingFenceValue);
   HOST_CHECK(backing(a) == Backing::Usable && r.reached.size() == 1);

   /* A driver gives nothing back while the paging queue has something to do
    * with it, or it says that the memory may be in use. Then an operation is
    * about the mapping which it was for, and not about what has its address by
    * then. */
   r.free(at.VirtualAddress, 8192);
   HOST_CHECK(r.reached.empty());
   kernel_config.reuse = true;
   const D3DKMT_HANDLE gone = r.allocate(8192);
   r.from_now_on();
   HOST_CHECK(r.map(gone, 0, 2, &at) == E_PENDING);
   HOST_CHECK(refused([&] { r.free(at.VirtualAddress, 8192); }) && refused([&] { r.deallocate(gone); }));
   r.deallocate_in_use(gone);
   HOST_CHECK(backing(gone) == Backing::Destroyed && r.resident(b, &there) == E_PENDING);
   HOST_CHECK(r.map(b, 0, 2, &other) == E_PENDING && other.VirtualAddress == at.VirtualAddress);
   r.wait(there.PagingFenceValue);
   HOST_CHECK(r.reached.empty());
   r.wait(other.PagingFenceValue);
   HOST_CHECK(r.reached.size() == 1);
   r.deallocate(b);
   HOST_CHECK(r.reached.empty() && backing(b) == Backing::Destroyed);
   kernel_config.reuse = false;

   /* More than there is room for. */
   const D3DKMT_HANDLE c = r.allocate(4096);
   kernel_config.budget = 8192;
   r.from_now_on();
   HOST_CHECK(r.resident(c, &there) == E_OUTOFMEMORY && there.NumBytesToTrim == 4096 && !there.PagingFenceValue);
   HOST_CHECK(r.resident(c, &there, true) == E_PENDING);
   r.wait(there.PagingFenceValue);
   HOST_CHECK(backing(c) == Backing::Usable);
   kernel_config.budget = 0;
   r.deallocate(c);
   r.deallocate(a);
}

static void address_contract()
{
   using namespace host;
   Runtime r;
   D3DDDI_MAKERESIDENT there;
   D3DDDI_MAPGPUVIRTUALADDRESS at;
   uint64_t range = 0, other = 0;
   HOST_CHECK(r.reserve(65536 + 4096, &range) == E_INVALIDARG && r.reserve(131072, &range) == S_OK && !(range % 65536));
   HOST_CHECK(r.reserve(65536, &other) == S_OK && (other >= range + 131072 || other + 65536 <= range));
   const D3DKMT_HANDLE a = r.allocate(65536), b = r.allocate(65536);
   HOST_CHECK(SUCCEEDED(r.resident(a, &there)) || there.PagingFenceValue);
   HOST_CHECK(SUCCEEDED(r.resident(b, &there)) || there.PagingFenceValue);
   r.wait(there.PagingFenceValue);
   HOST_CHECK(r.map(a, range + 65536, 16, &at) == E_PENDING && at.VirtualAddress == range + 65536);
   /* Until the paging queue is through with it a driver keeps its hands off. */
   D3DDDICB_LOCK2 lock = {};
   lock.hAllocation = a;
   D3DDDICB_OFFERALLOCATIONS offer = {};
   offer.HandleList = &a;
   offer.NumAllocations = 1;
   HOST_CHECK(refused([&] { r.free(range, 131072); }) && refused([&] { r.deallocate(a); }) && refused([&] { r.evict(a); }));
   HOST_CHECK(refused([&] { r.kt.pfnLock2Cb(&r, &lock); }) && refused([&] { r.kt.pfnOfferAllocationsCb(&r, &offer); }));
   r.wait(at.PagingFenceValue);
   HOST_CHECK(r.reached.size() == 1);
   for (const uint64_t wrong : {range + 512, range + 61440, range + 65536, range + 126976, other + 4096})
      HOST_CHECK(r.map(b, wrong, 16, &at) == E_INVALIDARG);
   HOST_CHECK(r.map(b, range, 17, &at) == E_INVALIDARG);
   /* The range outlasts what is mapped there. */
   r.deallocate(a);
   HOST_CHECK(r.reached.empty() && SUCCEEDED(r.map(b, range + 65536, 16, &at)) && r.reached.size() == 1);
   r.free(range, 131072);
   HOST_CHECK(r.reached.empty() && backing(b) == Backing::Usable);
   r.deallocate(b);
   r.free(other, 65536);
}

/* The driver itself, without Vulkan. */
struct Driver {
   tgd3d::Adapter adapter;
   tgd3d::Device dev;
   D3DDDI_DEVICECALLBACKS callbacks;
   std::map<uint64_t, uint64_t> reached;

   Driver()
   {
      host::fill_callbacks(&callbacks);
      tgd3d::runtime_copy_callbacks(&dev.kt, &callbacks);
      dev.adapter = &adapter;
      dev.hRTDevice.handle = this;
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY { abort(); };
      HOST_CHECK(tgd3d::runtime_device_create(&dev) == S_OK);
      host::hooks.mapped = [this](uint64_t address, uint64_t bytes, void *cpu) {
         HOST_CHECK(cpu ? reached.emplace(address, bytes).second : reached.erase(address) == 1);
      };
      dev.vk.Native.first_address = UINT64_C(1) << 38;
      dev.vk.Native.end_address = UINT64_C(1) << 39;
      dev.ownMemory = true;
   }
   ~Driver()
   {
      tgd3d::runtime_device_destroy(&dev);
      host::hooks.mapped = nullptr;
      host::kernel_check_device(this);
      HOST_CHECK(reached.empty());
   }
   tgd3d::RuntimeResource *create(uint64_t bytes = 4096)
   {
      tgd3d::RuntimeResource *p = nullptr;
      HOST_CHECK(tgd3d::runtime_private_create(&dev, {this}, bytes, &p) == S_OK && p);
      return p;
   }
};

static host::Backing state_of(const tgd3d::RuntimeResource *p) { return host::backing(tgd3d::runtime_allocation(p)); }

static void residency_contract()
{
   using namespace tgd3d;
   using host::Backing;
   Driver driver;
   Device &dev = driver.dev;
   constexpr auto priority = D3DDDI_OFFER_PRIORITY_NORMAL;
   RuntimeResource *resource = driver.create();
   uint64_t bytes = 0;
   HOST_CHECK(state_of(resource) == Backing::Usable);
   HOST_CHECK(runtime_offer(&dev, &resource, 1, priority) == S_OK && state_of(resource) == Backing::Offered);
   HOST_CHECK(runtime_make_resident(&dev, resource) == DXGI_ERROR_INVALID_CALL);
   HOST_CHECK(runtime_reclaim(&dev, &resource, 1, nullptr) == S_OK && state_of(resource) == Backing::Usable);
   HOST_CHECK(runtime_evict(resource, &bytes, nullptr) == S_OK && bytes == 4096 && state_of(resource) == Backing::Evicted);
   HOST_CHECK(runtime_make_resident(&dev, resource) == S_OK && state_of(resource) == Backing::Usable);
   HOST_CHECK(runtime_destroy(resource) == S_OK);

   // Discard a recording after residency failed. Destruction can remove
   // entries in the middle and at the head of the pending list.
   RuntimeResource *held[3]{};
   for (auto &p : held) {
      p = driver.create();
      HOST_CHECK(runtime_offer(&dev, &p, 1, priority) == S_OK);
      runtime_use(&dev, p);
      runtime_use(&dev, p);
   }
   HOST_CHECK(prepare_resource_residency(&dev) == DXGI_ERROR_INVALID_CALL);
   HOST_CHECK(runtime_destroy(held[1]) == S_OK);
   HOST_CHECK(runtime_destroy(held[2]) == S_OK && dev.usedAbsent == held[0]);
   HOST_CHECK(runtime_reclaim(&dev, held, 1, nullptr) == S_OK);
   ResidencyRestore restore{};
   HOST_CHECK(prepare_resource_residency(&dev, &restore) == S_OK);
   HOST_CHECK(!dev.usedAbsent && restore.allocations == 1);
   // Reuse the restored entry. The head succeeds and the next entry is
   // still offered. Like the runtime, count both attempts on this pass.
   for (unsigned i = 1; i < 3; ++i) held[i] = driver.create();
   HOST_CHECK(runtime_offer(&dev, held, 3, priority) == S_OK);
   for (auto p : held) runtime_use(&dev, p);
   HOST_CHECK(runtime_reclaim(&dev, &held[2], 1, nullptr) == S_OK);
   HOST_CHECK(prepare_resource_residency(&dev, &restore) == DXGI_ERROR_INVALID_CALL);
   HOST_CHECK(restore.allocations == 2 && dev.usedAbsent == held[1]);
   HOST_CHECK(state_of(held[2]) == Backing::Usable && state_of(held[1]) == Backing::Offered);
   HOST_CHECK(runtime_destroy(held[2]) == S_OK);
   HOST_CHECK(runtime_destroy(held[0]) == S_OK && dev.usedAbsent == held[1]);
   HOST_CHECK(runtime_destroy(held[1]) == S_OK && !dev.usedAbsent);
   HOST_CHECK(prepare_resource_residency(&dev, &restore) == S_OK && !restore.allocations);
}

/* What the driver maps by itself is at its address with one wait, and there
 * is nothing left of what did not get that far. */
static void own_memory_contract()
{
   using namespace tgd3d;
   using host::Backing;
   using host::KernelCall;
   Driver driver;
   Device &dev = driver.dev;
   RuntimeResource *p = nullptr;
   for (const bool reuse : {false, true}) {
      host::kernel_config.reuse = reuse;
      for (const uint64_t alignment : {256u, 4096u, 8192u, 65536u, 1u << 17, 1u << 21}) {
         for (const uint64_t bytes : {1u, 4096u, 65537u, 1u << 20}) {
            const auto before = host::kernel_counters;
            HOST_CHECK(runtime_memory_create(&dev, bytes, alignment, 0, &p) == S_OK);
            const uint64_t address = runtime_memory_address(p), pages = (bytes + 4095) & ~UINT64_C(4095);
            HOST_CHECK(!(address % alignment) && state_of(p) == Backing::Usable);
            HOST_CHECK(driver.reached.size() == 1 && driver.reached.count(address) && driver.reached[address] == pages);
            HOST_CHECK(host::kernel_counters.cpu_waits - before.cpu_waits <= 1);
            HOST_CHECK(host::kernel_counters.reservations - before.reservations == (alignment > 4096));
            uint8_t *cpu = nullptr;
            HOST_CHECK(runtime_memory_map(p, &cpu) == S_OK && cpu);
            cpu[pages - 1] = 1;
            HOST_CHECK(runtime_destroy(p) == S_OK && driver.reached.empty());
         }
      }
      for (const KernelCall call : {KernelCall::Allocate, KernelCall::MakeResident, KernelCall::Reserve, KernelCall::Map}) {
         host::kernel_config.fail = [call](KernelCall c) { return c == call; };
         HOST_CHECK(runtime_memory_create(&dev, 4096, 65536, 0, &p) == E_OUTOFMEMORY && !p && dev.ownMemory);
         HOST_CHECK(host::kernel_counters.allocations == host::kernel_counters.destroyed && driver.reached.empty());
         host::kernel_config.fail = nullptr;
      }
   }
   host::kernel_config.reuse = false;

   /* An idle resource gives way to something new, and comes back when it is
    * used. What the driver has for itself stays. */
   Resource idle;
   idle.dev = &dev;
   idle.kind = ResKind::Image;
   HOST_CHECK(runtime_memory_create(&dev, 65536, 4096, 0, &idle.storage.runtime) == S_OK);
   dev.resources = &idle;
   host::kernel_config.budget = 65536;
   HOST_CHECK(runtime_memory_create(&dev, 65536, 4096, 0, &p) == S_OK && dev.residencyChanged);
   HOST_CHECK(state_of(idle.storage.runtime) == Backing::Evicted && state_of(p) == Backing::Usable);
   HOST_CHECK(driver.reached.size() == 1 && driver.reached.count(runtime_memory_address(p)));
   runtime_use(&dev, idle.storage.runtime);
   HOST_CHECK(prepare_resource_residency(&dev) == S_OK && driver.reached.size() == 2);
   host::kernel_config.budget = 0;
   dev.resources = nullptr;
   HOST_CHECK(runtime_destroy(idle.storage.runtime) == S_OK && runtime_destroy(p) == S_OK);
}

/* What has been asked of the paging queue before a submission has to be done
 * when the GPU gets to that: something in front of it waits, or it is done
 * already. A wait anywhere else does not help. */
static void gate_contract()
{
   using namespace host;
   Runtime other, r; /* the last one sees what the GPU gets to */
   D3DDDI_MAKERESIDENT there;
   D3DDDI_MAPGPUVIRTUALADDRESS at;
   Fence *const paged = fence_from_handle(r.queue.hSyncObject), *const f = fence_create();
   const HANDLE a = context_create(&r), b = context_create(&r), c = context_create(&r), foreign = context_create(&other);
   D3DKMT_HANDLE memory[7];
   const auto ask = [&](unsigned i) {
      memory[i] = r.allocate(4096);
      r.from_now_on();
      HOST_CHECK(r.resident(memory[i], &there) == E_PENDING && r.map(memory[i], 0, 1, &at) == E_PENDING);
   };
   context_work(a);
   HOST_CHECK(!not_paged());
   ask(0);
   HOST_CHECK(not_paged() == 2);
   context_work(foreign);
   HOST_CHECK(!not_paged());
   context_wait(b, paged, at.PagingFenceValue);
   context_work(a);
   page_ahead();
   HOST_CHECK(not_paged() == 2 && r.reached.empty());
   context_signal(b, f, 1);
   context_wait(a, f, 1);
   context_work(a);
   HOST_CHECK(!not_paged() && r.reached.empty());
   page_ahead();
   HOST_CHECK(!not_paged() && r.reached.size() == 1);

   ask(1);
   context_signal(b, f, 2);
   context_wait(b, paged, at.PagingFenceValue); /* too late for what waits for the signal */
   context_wait(a, f, 2);
   context_work(a);
   page_ahead();
   HOST_CHECK(not_paged() == 2 && r.reached.size() == 1);
   context_wait(a, paged, there.PagingFenceValue);
   context_work(a);
   page_ahead();
   HOST_CHECK(not_paged() == 1 && backing(memory[1]) == Backing::Usable && r.reached.size() == 1);
   ask(2);
   r.wait(at.PagingFenceValue);
   context_work(a);
   HOST_CHECK(!not_paged() && r.reached.size() == 3);

   /* Two of them signal the fence. What waits for the first value goes on with
    * whichever signal comes first, and only one of the two waits for memory. */
   ask(3);
   context_signal(b, f, 3);
   context_wait(c, paged, at.PagingFenceValue);
   context_signal(c, f, 4);
   context_wait(a, f, 3);
   context_work(a);
   page_ahead();
   HOST_CHECK(not_paged() == 2 && r.reached.size() == 3);
   context_wait(a, f, 4); /* and for this one that is in the way */
   context_work(a);
   HOST_CHECK(!not_paged() && r.reached.size() == 3);
   page_ahead();
   HOST_CHECK(!not_paged() && r.reached.size() == 4);

   /* If each waits for some, what both wait for is there. It does not matter
    * in which order they do it, or that one waits for another one. */
   ask(4);
   const uint64_t less = at.PagingFenceValue;
   ask(5);
   context_wait(b, paged, at.PagingFenceValue);
   context_signal(b, f, 5);
   context_wait(c, paged, less);
   context_signal(c, f, 6);
   context_wait(b, f, 6);
   context_signal(b, f, 7);
   context_wait(a, f, 5);
   context_work(a);
   HOST_CHECK(not_paged() == 2);
   page_ahead();
   HOST_CHECK(not_paged() == 2 && backing(memory[4]) == Backing::Usable && r.reached.size() == 5);
   context_wait(a, f, 7);
   context_work(a);
   page_ahead();
   HOST_CHECK(!not_paged() && r.reached.size() == 6);

   /* Another device has a paging queue of its own. That one may be in the way
    * as well, but it says nothing about the memory of this one. */
   const D3DKMT_HANDLE theirs = other.allocate(4096);
   ask(6);
   HOST_CHECK(other.resident(theirs, &there) == E_PENDING);
   context_wait(foreign, fence_from_handle(other.queue.hSyncObject), there.PagingFenceValue);
   context_signal(foreign, f, 8);
   context_wait(a, f, 8);
   context_work(a);
   HOST_CHECK(not_paged() == 2 && backing(theirs) == Backing::Evicted);
   page_ahead();
   HOST_CHECK(not_paged() == 2 && backing(theirs) == Backing::Usable && r.reached.size() == 6);
   context_wait(a, paged, at.PagingFenceValue);
   context_work(a);
   HOST_CHECK(!not_paged() && r.reached.size() == 6);
   complete_submissions(0);
   HOST_CHECK(!not_paged() && r.reached.size() == 7); /* the newest one is done */

   /* What is there already is not signaled again. */
   context_work(b);
   context_signal(c, f, 9);
   complete_submissions(outstanding_submissions());
   HOST_CHECK(f->value == 9 && outstanding_submissions() == 1);
   context_wait(b, f, 9);
   context_work(b);
   HOST_CHECK(!not_paged());
   for (const HANDLE h : {a, b, c, foreign}) context_destroy(h);
   HOST_CHECK(!not_paged());
   fence_destroy(f->handle);
   other.deallocate(theirs);
   for (const D3DKMT_HANDLE m : memory) r.deallocate(m);
}

/* The same for the driver. There is no wait if everything has been done early
 * or the CPU has reached for it. */
static void driver_gate_contract()
{
   using namespace tgd3d;
   using host::KernelCall;
   for (const unsigned prompt : {1, 4, 0}) for (const bool gpu : {false, true}) for (const bool mapped : {false, true}) {
      host::kernel_config.prompt = prompt;
      Driver driver;
      Device &dev = driver.dev;
      dev.pagingOnGpu = gpu;
      RuntimeResource *p[5];
      for (auto &one : p) {
         uint8_t *cpu = nullptr;
         HOST_CHECK(runtime_memory_create(&dev, 4096, 65536, 0, &one) == S_OK);
         HOST_CHECK(!mapped || (runtime_memory_map(one, &cpu) == S_OK && cpu));
      }
      const bool late = dev.pagingWanted > *dev.pagingFenceValue;
      HOST_CHECK(late ? gpu && !mapped && prompt != 1 : !gpu || mapped || prompt);
      host::context_work(dev.hContext);
      HOST_CHECK(late ? host::not_paged() : !host::not_paged()); /* somebody has forgotten it */
      const uint64_t before = host::kernel_counters.page_gates;
      HOST_CHECK(gate_paging(&dev) == S_OK && host::kernel_counters.page_gates - before == late);
      host::context_work(dev.hContext);
      HOST_CHECK(!host::not_paged());
      host::page_ahead();
      HOST_CHECK(driver.reached.size() == 5);
      host::complete_submissions(0);
      for (auto *one : p) HOST_CHECK(runtime_destroy(one) == S_OK);
   }

   /* If the CPU cannot wait the address may still be going to be mapped. A
    * range which the driver has reserved goes to nobody else then, and any
    * other address is the kernel's. */
   host::kernel_config.prompt = 0;
   host::kernel_config.reuse = true;
   {
      Driver driver;
      Device &dev = driver.dev;
      dev.pagingOnGpu = true;
      constexpr uint64_t BYTES = 7 * 65536; /* of which there is nothing else to be used again */
      for (const uint64_t alignment : {4096u, 65536u}) {
         RuntimeResource *p = nullptr, *next = nullptr;
         uint8_t *cpu = nullptr;
         HOST_CHECK(runtime_memory_create(&dev, BYTES, alignment, 0, &p) == S_OK);
         const uint64_t address = runtime_memory_address(p), frees = host::kernel_counters.frees;
         host::kernel_config.fail = [](KernelCall c) { return c == KernelCall::CpuWait; };
         HOST_CHECK(runtime_destroy(p) == S_OK && host::kernel_counters.frees == frees);
         HOST_CHECK(host::kernel_counters.allocations == host::kernel_counters.destroyed);
         host::kernel_config.fail = nullptr;
         HOST_CHECK(runtime_memory_create(&dev, BYTES, alignment, 0, &next) == S_OK);
         HOST_CHECK((runtime_memory_address(next) == address) == (alignment == 4096));
         HOST_CHECK(runtime_memory_map(next, &cpu) == S_OK && driver.reached.size() == 1);
         HOST_CHECK(driver.reached.count(runtime_memory_address(next)) && runtime_destroy(next) == S_OK);
         D3DDDICB_FREEGPUVIRTUALADDRESS range = {};
         range.BaseAddress = address;
         range.Size = BYTES;
         HOST_CHECK(alignment == 4096 || driver.callbacks.pfnFreeGpuVirtualAddressCb(&driver, &range) == S_OK);
      }
   }
   host::kernel_config = {};
}

int main()
{
   submit_contract();
   context_contract();
   device_contract();
   paging_contract();
   address_contract();
   residency_contract();
   own_memory_contract();
   gate_contract();
   driver_gate_contract();
   puts("PASS: host queue, paging and residency failures leave their previous state intact");
   return 0;
}
