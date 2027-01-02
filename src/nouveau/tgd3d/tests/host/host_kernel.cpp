/* SPDX-License-Identifier: MIT
 *
 * What is behind the callbacks of the Direct3D runtime: the GPU's contexts,
 * monitored fences, allocations and GPU addresses.
 *
 * Windows is friendlier than this. Here a paging operation has no effect
 * before somebody waits for it, most of them at least, and until then neither
 * the memory nor the address can be given back. What the driver evicts cannot
 * be reached by the GPU from the same moment on, nor what it offers once the
 * work before that is done, and nothing may be left when its device goes.
 */
#include "host_support.h"

#include "nouveau/vulkan/nvkmd/windows/allocation_abi.h"
#include "nouveau/vulkan/nvkmd/windows/submit_abi.h"

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <unordered_map>
#include <unwind.h>
#include <vector>

extern "C" const char __executable_start, etext;

namespace host {

KernelConfig kernel_config;
KernelCounters kernel_counters;
uint64_t submissions;

namespace {

std::atomic<bool> gone{false};
std::atomic<uint64_t> moments{0};
uint64_t last_moment = UINT64_MAX;
/* The same for memory, for which any thread of the driver may ask. */
std::atomic<uint64_t> asked{0}, last_asked{UINT64_MAX};
std::atomic<bool> missing{false}, recent{false};

bool reached(const Fence *f, uint64_t value) { return __atomic_load_n(&f->value, __ATOMIC_ACQUIRE) >= value; }
void set(Fence *f, uint64_t value) { __atomic_store_n(&f->value, value, __ATOMIC_RELEASE); }

/* ------------------------------------------------------------------ */
/* Contexts                                                             */

struct Step {
   enum Kind { Wait, Signal, Work, Runtime } kind;
   Fence *fence;
   uint64_t value; /* the number of a submission for Work, and of the last one before it for Runtime */
};
struct Context {
   HANDLE device; /* of the runtime's, for which it works. Null: none */
   std::deque<Step> steps;
   bool working = false; /* the last thing which it got was work, whether that is done or not */
};
std::map<HANDLE, Context> contexts; /* the oldest one first */
HANDLE newest;
HANDLE accepted_in; /* the context of the newest submission */
size_t outstanding;
std::vector<Fence *> fences;

Context &context(HANDLE h)
{
   const auto known = contexts.find(h);
   HOST_CHECK(known != contexts.end());
   return known->second;
}

/* All contexts of a device have to do things in the order in which it has asked
 * for them. Nothing but fences ties two devices together. */

/* The first submission of this device which is not done yet. */
uint64_t oldest_work(HANDLE device)
{
   uint64_t oldest = submissions + 1;
   for (const auto &c : contexts) {
      if (c.second.device != device) continue;
      for (const Step &s : c.second.steps)
         if (s.kind == Step::Work) { oldest = std::min(oldest, s.value); break; }
   }
   return oldest;
}

/* The last submission before the first thing which the runtime has asked for
 * with this device and not got yet. */
uint64_t before_runtime(HANDLE device)
{
   uint64_t first = UINT64_MAX;
   for (const auto &c : contexts) {
      if (c.second.device != device) continue;
      for (const Step &s : c.second.steps)
         if (s.kind == Step::Runtime) { first = std::min(first, s.value); break; }
   }
   return first;
}

/* How far a paging queue has to get before the newest submission can run,
 * whatever else happens. The contexts go on as far as they can while it stays
 * where it is. Then it moves to the next value which one of them waits for.
 * Several of them may signal a fence: whoever waits for that goes on with the
 * first signal, and not only when all have done what is in front of theirs. */
uint64_t needed(const Fence *paged)
{
   uint64_t have = __atomic_load_n(&paged->value, __ATOMIC_ACQUIRE);
   const auto last = contexts.find(accepted_in);
   if (last == contexts.end()) return have;
   const auto &own = last->second.steps;
   const auto newest_work = std::find_if(own.begin(), own.end(), [](const Step &s) { return s.kind == Step::Work && s.value == submissions; });
   if (newest_work == own.end()) return have; /* it is done */

   std::map<const Fence *, uint64_t> signaled;
   std::map<HANDLE, size_t> at;
   const auto waits = [&](const Step &s) {
      if (s.kind != Step::Wait || reached(s.fence, s.value)) return false;
      if (s.fence == paged) return s.value > have;
      return !s.fence->wanted && signaled[s.fence] < s.value; /* any other paging queue may be as far as it likes */
   };
   for (;;) {
      uint64_t next = UINT64_MAX;
      for (bool more = true; more;) {
         more = false;
         next = UINT64_MAX;
         for (const auto &c : contexts) {
            const auto &steps = c.second.steps;
            size_t &i = at[c.first];
            for (; i < steps.size() && !waits(steps[i]); i++, more = true) {
               if (&steps[i] == &*newest_work) return have;
               if (steps[i].kind == Step::Signal) signaled[steps[i].fence] = std::max(signaled[steps[i].fence], steps[i].value);
            }
            if (i < steps.size() && steps[i].fence == paged) next = std::min(next, steps[i].value);
         }
      }
      HOST_CHECK(next != UINT64_MAX); /* or it would never run */
      have = next;
   }
}

/* ------------------------------------------------------------------ */
/* Memory                                                               */

constexpr uint64_t PAGE = 4096, BLOCK = 65536;

struct Allocation {
   HANDLE device;
   uint64_t size;
   uint8_t *cpu;
   unsigned resident = 0, locks = 0;
   unsigned paged = 0; /* so many things the paging queue has yet to do with it */
   bool offered = false, taken = false;
   uint64_t offered_after = 0; /* the last submission which may still use it */
   std::vector<uint64_t> mappings;
};
struct Mapping {
   uint64_t end, offset;
   uint64_t number; /* an address can be used again, this can not */
   D3DKMT_HANDLE allocation;
   bool done;  /* the paging queue has got to it */
   bool bound; /* the GPU gets there */
};
struct Range { uint64_t end; HANDLE device; };
struct Paging { uint64_t value; std::function<void()> effect; };
struct PagingQueue {
   D3DKMT_HANDLE handle;
   Fence *fence;
   uint64_t last = 0;
   std::deque<Paging> pending;
};

std::unordered_map<D3DKMT_HANDLE, Allocation> allocations;
D3DKMT_HANDLE last_allocation = 0x80000000u;
std::vector<D3DKMT_HANDLE> offered; /* and not taken yet, if they still are */
uint64_t resident_bytes;
/* One address space for the process. Its lower half is NVK's, which takes care
 * of it by itself on this system. */
constexpr uint64_t FIRST = UINT64_C(1) << 38;
std::map<uint64_t, Range> reserved;
std::map<uint64_t, Mapping> mapped;
uint64_t next_address = FIRST;
std::multimap<uint64_t, uint64_t> left_behind; /* size, address: what may be used again */
std::map<HANDLE, PagingQueue> paging; /* one for a device */

/* Lets the GPU reach what it is allowed to, and only that. */
void refresh(const Allocation &a)
{
   for (const uint64_t address : a.mappings) {
      Mapping &m = mapped.at(address);
      const bool wanted = m.done && a.resident && !a.taken;
      if (wanted == m.bound) continue;
      m.bound = wanted;
      if (hooks.mapped) hooks.mapped(address, m.end - address, wanted ? a.cpu + m.offset : nullptr);
   }
}

void take_offered()
{
   offered.erase(std::remove_if(offered.begin(), offered.end(), [&](D3DKMT_HANDLE handle) {
      const auto a = allocations.find(handle);
      if (a == allocations.end() || !a->second.offered) return true;
      if (a->second.offered_after >= oldest_work(a->second.device)) return false;
      a->second.taken = true;
      refresh(a->second);
      return true;
   }), offered.end());
}

template<typename T> bool overlaps(const std::map<uint64_t, T> &list, uint64_t address, uint64_t end)
{
   auto after = list.lower_bound(end);
   return after != list.begin() && std::prev(after)->second.end > address;
}

uint64_t pick(uint64_t first, uint64_t end, uint64_t size, uint64_t alignment)
{
   if (kernel_config.reuse) {
      for (auto [i, last] = left_behind.equal_range(size); i != last; ++i) {
         const uint64_t address = i->second;
         if (address % alignment || address < first || address + size > end) continue;
         left_behind.erase(i);
         return address;
      }
   }
   const uint64_t address = (std::max(first, next_address) + alignment - 1) & ~(alignment - 1);
   if (address > end || size > end - address) return 0;
   /* With a page nobody may use behind it. Seldom is something at a
    * multiple of more than what was asked for. */
   next_address = address + size + PAGE;
   return address;
}

void unmap(uint64_t address)
{
   const auto m = mapped.find(address);
   HOST_CHECK(m != mapped.end());
   if (m->second.bound && hooks.mapped) hooks.mapped(address, m->second.end - address, nullptr);
   auto &list = allocations.at(m->second.allocation).mappings;
   list.erase(std::find(list.begin(), list.end(), address));
   /* One in a reserved range leaves with that. */
   if (!overlaps(reserved, address, m->second.end)) left_behind.emplace(m->second.end - address, address);
   mapped.erase(m);
}

void destroy(D3DKMT_HANDLE handle)
{
   Allocation &a = allocations.at(handle);
   while (!a.mappings.empty()) unmap(a.mappings.back());
   if (a.resident) resident_bytes -= a.size;
   munmap(a.cpu, a.size);
   allocations.erase(handle);
   ++kernel_counters.destroyed;
}

/* ------------------------------------------------------------------ */
/* Paging. What has gone by the time it is there is left alone.         */

void finish_paging(PagingQueue &q, uint64_t value)
{
   HOST_CHECK(value <= q.last); /* or nobody would ever get there */
   while (!q.pending.empty() && q.pending.front().value <= value) {
      q.pending.front().effect();
      q.pending.pop_front();
   }
   if (!reached(q.fence, value)) set(q.fence, value);
}

HRESULT page(PagingQueue &q, uint64_t *fence, const std::vector<D3DKMT_HANDLE> &handles, std::function<void()> effect)
{
   q.fence->queued = *fence = ++q.last;
   for (const D3DKMT_HANDLE handle : handles) ++allocations.at(handle).paged;
   q.pending.push_back({q.last, [handles, effect] {
      for (const D3DKMT_HANDLE handle : handles)
         if (const auto a = allocations.find(handle); a != allocations.end()) --a->second.paged;
      effect();
   }});
   /* Now and then all is done by the time the call returns. */
   ++kernel_counters.paging;
   if (!kernel_config.prompt || kernel_counters.paging % kernel_config.prompt) return E_PENDING;
   finish_paging(q, q.last);
   /* Every other time there is no value to wait for either. */
   if (kernel_counters.paging / kernel_config.prompt % 2) *fence = 0;
   return S_OK;
}

PagingQueue *paging_queue(HANDLE device, D3DKMT_HANDLE handle)
{
   const auto known = paging.find(device);
   return known != paging.end() && known->second.handle == handle ? &known->second : nullptr;
}

Allocation *allocation(HANDLE device, D3DKMT_HANDLE handle)
{
   const auto known = allocations.find(handle);
   return known != allocations.end() && known->second.device == device ? &known->second : nullptr;
}

}

/* ------------------------------------------------------------------ */

HANDLE context_create(HANDLE device)
{
   static uintptr_t last = 0x3d0000;
   newest = reinterpret_cast<HANDLE>(++last);
   contexts[newest].device = device;
   return newest;
}
HANDLE newest_context() { return newest; }
HANDLE context_device(HANDLE h) { return context(h).device; }
void context_destroy(HANDLE h)
{
   complete_submissions(0);
   HOST_CHECK(context(h).steps.empty()); /* or it would never be done */
   contexts.erase(h);
   if (newest == h) newest = nullptr;
   if (accepted_in == h) accepted_in = nullptr;
}
void context_wait(HANDLE h, Fence *f, uint64_t value)
{
   HOST_CHECK(f && value <= f->queued); /* or this context would never go on */
   context(h).steps.push_back({Step::Wait, f, value});
   context(h).working = false;
}
void context_signal(HANDLE h, Fence *f, uint64_t value)
{
   HOST_CHECK(f && value > f->queued);
   f->queued = value;
   context(h).steps.push_back({Step::Signal, f, value});
   context(h).working = false;
}
void context_work(HANDLE h)
{
   context(h).steps.push_back({Step::Work, nullptr, ++submissions});
   context(h).working = true;
   accepted_in = h;
   ++outstanding;
   if (hooks.accepted) hooks.accepted(submissions);
}
void context_runtime(HANDLE h)
{
   if (gone) return;
   context(h).steps.push_back({Step::Runtime, nullptr, submissions});
   context(h).working = false;
   complete_submissions(outstanding);
}

void complete_submissions(size_t owed)
{
   const auto ready = [owed](const Step &s) {
      if (s.kind == Step::Work) return outstanding > owed;
      if (s.kind == Step::Wait && !reached(s.fence, s.value) && s.fence->wanted) s.fence->wanted(s.value);
      return s.kind != Step::Wait || reached(s.fence, s.value);
   };
   for (bool more = true; more;) {
      more = false;
      for (auto &c : contexts) {
         auto &steps = c.second.steps;
         while (!steps.empty() && ready(steps.front())) {
            const Step s = steps.front();
            steps.pop_front();
            more = true;
            if (s.kind == Step::Signal) set(s.fence, s.value);
            if (s.kind == Step::Runtime) HOST_CHECK(oldest_work(c.second.device) > s.value);
            if (s.kind != Step::Work) continue;
            HOST_CHECK(s.value <= before_runtime(c.second.device)); /* and not the other way round either */
            if (hooks.completing) hooks.completing(s.value);
            --outstanding;
            take_offered();
         }
      }
   }
}
size_t outstanding_submissions() { return outstanding; }
void page_ahead()
{
   for (auto &q : paging)
      if (const uint64_t value = needed(q.second.fence); !reached(q.second.fence, value)) finish_paging(q.second, value);
}
size_t not_paged()
{
   const auto c = contexts.find(accepted_in);
   const auto q = c == contexts.end() ? paging.end() : paging.find(c->second.device);
   if (q == paging.end()) return 0;
   const uint64_t there = needed(q->second.fence);
   const auto &pending = q->second.pending;
   return std::count_if(pending.begin(), pending.end(), [there](const Paging &p) { return p.value > there; });
}

Fence *fence_create()
{
   auto *f = new Fence;
   size_t i = 0;
   while (i < fences.size() && fences[i]) ++i;
   if (i == fences.size()) fences.push_back(nullptr);
   fences[i] = f;
   f->handle = 0x40000000u + i;
   return f;
}
Fence *fence_from_handle(uint32_t handle)
{
   const uint32_t i = handle - 0x40000000u;
   return i < fences.size() ? fences[i] : nullptr;
}
void fence_destroy(uint32_t handle)
{
   Fence *f = fence_from_handle(handle);
   HOST_CHECK(f && !f->shared);
   for (const auto &c : contexts)
      for (const Step &s : c.second.steps) HOST_CHECK(s.fence != f);
   fences[handle - 0x40000000u] = nullptr;
   delete f;
}
void fence_signal(Fence *f, uint64_t value)
{
   f->queued = std::max(f->queued, value);
   set(f, value);
   complete_submissions(outstanding);
}
bool fence_wait(Fence *f, uint64_t value)
{
   if (!reached(f, value) && f->wanted) f->wanted(value);
   while (!reached(f, value)) {
      const size_t before = outstanding;
      complete_submissions(before ? before - 1 : 0);
      if (outstanding == before) return reached(f, value);
   }
   return true;
}

void kernel_remove(uint64_t after) { last_moment = moments + after; }
void kernel_moment()
{
   if (moments++ != last_moment) return;
   gone = true;
   for (auto &c : contexts) {
      c.second.steps.clear();
      c.second.working = false;
   }
   outstanding = 0;
   for (auto &q : paging) q.second.pending.clear();
   for (Fence *f : fences) {
      if (!f) continue;
      f->queued = UINT64_MAX;
      set(f, UINT64_MAX);
   }
}
uint64_t kernel_moments() { return moments; }
bool kernel_gone() { return gone; }
void kernel_return()
{
   for (const auto &c : contexts) HOST_CHECK(!gone || !c.second.device); /* they never come back */
   gone = false;
   moments = 0;
   last_moment = UINT64_MAX;
   missing = recent = false;
   asked = 0;
   last_asked = UINT64_MAX;
}

void memory_fail(uint64_t after) { last_asked = asked + after; }
std::vector<uint32_t> *memory_places;
static std::mutex places_lock;
/* The few functions of the program which the innermost calls come from, as one
 * number. It is the same in each run: where the libraries are is not. */
static uint32_t memory_place()
{
   struct Walk { uint32_t place = 0; unsigned frames = 0; } walk;
   _Unwind_Backtrace([](_Unwind_Context *context, void *data) -> _Unwind_Reason_Code {
      auto &walk = *static_cast<Walk *>(data);
      const uintptr_t at = _Unwind_GetIP(context), start = uintptr_t(&__executable_start);
      if (at < start || at >= uintptr_t(&etext)) return _URC_NO_REASON;
      if (walk.frames++ > 2) /* these are here */
         walk.place = (walk.place ^ uint32_t(at - start)) * 0x9e3779b1u;
      return walk.frames < 9 ? _URC_NO_REASON : _URC_END_OF_STACK;
   }, &walk);
   return walk.place;
}
bool memory_moment()
{
   if (__builtin_expect(memory_places != nullptr, false)) {
      const Outside here;
      const uint32_t place = memory_place();
      const std::lock_guard<std::mutex> lock(places_lock);
      memory_places->push_back(place);
   }
   if (asked++ != last_asked) return false;
   return missing = recent = true;
}
uint64_t memory_moments() { return asked; }
bool memory_failed() { return missing; }
bool memory_recent() { return recent; }
void memory_over() { recent = false; }

Backing backing(uint32_t handle)
{
   if (!handle) return Backing::Usable;
   const auto known = allocations.find(handle);
   if (known == allocations.end()) return Backing::Destroyed;
   return known->second.offered ? Backing::Offered : known->second.resident ? Backing::Usable : Backing::Evicted;
}

void kernel_check_device(HANDLE device)
{
   for (const auto &a : allocations) HOST_CHECK(a.second.device != device);
   for (const auto &r : reserved) HOST_CHECK(r.second.device != device);
   for (const auto &c : contexts) HOST_CHECK(c.second.device != device);
   for (const auto *f : fences) HOST_CHECK(!f || f->device != device);
   HOST_CHECK(!paging.count(device));
}

/* ------------------------------------------------------------------ */
/* Who may call                                                         */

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
   const Outside here;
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

namespace {

/* A call back into the runtime, which passes most of them on to the kernel. */
class FromDriver {
public:
   explicit FromDriver(HANDLE device)
   {
      AcquireSRWLockExclusive(&async_lock);
      if (const auto known = async_devices.find(device); known != async_devices.end()) m_rules = known->second;
      ReleaseSRWLockExclusive(&async_lock);
      if (m_rules) m_rules->enter();
      kernel_moment();
   }
   ~FromDriver() { if (m_rules) m_rules->leave(); }

private:
   const Outside m_outside;
   AsyncCallbacks *m_rules = nullptr;
};

/* ------------------------------------------------------------------ */
/* Callbacks                                                            */

bool refused()
{
   kernel_counters.refused += gone;
   return gone;
}

HRESULT APIENTRY create_context(HANDLE h, D3DDDICB_CREATECONTEXTVIRTUAL *args)
{
   const FromDriver call(h);
   HOST_CHECK(!args->NodeOrdinal && args->EngineAffinity == 1);
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   args->hContext = context_create(h);
   ++kernel_counters.contexts;
   return S_OK;
}
HRESULT APIENTRY destroy_context(HANDLE h, const D3DDDICB_DESTROYCONTEXT *args)
{
   const FromDriver call(h);
   HOST_CHECK(context(args->hContext).device == h);
   context_destroy(args->hContext);
   return S_OK;
}

HRESULT APIENTRY create_fence(HANDLE h, D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *args)
{
   const FromDriver call(h);
   HOST_CHECK(args->Info.Type == D3DDDI_MONITORED_FENCE);
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   Fence *f = fence_create();
   f->device = h;
   f->value = f->queued = args->Info.MonitoredFence.InitialFenceValue;
   args->hSyncObject = f->handle;
   args->Info.MonitoredFence.FenceValueCPUVirtualAddress = const_cast<uint64_t *>(&f->value);
   return S_OK;
}
HRESULT APIENTRY destroy_fence(HANDLE h, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *args)
{
   const FromDriver call(h);
   complete_submissions(0);
   fence_destroy(args->hSyncObject);
   return S_OK;
}
HRESULT APIENTRY gpu_wait(HANDLE h, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *args)
{
   const FromDriver call(h);
   HOST_CHECK(context(args->hContext).device == h);
   if (refused()) return D3DDDIERR_DEVICEREMOVED;
   ++kernel_counters.gates;
   for (UINT i = 0; i < args->ObjectCount; i++) {
      Fence *f = fence_from_handle(args->ObjectHandleArray[i]);
      kernel_counters.page_gates += f && f->wanted;
      context_wait(args->hContext, f, args->MonitoredFenceValueArray[i]);
   }
   complete_submissions(outstanding);
   return S_OK;
}
HRESULT APIENTRY gpu_signal(HANDLE h, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *args)
{
   const FromDriver call(h);
   HOST_CHECK(context(args->hContext).device == h);
   if (refused()) return D3DDDIERR_DEVICEREMOVED;
   ++kernel_counters.signals;
   for (UINT i = 0; i < args->ObjectCount; i++)
      context_signal(args->hContext, fence_from_handle(args->ObjectHandleArray[i]), args->MonitoredFenceValueArray[i]);
   complete_submissions(outstanding);
   return S_OK;
}
/* What tgd3d has recorded without NVK, whose own submissions are in
 * queue_submit2() in host_vulkan.cpp. */
HRESULT APIENTRY submit(HANDLE h, const D3DDDICB_SUBMITCOMMAND *args)
{
   const FromDriver call(h);
   HOST_CHECK(args->BroadcastContextCount == 1 && context(args->BroadcastContext[0]).device == h);
   HOST_CHECK(args->Commands && args->CommandLength && !((args->Commands | args->CommandLength) & 3) &&
              args->CommandLength <= TG_GPU_SUBMIT_MAX_BYTES && args->NumPrimaries <= D3DDDI_MAX_WRITTEN_PRIMARIES);
   const auto *request = static_cast<const tg_gpu_submit_request *>(args->pPrivateDriverData);
   HOST_CHECK(args->PrivateDriverDataSize == sizeof(*request) + args->CommandLength);
   HOST_CHECK(request->version == TG_GPU_SUBMIT_ABI && request->size == args->PrivateDriverDataSize &&
              request->command_bytes == args->CommandLength && !request->reserved);
   if (refused()) return D3DDDIERR_DEVICEREMOVED;
   if (kernel_config.fail && kernel_config.fail(KernelCall::Submit)) return E_OUTOFMEMORY;
   ++kernel_counters.submits;
   if (hooks.words)
      hooks.words(args->Commands, reinterpret_cast<const uint32_t *>(request + 1), args->CommandLength / 4,
                  context(args->BroadcastContext[0]).working);
   context_work(args->BroadcastContext[0]);
   complete_submissions(kernel_config.latency);
   return S_OK;
}
HRESULT APIENTRY cpu_wait(HANDLE h, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *args)
{
   const FromDriver call(h);
   if (kernel_config.fail && kernel_config.fail(KernelCall::CpuWait)) return E_OUTOFMEMORY;
   ++kernel_counters.cpu_waits;
   /* Whether this finds the device gone or the fence there is a matter of luck. */
   if (gone && kernel_counters.cpu_waits % 2) return D3DDDIERR_DEVICEREMOVED;
   for (UINT i = 0; i < args->ObjectCount; i++) {
      Fence *f = fence_from_handle(args->ObjectHandleArray[i]);
      HOST_CHECK(f && f->device == h);
      if (fence_wait(f, args->FenceValueArray[i])) continue;
      HOST_CHECK(args->hAsyncEvent); /* or this call would not return */
      return S_OK;
   }
   if (args->hAsyncEvent) SetEvent(args->hAsyncEvent);
   return S_OK;
}
HRESULT APIENTRY cpu_signal(HANDLE h, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU *args)
{
   const FromDriver call(h);
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   for (UINT i = 0; i < args->ObjectCount; i++) {
      Fence *f = fence_from_handle(args->ObjectHandleArray[i]);
      HOST_CHECK(f && f->device == h && args->FenceValueArray[i] > f->queued);
      fence_signal(f, args->FenceValueArray[i]);
   }
   return S_OK;
}

HRESULT APIENTRY create_paging_queue(HANDLE h, D3DDDICB_CREATEPAGINGQUEUE *args)
{
   const FromDriver call(h);
   static D3DKMT_HANDLE last = 0x7000;
   HOST_CHECK(!paging.count(h) && !args->PhysicalAdapterIndex);
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   PagingQueue &q = paging[h];
   q.handle = ++last;
   q.fence = fence_create();
   q.fence->device = h;
   q.fence->wanted = [&q](uint64_t value) { finish_paging(q, value); };
   args->hPagingQueue = q.handle;
   args->hSyncObject = q.fence->handle;
   args->FenceValueCPUVirtualAddress = const_cast<uint64_t *>(&q.fence->value);
   return S_OK;
}
HRESULT APIENTRY destroy_paging_queue(HANDLE h, const D3DDDI_DESTROYPAGINGQUEUE *args)
{
   const FromDriver call(h);
   PagingQueue *q = paging_queue(h, args->hPagingQueue);
   HOST_CHECK(q);
   finish_paging(*q, q->last);
   fence_destroy(q->fence->handle);
   paging.erase(h);
   return S_OK;
}

HRESULT APIENTRY allocate(HANDLE h, D3DDDICB_ALLOCATE *args)
{
   const FromDriver call(h);
   /* Nothing is shared with another device, and nothing is on a display. */
   if (args->hResource || args->pPrivateDriverData || args->NumAllocations != 1) return E_NOTIMPL;
   D3DDDI_ALLOCATIONINFO2 &info = *args->pAllocationInfo2;
   const auto *request = static_cast<const tg_gpu_allocation_request *>(info.pPrivateDriverData);
   if (info.Flags.Primary || info.PrivateDriverDataSize != sizeof(*request)) return E_NOTIMPL;
   HOST_CHECK(request->version == TG_GPU_ALLOCATION_ABI && request->flags == TG_GPU_ALLOCATION_CPU_VISIBLE &&
              request->bytes && !(request->bytes % PAGE));
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   if (kernel_config.fail && kernel_config.fail(KernelCall::Allocate)) return E_OUTOFMEMORY;
   void *cpu = mmap(nullptr, request->bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   if (cpu == MAP_FAILED) return E_OUTOFMEMORY;
   info.hAllocation = last_allocation += 0x40;
   Allocation &a = allocations[info.hAllocation];
   a.device = h;
   a.size = request->bytes;
   a.cpu = static_cast<uint8_t *>(cpu);
   ++kernel_counters.allocations;
   return S_OK;
}
/* Windows defers it until what has been queued before is done, unless it hears
 * that nobody uses the memory. Here pfnDeallocateCb says so too: otherwise
 * nobody would notice a driver which is too early. */
HRESULT free_allocations(HANDLE h, HANDLE resource, UINT count, const D3DKMT_HANDLE *handles, bool now)
{
   HOST_CHECK(!resource && count);
   for (UINT i = 0; i < count; i++) {
      const Allocation *a = allocation(h, handles[i]);
      HOST_CHECK(a && !a->locks && (!now || !a->paged || gone));
      if (!now) complete_submissions(0);
      destroy(handles[i]);
   }
   return S_OK;
}
HRESULT APIENTRY deallocate(HANDLE h, const D3DDDICB_DEALLOCATE *args)
{
   const FromDriver call(h);
   return free_allocations(h, args->hResource, args->NumAllocations, args->HandleList, true);
}
HRESULT APIENTRY deallocate2(HANDLE h, const D3DDDICB_DEALLOCATE2 *args)
{
   const FromDriver call(h);
   return free_allocations(h, args->hResource, args->NumAllocations, args->HandleList, args->Flags.AssumeNotInUse);
}

HRESULT APIENTRY make_resident(HANDLE h, D3DDDI_MAKERESIDENT *args)
{
   const FromDriver call(h);
   PagingQueue *q = paging_queue(h, args->hPagingQueue);
   HOST_CHECK(q && args->NumAllocations == 1 && !args->Flags.MustSucceed);
   const D3DKMT_HANDLE handle = args->AllocationList[0];
   Allocation *a = allocation(h, handle);
   HOST_CHECK(a && !a->offered);
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   ++kernel_counters.residency;
   if (kernel_config.fail && kernel_config.fail(KernelCall::MakeResident)) return E_OUTOFMEMORY;
   if (kernel_config.budget && !a->resident && resident_bytes + a->size > kernel_config.budget) {
      ++kernel_counters.over_budget;
      args->NumBytesToTrim = resident_bytes + a->size - kernel_config.budget;
      /* It may not have to be, but it can: nothing is really scarce here. */
      if (!args->Flags.CantTrimFurther) return E_OUTOFMEMORY;
   }
   return page(*q, &args->PagingFenceValue, {handle}, [handle] {
      const auto a = allocations.find(handle);
      if (a == allocations.end()) return;
      if (!a->second.resident++) resident_bytes += a->second.size;
      refresh(a->second);
   });
}
HRESULT APIENTRY evict(HANDLE h, D3DDDICB_EVICT *args)
{
   const FromDriver call(h);
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   for (UINT i = 0; i < args->NumAllocations; i++) {
      Allocation *a = allocation(h, args->AllocationList[i]);
      HOST_CHECK(a && a->resident && !a->paged);
      if (--a->resident) continue;
      resident_bytes -= a->size;
      refresh(*a);
      ++kernel_counters.evictions;
   }
   args->NumBytesToTrim = kernel_config.budget && resident_bytes > kernel_config.budget ? resident_bytes - kernel_config.budget : 0;
   return S_OK;
}
HRESULT APIENTRY offer(HANDLE h, const D3DDDICB_OFFERALLOCATIONS *args)
{
   const FromDriver call(h);
   HOST_CHECK(!args->pResources);
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   for (UINT i = 0; i < args->NumAllocations; i++) {
      Allocation *a = allocation(h, args->HandleList[i]);
      HOST_CHECK(a && !a->offered && !a->locks && !a->paged);
      a->offered = true;
      a->offered_after = submissions;
      offered.push_back(args->HandleList[i]);
      ++kernel_counters.offers;
   }
   take_offered();
   return S_OK;
}
HRESULT APIENTRY reclaim(HANDLE h, D3DDDICB_RECLAIMALLOCATIONS2 *args)
{
   const FromDriver call(h);
   PagingQueue *q = paging_queue(h, args->PagingQueue);
   HOST_CHECK(q && !args->pResources);
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   std::vector<D3DKMT_HANDLE> handles(args->HandleList, args->HandleList + args->NumAllocations);
   for (UINT i = 0; i < args->NumAllocations; i++) {
      const Allocation *a = allocation(h, handles[i]);
      HOST_CHECK(a && a->offered);
      if (args->pDiscarded) args->pDiscarded[i] = FALSE;
   }
   return page(*q, &args->PagingFenceValue, handles, [handles] {
      for (const D3DKMT_HANDLE handle : handles) {
         const auto a = allocations.find(handle);
         if (a == allocations.end()) continue;
         a->second.offered = a->second.taken = false;
         refresh(a->second);
      }
   });
}
HRESULT APIENTRY lock(HANDLE h, D3DDDICB_LOCK2 *args)
{
   const FromDriver call(h);
   Allocation *a = allocation(h, args->hAllocation);
   HOST_CHECK(a && !a->offered && !a->paged); /* this driver does not reach for it before */
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   if (kernel_config.fail && kernel_config.fail(KernelCall::Lock)) return E_OUTOFMEMORY;
   ++a->locks;
   args->pData = a->cpu;
   return S_OK;
}
HRESULT APIENTRY unlock(HANDLE h, const D3DDDICB_UNLOCK2 *args)
{
   const FromDriver call(h);
   Allocation *a = allocation(h, args->hAllocation);
   HOST_CHECK(a && a->locks);
   --a->locks;
   return S_OK;
}

HRESULT APIENTRY reserve_address(HANDLE h, D3DDDI_RESERVEGPUVIRTUALADDRESS *args)
{
   const FromDriver call(h);
   HOST_CHECK(!args->hAdapter && !args->BaseAddress && args->Size); /* the runtime knows the adapter */
   if ((args->MinimumAddress | args->MaximumAddress | args->Size) % BLOCK) return E_INVALIDARG;
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   if (kernel_config.fail && kernel_config.fail(KernelCall::Reserve)) return E_OUTOFMEMORY;
   const uint64_t address = pick(std::max(args->MinimumAddress, FIRST), args->MaximumAddress, args->Size, BLOCK);
   if (!address) return E_OUTOFMEMORY;
   HOST_CHECK(!overlaps(reserved, address, address + args->Size) && !overlaps(mapped, address, address + args->Size));
   reserved[address] = {address + args->Size, h};
   args->VirtualAddress = address;
   ++kernel_counters.reservations;
   return S_OK;
}
HRESULT APIENTRY map_address(HANDLE h, D3DDDI_MAPGPUVIRTUALADDRESS *args)
{
   const FromDriver call(h);
   PagingQueue *q = paging_queue(h, args->hPagingQueue);
   const Allocation *a = allocation(h, args->hAllocation);
   const uint64_t offset = args->OffsetInPages * PAGE, size = args->SizeInPages * PAGE;
   HOST_CHECK(q && a && size && !args->Protection.NoAccess && !args->Protection.Zero);
   if (offset > a->size || size > a->size - offset || args->BaseAddress % PAGE) return E_INVALIDARG;
   if (gone) return D3DDDIERR_DEVICEREMOVED;
   if (kernel_config.fail && kernel_config.fail(KernelCall::Map)) return E_OUTOFMEMORY;
   uint64_t address = args->BaseAddress;
   if (address) {
      /* All of it has to be in one range which is reserved, or in none. */
      if (overlaps(mapped, address, address + size)) return E_INVALIDARG;
      if (overlaps(reserved, address, address + size)) {
         const auto r = std::prev(reserved.upper_bound(address + size - 1));
         if (r->first > address || r->second.end < address + size || r->second.device != h) return E_INVALIDARG;
      }
   } else {
      const uint64_t end = args->MaximumAddress ? args->MaximumAddress : UINT64_C(1) << 39;
      address = pick(std::max(args->MinimumAddress, FIRST), end, size, PAGE);
      if (!address) return E_OUTOFMEMORY;
      HOST_CHECK(!overlaps(reserved, address, address + size) && !overlaps(mapped, address, address + size));
   }
   const uint64_t number = ++kernel_counters.maps;
   mapped[address] = {address + size, offset, number, args->hAllocation, false, false};
   allocations.at(args->hAllocation).mappings.push_back(address);
   args->VirtualAddress = address;
   return page(*q, &args->PagingFenceValue, {args->hAllocation}, [address, number] {
      const auto m = mapped.find(address);
      if (m == mapped.end() || m->second.number != number) return;
      m->second.done = true;
      refresh(allocations.at(m->second.allocation));
   });
}
/* Windows would ignore what the paging queue has yet to do there. This driver
 * does not rely on that, and frees nothing before it is done. */
HRESULT APIENTRY free_address(HANDLE h, const D3DDDICB_FREEGPUVIRTUALADDRESS *args)
{
   const FromDriver call(h);
   const uint64_t address = args->BaseAddress, end = address + args->Size;
   ++kernel_counters.frees;
   const auto r = reserved.find(address);
   if (r == reserved.end()) {
      const auto m = mapped.find(address);
      HOST_CHECK(m != mapped.end() && m->second.end == end && (m->second.done || gone));
      unmap(address);
      return S_OK;
   }
   HOST_CHECK(r->second.end == end && r->second.device == h);
   for (auto m = mapped.lower_bound(address); m != mapped.end() && m->first < end; m = mapped.lower_bound(address)) {
      HOST_CHECK(m->second.done || gone);
      unmap(m->first);
   }
   reserved.erase(r);
   left_behind.emplace(end - address, address);
   return S_OK;
}

}

void fill_callbacks(D3DDDI_DEVICECALLBACKS *c)
{
   *c = {};
   c->pfnCreateContextVirtualCb = create_context;
   c->pfnDestroyContextCb = destroy_context;
   c->pfnCreateSynchronizationObject2Cb = create_fence;
   c->pfnDestroySynchronizationObjectCb = destroy_fence;
   c->pfnWaitForSynchronizationObjectFromGpuCb = gpu_wait;
   c->pfnSignalSynchronizationObjectFromGpuCb = gpu_signal;
   c->pfnWaitForSynchronizationObjectFromCpuCb = cpu_wait;
   c->pfnSignalSynchronizationObjectFromCpuCb = cpu_signal;
   c->pfnCreatePagingQueueCb = create_paging_queue;
   c->pfnDestroyPagingQueueCb = destroy_paging_queue;
   c->pfnAllocateCb = allocate;
   c->pfnDeallocateCb = deallocate;
   c->pfnDeallocate2Cb = deallocate2;
   c->pfnMakeResidentCb = make_resident;
   c->pfnEvictCb = evict;
   c->pfnOfferAllocationsCb = offer;
   c->pfnReclaimAllocations2Cb = reclaim;
   c->pfnLock2Cb = lock;
   c->pfnUnlock2Cb = unlock;
   c->pfnReserveGpuVirtualAddressCb = reserve_address;
   c->pfnMapGpuVirtualAddressCb = map_address;
   c->pfnFreeGpuVirtualAddressCb = free_address;
   c->pfnSubmitCommandCb = submit;
}

}
