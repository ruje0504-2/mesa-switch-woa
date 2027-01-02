/* SPDX-License-Identifier: MIT
 *
 * What a host program needs around the tgd3d sources: the controls of the
 * Win32 and runtime stand-ins, and of the Vulkan layer between tgd3d and the
 * NVK build it renders with. See README.md.
 */
#ifndef TGD3D_HOST_SUPPORT_H
#define TGD3D_HOST_SUPPORT_H

#include "tgd3d.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>

#define HOST_CHECK(expr)                                                       \
   do {                                                                        \
      if (!(expr)) {                                                           \
         fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr);            \
         abort();                                                              \
      }                                                                        \
   } while (0)

namespace host {

/* ------------------------------------------------------------------ */
/* host_windows.cpp                                                     */

/* Interlocked operations made by critical sections so far. */
extern uint64_t section_entries;
/* What an ETW session would ask for; zero disables the provider. */
void trace_control(uint8_t level, uint64_t keyword);
extern std::atomic<uint64_t> trace_enabled_queries, trace_writes, trace_events[128]; /* the last ones by number */
/* Gets the first part of every event, on whatever thread that happens. */
extern std::function<void(unsigned number, const void *data, size_t bytes)> trace_seen;
/* What RtlDllShutdownInProgress() says. */
extern bool exiting;
/* The system has no memory to give to VirtualAlloc(). */
extern bool refuse_memory;
/* How many processors the process seems to have: HOST_PROCESSORS or one, with
 * which the driver has no threads of its own and does everything in order. */
extern unsigned processors;
/* Threads the driver has made and which have not left yet, the handles it has
 * of them, the references to its module that it has to give back, and how many
 * threads it can still make. */
extern std::atomic<int> driver_threads, thread_handles, module_references, thread_budget;
extern std::atomic<unsigned> late_wakes; /* so many waits run out just when somebody ends them */
extern thread_local bool driver_thread; /* is this one of them? */
/* Around what the driver calls, and around those of its functions which make a
 * device or have one go. Compilers take it that operator new looks at nothing,
 * GCC since 15, and would not write the depth of a function which only makes
 * an object. */
struct Outside {
   Outside() { depth = depth + 1; }
   ~Outside() { depth = depth - 1; }
   static thread_local volatile unsigned depth;
};
struct Inside {
   Inside() { depth = depth + 1; }
   ~Inside() { depth = depth - 1; }
   static thread_local volatile unsigned depth;
};
/* Whether this thread is in the driver, and not in anything which that has
 * called. All other functions take the lock of `living_device`. */
bool in_driver();
extern const tgd3d::Device *living_device;

/* ------------------------------------------------------------------ */
/* host_vulkan.cpp                                                      */

struct VulkanConfig {
   const char *library = nullptr;
   /* Submissions the "GPU" still owes when a new one arrives. */
   unsigned latency = 0;
   bool count = false;     /* count calls per entry point; costs time */
   bool listings = false;  /* have the driver keep the listings of shaders */
   bool objects = false;   /* everything has to be destroyed before the device */
   bool dry = false;       /* nothing executes the commands; the results of queries are what their memory holds */
};
void vulkan_configure(const VulkanConfig &config);
void vulkan_latency(unsigned submissions); /* the rest stays: threads of the driver may be reading it */
PFN_vkVoidFunction VKAPI_PTR get_instance_proc_addr(VkInstance instance, const char *name);
constexpr uint64_t adapter_luid = UINT64_C(0x54e9d000aa55);

/* Shaders compiled by threads of the application and by those of the driver. */
extern std::atomic<uint64_t> compiled[2];
/* Did UAM compile this one, rather than the Vulkan driver? */
bool compiled_by_uam(VkShaderEXT shader);

struct CallCount { const char *name; uint64_t calls; };
const CallCount *call_counts(unsigned *count);
void reset_call_counts();

/* Bytes copied to and from mapped GPU memory; only programs linked with
 * host_memory.cpp count them. */
struct MemoryCounters {
   uint64_t written = 0, read = 0;
   bool enabled() const;
};
extern MemoryCounters memory_counters;
bool mapped_gpu_memory(const void *address);

extern uint64_t counter_queries, counter_waits;
extern uint64_t driver_allocations; /* times NVK has allocated memory for the driver */

/* A transfer tgd3d records. NVK runs those from memory to memory or to an
 * image as one compute dispatch each. What it does for the others is up to it,
 * so while somebody follows them they lie between two fills of `marker`, with
 * twice their `value` and with one more. */
struct Transfer {
   enum Kind { CopyBuffer, FillBuffer, BufferToImage, ImageToBuffer, ImageToImage, Blit } kind;
   VkBuffer src = VK_NULL_HANDLE, dst = VK_NULL_HANDLE;
   VkImage image = VK_NULL_HANDLE;  /* the one, or the source */
   VkImage target = VK_NULL_HANDLE; /* the other one */
   VkBufferCopy range = {};         /* buffer copies and fills */
   VkBufferImageCopy region = {};   /* between an image and memory */
   VkImageCopy copy = {};
   VkImageBlit blit = {};
   uint32_t value = 0;
   VkBuffer marker = VK_NULL_HANDLE;
};
/* What a program can follow about the work given to the driver. */
struct Hooks {
   std::function<void(VkCommandBuffer)> begin;                  /* recording starts anew */
   std::function<void(VkCommandBuffer, const Transfer &)> transfer;
   std::function<void(VkCommandBuffer)> submitting;             /* before the driver sees it */
   /* Or words which the driver submits by itself, behind the last ones if
    * nothing else has got into their context since. */
   std::function<void(uint64_t address, const uint32_t *words, uint32_t count, bool continues)> words;
   std::function<void(uint64_t)> accepted;                      /* it has the number `submissions` */
   /* The fences of a submission are about to signal. Everything it uses has
    * to stay intact until then, so a program may run it as late as this. */
   std::function<void(uint64_t)> completing;
   /* Memory of the driver's own which the GPU can reach from now on, or not
    * any more if there is no address for the CPU. */
   std::function<void(uint64_t address, uint64_t bytes, void *cpu)> mapped;
};
extern Hooks hooks;
/* Whether one of the images which there are is what somebody looks for. This
 * needs VulkanConfig::objects. */
bool any_image(const std::function<bool(VkImage)> &wanted);

/* Failures. Each takes effect once, `after` further calls from now. */
enum class Fault { None, SubmitLost, CounterError, CounterRemoved, OutOfMemory };
void inject(Fault fault, const char *entry = nullptr, unsigned after = 0);

/* ------------------------------------------------------------------ */
/* host_kernel.cpp                                                      */

/* A monitored fence as the runtime hands it out: the CPU sees `value`. */
struct Fence {
   volatile uint64_t value = 0;
   uint64_t queued = 0; /* last value something has promised to signal */
   uint32_t handle = 0;
   unsigned shared = 0; /* handles of the process to it which are open */
   HANDLE device = nullptr; /* the runtime's, if it is one of its own */
   std::function<void(uint64_t)> wanted; /* somebody waits for this value */
};
Fence *fence_create();
Fence *fence_from_handle(uint32_t handle);
void fence_destroy(uint32_t handle);
void fence_signal(Fence *fence, uint64_t value); /* by the CPU */
/* Has as much work done as it takes. False if nobody will signal that. */
bool fence_wait(Fence *fence, uint64_t value);

/* The GPU's contexts, for a device of the runtime or none. Each does one thing
 * after the other. Work is a submission: the next one gets the next number.
 * What the runtime does in one, like a Present, needs all work of the same
 * device up to now, in whichever context: that has to be done when it gets its
 * turn, and nothing that comes later. Of other devices that is not expected:
 * there has to be a fence if one of them matters. */
HANDLE context_create(HANDLE device);
HANDLE newest_context(); /* null if it has been destroyed */
HANDLE context_device(HANDLE context);
void context_destroy(HANDLE context); /* when it is through with everything */
void context_wait(HANDLE context, Fence *fence, uint64_t value);
void context_signal(HANDLE context, Fence *fence, uint64_t value);
void context_work(HANDLE context);
void context_runtime(HANDLE context);
extern uint64_t submissions;
/* Completes everything but the newest `owed` submissions. */
void complete_submissions(size_t owed);
size_t outstanding_submissions();
/* About the newest submission, and what has to be over before it can begin:
 * that is what its own context does before, and what another one does before it
 * signals what that waits for. If several may signal it, only what they have
 * in common counts, as it goes on with the first one. */
/* For a program which has the GPU do its work as soon as it is accepted: lets
 * the paging queue get as far as something there waits for it, and no further. */
void page_ahead();
/* How much of what the paging queue has been asked for with the same device is
 * neither done nor waited for there. */
size_t not_paged();

/* Set before a device is created, or while the driver is not at work. */
enum class KernelCall { Allocate, MakeResident, Reserve, Map, Lock, Submit, CpuWait };
struct KernelConfig {
   unsigned latency = 0;  /* submissions the GPU still owes when a new one arrives, see VulkanConfig */
   unsigned prompt = 4;   /* with every so many-th request the paging queue is through with all of them when the call returns. 0: never */
   bool reuse = false;    /* addresses which are free are the first to be used again */
   uint64_t budget = 0;   /* more bytes than this are not resident without the driver having tried to do with less */
   std::function<bool(KernelCall)> fail; /* true: there is no memory for this one */
};
extern KernelConfig kernel_config;
struct KernelCounters {
   uint64_t allocations = 0, destroyed = 0, residency = 0, over_budget = 0, evictions = 0, offers = 0;
   uint64_t reservations = 0, maps = 0, frees = 0, paging = 0, cpu_waits = 0, gates = 0, signals = 0, submits = 0;
   uint64_t contexts = 0, page_gates = 0; /* the gates which are for a paging queue */
   uint64_t refused = 0; /* submissions, signals and waits for a GPU which has gone */
};
extern KernelCounters kernel_counters;
/* What the GPU may do with an allocation right now. None at all belongs to the
 * driver, and is always usable. */
enum class Backing { Usable, Evicted, Offered, Destroyed };
Backing backing(uint32_t allocation);
/* Stops the program if there still is something of this device's. */
void kernel_check_device(HANDLE device);

/* The GPU goes away, as after a reset which ends all of its devices. That
 * happens at one of the moments when the driver could notice, after so many
 * others: whenever it calls the runtime, or the kernel through NVK, and when the
 * program says so. Nothing the GPU has been given gets any further then, every
 * fence has all its bits set, and the driver can only give things back. */
void kernel_remove(uint64_t after);
void kernel_moment();
uint64_t kernel_moments(); /* since the last kernel_return() */
bool kernel_gone();
/* There is a GPU again, for the devices which are made from now on. */
void kernel_return();
/* The memory of the CPU has an end as well. One allocation of the driver's fails,
 * after so many others, in a program where these ask for it, see host_stream.cpp.
 * The driver may do without, have the call fail or give up the device. But
 * whatever it does goes for all of it: the GPU, which is still there, never gets
 * only a part of something, and no exception leaves the driver. */
void memory_fail(uint64_t after);
bool memory_moment();      /* is it this one? */
/* Notes from where the driver asks each time, as long as there is such a list. */
extern std::vector<uint32_t> *memory_places;
uint64_t memory_moments(); /* since the last kernel_return() too, after which there is enough again */
bool memory_failed();
/* Only the call in which that happens may say so. A program tells this whenever
 * calls of its have succeeded. */
bool memory_recent();
void memory_over();
/* Is there a reason for which a call may fail that is right? */
inline bool trouble() { return kernel_gone() || memory_failed(); }
/* What a program throws to leave alone what it was doing with such a device. */
struct Gone {};
/* What a driver says about it. The codes of DXGI's interface are for what an
 * application calls. */
constexpr bool removal(HRESULT hr) { return hr == D3DDDIERR_DEVICEREMOVED; }
/* Of a function which creates something, and for that asks NVK. Most of Vulkan
 * has no other word for it than that there is no memory. */
constexpr bool not_made(HRESULT hr) { return removal(hr) || hr == E_OUTOFMEMORY; }

/* Callback table of the kernel-mode thunks. */
void fill_callbacks(D3DDDI_DEVICECALLBACKS *callbacks);
/* Who may call back the runtime of a Direct3D 9 device, which is the handle
 * here: one thread at a time, and that is the one which made this unless it
 * has allowed another one with pfnSetAsyncCallbacksCb. */
struct AsyncCallbacks {
   explicit AsyncCallbacks(HANDLE device);
   ~AsyncCallbacks();
   HRESULT set(BOOL allow);
   void enter();
   void leave();

   HRESULT refusal = S_OK;            /* what the driver gets when it asks */
   std::function<void(BOOL)> changed; /* called before this has returned */
   unsigned allowed = 0, ended = 0;   /* so many times */
   std::atomic<unsigned> foreign{0};  /* callbacks from other threads */

private:
   const HANDLE m_device;
   struct _TEB *const m_owner = NtCurrentTeb();
   std::atomic<bool> m_allowed{false};
   std::atomic<int> m_inside{0};
};

/* ------------------------------------------------------------------ */
/* host_runtime.cpp                                                     */

/* The GPU of a benchmark does nothing, but the results of queries have to be
 * there. One which the driver reads without Vulkan is if it has a time. To be
 * called when something has been submitted. */
template<typename Device> auto answer_queries(Device *dev, int) -> decltype(void(dev->queries[0].pools[0]->reports))
{
   for (auto &counter : dev->queries) {
      for (auto *pool : counter.pools) {
         auto *report = pool->reports ? reinterpret_cast<uint64_t *>(pool->reports.cpu()) : nullptr;
         for (uint32_t i = 0; report && i < pool->used; i++) report[2 * i + 1] = 1;
      }
   }
}
template<typename Device> void answer_queries(Device *, long) { }

struct Adapter {
   tgd3d::Adapter state;
   Adapter();
   ~Adapter();
   /* Opens one again and again, and each time there is no memory for another
    * thing which that takes. How many are there? */
   static unsigned without_memory();
};

/* A Direct3D 11.1 device over the shipped DDI table. Gone is thrown if there
 * is none because the GPU has gone, or there is no memory. */
struct Device11 {
   explicit Device11(Adapter &adapter, bool threads = true); /* may the driver have some? */
   ~Device11();
   tgd3d::Device *state() const { return slot.state; }
   void flush(); /* and what the runtime does behind that in its context */

   D3D11_1DDI_DEVICEFUNCS ddi = {};
   DXGI1_2_DDI_BASE_FUNCTIONS dxgi = {};
   D3D10DDI_HDEVICE handle = {};
   HRESULT error = S_OK; /* last SetErrorCb */
   unsigned errors = 0, amortized = 0;
   bool removed = false; /* the driver has said that the GPU is gone */
   bool denied = false;  /* or that something is not possible as there is no memory */

private:
   tgd3d::DeviceSlot slot = {};
   D3DDDI_DEVICECALLBACKS callbacks = {};
   D3D11DDI_CORELAYER_DEVICECALLBACKS core = {};
   DXGI_DDI_BASE_CALLBACKS dxgi_callbacks = {};
   PFND3D11_1DDI_RETRIEVESUBOBJECT retrieve = nullptr;
};

}

#endif
