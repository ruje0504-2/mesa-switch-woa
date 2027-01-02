/* SPDX-License-Identifier: MIT
 *
 * Just enough Win32 to run the tgd3d sources on Linux. Locks and time behave
 * like the originals; modules, events and tracing only do what tgd3d asks.
 */
#include "host_support.h"
#include "util/disk_cache.h"

#include <cerrno>
#include <climits>
#include <cstdarg>
#include <ctime>
#include <linux/futex.h>
#include <linux/membarrier.h>
#include <map>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>

namespace host {
uint64_t section_entries;
std::atomic<uint64_t> trace_enabled_queries, trace_writes, trace_events[128];
std::function<void(unsigned, const void *, size_t)> trace_seen;
bool exiting;
unsigned processors = getenv("HOST_PROCESSORS") ? strtoul(getenv("HOST_PROCESSORS"), nullptr, 10) : 1;
std::atomic<int> driver_threads, thread_handles, module_references, thread_budget{INT_MAX};
std::atomic<unsigned> late_wakes;
thread_local bool driver_thread;
thread_local volatile unsigned Outside::depth, Inside::depth;
const tgd3d::Device *living_device;
static thread_local unsigned sections_held; /* only the driver has any */

/* Older drivers have another lock, and no test in which their memory fails. */
template<typename Device> static auto locked_here(const Device *dev, int) -> decltype(dev->ddiMutex.current.load() != nullptr)
{
   const auto *const by = dev->ddiMutex.current.load(std::memory_order_relaxed);
   return by->thread.load(std::memory_order_relaxed) == NtCurrentTeb() &&
          by->inside.load(std::memory_order_relaxed) != decltype(dev->ddiMutex)::OUTSIDE;
}
template<typename Device> static bool locked_here(const Device *, long) { return false; }

bool in_driver()
{
   if (Outside::depth) return false;
   return Inside::depth || driver_thread || sections_held || (living_device && locked_here(living_device, 0));
}

static PENABLECALLBACK trace_callback;
static void *trace_context;
static uint8_t trace_level;
static uint64_t trace_keyword;
static bool trace_on;

void trace_control(uint8_t level, uint64_t keyword)
{
   trace_level = level;
   trace_keyword = keyword;
   trace_on = level != 0;
   const GUID source = {};
   if (trace_callback)
      trace_callback(&source, trace_on ? EVENT_CONTROL_CODE_ENABLE_PROVIDER : EVENT_CONTROL_CODE_DISABLE_PROVIDER,
                     level, keyword, 0, nullptr, trace_context);
}

static uint64_t now_ns()
{
   timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

/* Events, waitable timers, processes and threads. */
struct Object {
   volatile uint32_t signaled = 0;
   uint64_t due = 0; /* timers: absolute nanoseconds, zero if not set */
   bool manual = false;
   bool thread = false;
   unsigned number = 0; /* of the thread */
   DWORD status = 0; /* of a process which has ended */
};

}

using namespace host;

/* ------------------------------------------------------------------ */
/* Locks                                                                */

DWORD GetCurrentProcessId() { return getpid(); }
DWORD GetCurrentThreadId()
{
   static volatile uint32_t next = 4;
   static thread_local uint32_t id;
   if (__builtin_expect(!id, 0))
      id = __atomic_fetch_add(&next, 4, __ATOMIC_RELAXED);
   return id;
}

void InitializeCriticalSection(CRITICAL_SECTION *s) { *s = {-1, 0, 0, 0}; }
void DeleteCriticalSection(CRITICAL_SECTION *s) { *s = {}; }

BOOL TryEnterCriticalSection(CRITICAL_SECTION *s)
{
   const uint32_t self = GetCurrentThreadId();
   int32_t free = -1;
   if (__atomic_compare_exchange_n(&s->LockCount, &free, 0, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      __atomic_store_n(&s->OwningThread, self, __ATOMIC_RELAXED);
      s->RecursionCount = 1;
      ++section_entries;
      ++sections_held;
      return TRUE;
   }
   if (__atomic_load_n(&s->OwningThread, __ATOMIC_RELAXED) == self) {
      __atomic_fetch_add(&s->LockCount, 1, __ATOMIC_RELAXED);
      ++s->RecursionCount;
      ++section_entries;
      ++sections_held;
      return TRUE;
   }
   return FALSE;
}

void EnterCriticalSection(CRITICAL_SECTION *s)
{
   while (__builtin_expect(!TryEnterCriticalSection(s), 0))
      sched_yield();
}

void LeaveCriticalSection(CRITICAL_SECTION *s)
{
   HOST_CHECK(s->OwningThread == GetCurrentThreadId() && s->RecursionCount > 0);
   --sections_held;
   if (--s->RecursionCount == 0)
      __atomic_store_n(&s->OwningThread, 0, __ATOMIC_RELAXED);
   __atomic_fetch_sub(&s->LockCount, 1, __ATOMIC_RELEASE);
}

/* Bit 0: exclusive, the rest counts readers. */
void AcquireSRWLockExclusive(SRWLOCK *l)
{
   auto *word = reinterpret_cast<uintptr_t *>(&l->Ptr);
   for (uintptr_t free = 0; !__atomic_compare_exchange_n(word, &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED); free = 0)
      sched_yield();
}
BOOL TryAcquireSRWLockExclusive(SRWLOCK *l)
{
   uintptr_t free = 0;
   return __atomic_compare_exchange_n(reinterpret_cast<uintptr_t *>(&l->Ptr), &free, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
void ReleaseSRWLockExclusive(SRWLOCK *l)
{
   __atomic_fetch_sub(reinterpret_cast<uintptr_t *>(&l->Ptr), 1, __ATOMIC_RELEASE);
}
void AcquireSRWLockShared(SRWLOCK *l)
{
   auto *word = reinterpret_cast<uintptr_t *>(&l->Ptr);
   for (;;) {
      uintptr_t v = __atomic_load_n(word, __ATOMIC_RELAXED);
      if (!(v & 1) && __atomic_compare_exchange_n(word, &v, v + 2, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
         return;
      sched_yield();
   }
}
void ReleaseSRWLockShared(SRWLOCK *l)
{
   __atomic_fetch_sub(reinterpret_cast<uintptr_t *>(&l->Ptr), 2, __ATOMIC_RELEASE);
}

/* `seen` has been read under the lock which the caller has left since. */
static BOOL condition_changed(CONDITION_VARIABLE *v, uint32_t seen, DWORD ms)
{
   const uint64_t end = now_ns() + uint64_t(ms) * 1000000;
   bool woken = false;
   while (!(woken = __atomic_load_n(&v->Sequence, __ATOMIC_ACQUIRE) != seen) && (ms == INFINITE || now_ns() < end)) {
      const timespec slice = {0, 1000000};
      syscall(SYS_futex, &v->Sequence, FUTEX_WAIT_PRIVATE, seen, &slice, nullptr, 0);
   }
   if (!woken) SetLastError(ERROR_TIMEOUT);
   return woken;
}
BOOL SleepConditionVariableCS(CONDITION_VARIABLE *v, CRITICAL_SECTION *s, DWORD ms)
{
   const uint32_t seen = __atomic_load_n(&v->Sequence, __ATOMIC_ACQUIRE);
   HOST_CHECK(s->RecursionCount == 1);
   LeaveCriticalSection(s);
   const BOOL woken = condition_changed(v, seen, ms);
   EnterCriticalSection(s);
   return woken;
}
BOOL SleepConditionVariableSRW(CONDITION_VARIABLE *v, SRWLOCK *l, DWORD ms, ULONG flags)
{
   const uint32_t seen = __atomic_load_n(&v->Sequence, __ATOMIC_ACQUIRE);
   HOST_CHECK(!flags && __atomic_load_n(&l->Ptr, __ATOMIC_RELAXED) == reinterpret_cast<void *>(1));
   ReleaseSRWLockExclusive(l);
   BOOL woken = condition_changed(v, seen, ms);
   if (woken && late_wakes) { --late_wakes; woken = FALSE; }
   AcquireSRWLockExclusive(l);
   return woken;
}
static void wake(CONDITION_VARIABLE *v, int count)
{
   __atomic_fetch_add(&v->Sequence, 1, __ATOMIC_RELEASE);
   syscall(SYS_futex, &v->Sequence, FUTEX_WAKE_PRIVATE, count, nullptr, nullptr, 0);
}
void WakeConditionVariable(CONDITION_VARIABLE *v) { wake(v, 1); }
void WakeAllConditionVariable(CONDITION_VARIABLE *v) { wake(v, INT_MAX); }

void FlushProcessWriteBuffers()
{
   static const bool registered =
      !syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0);
   if (!registered || syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0))
      HOST_CHECK(!syscall(SYS_membarrier, MEMBARRIER_CMD_GLOBAL, 0, 0));
}

/* ------------------------------------------------------------------ */
/* Process, time and objects                                            */

static thread_local DWORD last_error;
DWORD GetLastError() { return last_error; }
void SetLastError(DWORD e) { last_error = e; }
HANDLE GetCurrentProcess() { return reinterpret_cast<HANDLE>(intptr_t(-1)); }
BOOL TerminateProcess(HANDLE, UINT code) { _exit(code); }

DWORD GetEnvironmentVariableW(LPCWSTR name, WCHAR *out, DWORD size)
{
   char key[128];
   size_t n = 0;
   for (; name[n] && n < sizeof(key) - 1; n++) key[n] = (char)name[n];
   key[n] = 0;
   const char *value = getenv(key);
   if (!value) {
      SetLastError(ERROR_ENVVAR_NOT_FOUND);
      return 0;
   }
   const DWORD length = strlen(value);
   if (length + 1 > size) { /* What is in there then is undefined. */
      for (DWORD i = 0; i < size; i++) out[i] = i + 1 < size ? value[i] : 0;
      return length + 1;
   }
   for (DWORD i = 0; i <= length; i++) out[i] = value[i];
   return length;
}

BOOL SetEnvironmentVariableW(LPCWSTR name, LPCWSTR value)
{
   char key[256], text[1024];
   HOST_CHECK(WideCharToMultiByte(CP_UTF8, 0, name, -1, key, sizeof key, nullptr, nullptr) > 0);
   if (!value) return !unsetenv(key);
   HOST_CHECK(WideCharToMultiByte(CP_UTF8, 0, value, -1, text, sizeof text, nullptr, nullptr) > 0);
   return !setenv(key, text, 1);
}

BOOL QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = 19200000; return TRUE; }
BOOL QueryPerformanceCounter(LARGE_INTEGER *c)
{
   c->QuadPart = (LONGLONG)(now_ns() * 12 / 625); /* 19.2 MHz, as on the Tegra X1 */
   return TRUE;
}
ULONGLONG GetTickCount64() { return now_ns() / 1000000; }
DWORD GetTickCount() { return DWORD(GetTickCount64()); }
BOOL GetProcessTimes(HANDLE, FILETIME *a, FILETIME *b, FILETIME *c, FILETIME *d)
{
   *a = *b = *c = *d = FILETIME{1, 0};
   return TRUE;
}

BOOL CreateProcessW(LPCWSTR, WCHAR *command, SECURITY_ATTRIBUTES *, SECURITY_ATTRIBUTES *, BOOL, DWORD, void *, LPCWSTR,
                    STARTUPINFOW *, PROCESS_INFORMATION *info)
{
   const WCHAR *rest = wcsrchr(command, L'"');
   HOST_CHECK(rest && rest[1] == L' ');
   char argument[128];
   HOST_CHECK(WideCharToMultiByte(CP_UTF8, 0, rest + 2, -1, argument, sizeof argument, nullptr, nullptr) > 0);
   char name[] = "child", *argv[] = {name, argument, nullptr};
   pid_t pid;
   fflush(nullptr);
   if (posix_spawn(&pid, "/proc/self/exe", nullptr, nullptr, argv, environ)) return FALSE;
   int status;
   while (waitpid(pid, &status, 0) != pid) HOST_CHECK(errno == EINTR);
   auto *process = new Object, *thread = new Object;
   process->manual = process->signaled = thread->manual = thread->signaled = true;
   process->status = WIFEXITED(status) ? WEXITSTATUS(status) : ~0u;
   *info = {process, thread};
   return TRUE;
}
BOOL GetExitCodeProcess(HANDLE process, DWORD *status) { *status = static_cast<Object *>(process)->status; return TRUE; }
DWORD GetTempPathW(DWORD size, WCHAR *out)
{
   char path[1024];
   if (!getcwd(path, sizeof path - 1)) return 0;
   strcat(path, "/");
   const DWORD length = strlen(path);
   if (length >= size) return length + 1;
   MultiByteToWideChar(CP_UTF8, 0, path, -1, out, size);
   return length;
}
BOOL CreateDirectoryW(LPCWSTR name, SECURITY_ATTRIBUTES *)
{
   char path[1024];
   HOST_CHECK(WideCharToMultiByte(CP_UTF8, 0, name, -1, path, sizeof path, nullptr, nullptr) > 0);
   return !mkdir(path, 0700);
}

/* There may be no memory for one. */
static Object *new_object()
{
   auto *const object = new (std::nothrow) Object;
   if (!object) SetLastError(ERROR_NOT_ENOUGH_MEMORY);
   return object;
}
HANDLE CreateEventW(SECURITY_ATTRIBUTES *, BOOL manual, BOOL initial, LPCWSTR)
{
   auto *const object = new_object();
   if (!object) return nullptr;
   object->manual = manual;
   object->signaled = initial;
   return object;
}
HANDLE CreateWaitableTimerExW(void *, LPCWSTR, DWORD, DWORD) { return new_object(); }
BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG, void *, void *, BOOL)
{
   HOST_CHECK(due->QuadPart <= 0);
   static_cast<Object *>(h)->due = now_ns() + uint64_t(-due->QuadPart) * 100;
   return TRUE;
}
DWORD WaitForSingleObject(HANDLE h, DWORD ms)
{
   auto *object = static_cast<Object *>(h);
   const uint64_t end = now_ns() + uint64_t(ms) * 1000000;
   for (;;) {
      const uint64_t now = now_ns();
      if (object->due && now >= object->due) { object->due = 0; return WAIT_OBJECT_0; }
      if (__atomic_load_n(&object->signaled, __ATOMIC_ACQUIRE) &&
          (object->manual || __atomic_exchange_n(&object->signaled, 0u, __ATOMIC_ACQ_REL)))
         return WAIT_OBJECT_0;
      if (ms != INFINITE && now >= end) return WAIT_TIMEOUT;
      usleep(100);
   }
}
/* The handles to share a fence by are pointers to it with the low bit set. */
static Fence *shared_fence(HANDLE h)
{
   const uintptr_t bits = reinterpret_cast<uintptr_t>(h);
   return bits & 1 ? reinterpret_cast<Fence *>(bits & ~uintptr_t(1)) : nullptr;
}
static HANDLE last_closed;
BOOL CloseHandle(HANDLE h)
{
   last_closed = h;
   if (Fence *const fence = shared_fence(h)) {
      HOST_CHECK(fence->shared);
      --fence->shared;
   } else if (h) {
      auto *object = static_cast<Object *>(h);
      if (object->thread) --thread_handles;
      delete object;
   }
   return TRUE;
}
/* Only the state a test asks for: set, and closed. */
BOOL SetEvent(HANDLE h)
{
   auto *o = static_cast<Object *>(h);
   __atomic_store_n(&o->signaled, true, __ATOMIC_RELEASE);
   return TRUE;
}
BOOL GetHandleInformation(HANDLE h, DWORD *flags)
{
   *flags = 0;
   if (const Fence *const fence = shared_fence(h)) return fence->shared != 0;
   return h != last_closed;
}

void GetSystemInfo(SYSTEM_INFO *info) { *info = {DWORD(sysconf(_SC_PAGESIZE)), 65536, DWORD(sysconf(_SC_NPROCESSORS_ONLN))}; }
/* Whole reservations only, as the tests make them. The size sits in a page in front. */
bool host::refuse_memory;
static size_t page_round(size_t size) { const size_t page = sysconf(_SC_PAGESIZE); return (size + page - 1) & ~(page - 1); }
void *VirtualAlloc(void *at, SIZE_T size, DWORD, DWORD protect)
{
   const size_t page = sysconf(_SC_PAGESIZE), bytes = page_round(size);
   if (at) return mprotect(at, bytes, protect == PAGE_READWRITE ? PROT_READ | PROT_WRITE : PROT_NONE) ? nullptr : at;
   if (host::refuse_memory) return nullptr;
   auto *base = static_cast<uint8_t *>(mmap(nullptr, bytes + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
   if (base == MAP_FAILED) return nullptr;
   memcpy(base, &bytes, sizeof bytes);
   if (protect != PAGE_READWRITE) mprotect(base + page, bytes, PROT_NONE);
   return base + page;
}
BOOL VirtualProtect(void *at, SIZE_T size, DWORD protect, DWORD *previous)
{
   if (previous) *previous = PAGE_READWRITE;
   return !mprotect(at, page_round(size), protect == PAGE_READWRITE ? PROT_READ | PROT_WRITE : PROT_NONE);
}
BOOL VirtualFree(void *at, SIZE_T, DWORD)
{
   const size_t page = sysconf(_SC_PAGESIZE);
   auto *base = static_cast<uint8_t *>(at) - page;
   size_t bytes;
   memcpy(&bytes, base, sizeof bytes);
   return !munmap(base, bytes + page);
}

/* No process is the system compositor here. */
UINT GetSystemDirectoryW(WCHAR *, UINT) { return 0; }
int CompareStringOrdinal(LPCWSTR a, int, LPCWSTR b, int, BOOL) { return wcscasecmp(a, b) ? 1 : CSTR_EQUAL; }

void Sleep(DWORD ms) { usleep(ms * 1000); }
BOOL SwitchToThread() { sched_yield(); return TRUE; }

BOOL GetProcessAffinityMask(HANDLE, uintptr_t *process, uintptr_t *system)
{
   *process = processors < 64 ? (uintptr_t(1) << processors) - 1 : ~uintptr_t(0);
   *system = ~uintptr_t(0); /* the machine always has more */
   return TRUE;
}
/* Threads with another priority than the usual one. */
static std::mutex priority_lock;
static std::map<unsigned, int> priorities;
static std::atomic<unsigned> thread_numbers;
static thread_local unsigned thread_number;

struct ThreadStart { LPTHREAD_START_ROUTINE routine; void *context; unsigned number; };
static void *thread_main(void *arg)
{
   const ThreadStart start = *static_cast<ThreadStart *>(arg);
   delete static_cast<ThreadStart *>(arg);
   driver_thread = true;
   thread_number = start.number;
   start.routine(start.context);
   HOST_CHECK(!"a thread of the driver has to leave through FreeLibraryAndExitThread()");
   return nullptr;
}
HANDLE CreateThread(SECURITY_ATTRIBUTES *, SIZE_T stack, LPTHREAD_START_ROUTINE routine, void *context, DWORD flags, DWORD *id)
{
   HOST_CHECK(flags == STACK_SIZE_PARAM_IS_A_RESERVATION && !id);
   if (thread_budget <= 0) return nullptr;
   const unsigned number = ++thread_numbers;
   std::unique_ptr<ThreadStart> start(new (std::nothrow) ThreadStart{routine, context, number});
   std::unique_ptr<Object> handle(new (std::nothrow) Object);
   if (!start || !handle) return nullptr;
   --thread_budget;
   handle->thread = true;
   handle->number = number;
   ++thread_handles;
   pthread_attr_t attributes;
   pthread_attr_init(&attributes);
   pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
   HOST_CHECK(!pthread_attr_setstacksize(&attributes, stack));
   pthread_t thread;
   ++driver_threads;
   HOST_CHECK(!pthread_create(&thread, &attributes, thread_main, start.release()));
   pthread_attr_destroy(&attributes);
   return handle.release();
}

/* Priorities are only remembered. */
HANDLE GetCurrentThread() { return reinterpret_cast<HANDLE>(intptr_t(-2)); }
static unsigned number_of(HANDLE handle)
{
   if (handle != GetCurrentThread()) {
      HOST_CHECK(static_cast<Object *>(handle)->thread);
      return static_cast<Object *>(handle)->number;
   }
   if (!thread_number) thread_number = ++thread_numbers;
   return thread_number;
}
int GetThreadPriority(HANDLE handle)
{
   const std::lock_guard<std::mutex> lock(priority_lock);
   const auto found = priorities.find(number_of(handle));
   return found == priorities.end() ? 0 : found->second;
}
BOOL SetThreadPriority(HANDLE handle, int priority)
{
   const Outside here;
   const std::lock_guard<std::mutex> lock(priority_lock);
   if (priority) priorities[number_of(handle)] = priority;
   else priorities.erase(number_of(handle));
   return TRUE;
}

int MultiByteToWideChar(UINT, DWORD, LPCSTR in, int n, WCHAR *out, int size)
{
   const int length = n < 0 ? (int)strlen(in) + 1 : n;
   if (!size) return length;
   if (!out || size < length) {
      SetLastError(ERROR_INSUFFICIENT_BUFFER);
      return 0;
   }
   for (int i = 0; i < length; i++) out[i] = (unsigned char)in[i];
   return length;
}
int WideCharToMultiByte(UINT, DWORD, LPCWSTR in, int n, char *out, int size, LPCSTR, BOOL *)
{
   const int length = n < 0 ? (int)wcslen(in) + 1 : n;
   if (!size) return length;
   if (!out || size < length) {
      SetLastError(ERROR_INSUFFICIENT_BUFFER);
      return 0;
   }
   for (int i = 0; i < length; i++) out[i] = (char)in[i];
   return length;
}

/* ------------------------------------------------------------------ */
/* Modules                                                              */

/* An image with the identity record of a linker: programs are shared and
 * cached as in a release build. */
struct HostImage {
   IMAGE_DOS_HEADER dos; IMAGE_NT_HEADERS nt; IMAGE_DEBUG_DIRECTORY debug; struct { char signature[4]; uint8_t id[16]; uint32_t age; } codeview;
};
extern HostImage host_image __asm__("__ImageBase");
HostImage host_image = [] {
   HostImage i{};
   i.dos = {0x5a4d, offsetof(HostImage, nt)};
   i.nt.OptionalHeader.SizeOfImage = sizeof(HostImage);
   i.nt.OptionalHeader.NumberOfRvaAndSizes = 16;
   i.nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG] = {offsetof(HostImage, debug), sizeof(IMAGE_DEBUG_DIRECTORY)};
   i.debug = {IMAGE_DEBUG_TYPE_CODEVIEW, sizeof i.codeview, offsetof(HostImage, codeview), 0};
   i.codeview = {{'R', 'S', 'D', 'S'}, {'h', 'o', 's', 't'}, 1};
   return i;
}();

static HINSTANCE module_id(intptr_t id) { return reinterpret_cast<HINSTANCE>(id); }
enum { MODULE_SELF = 0x10000, MODULE_GDI32 = 0x20000, MODULE_VULKAN = 0x30000, MODULE_NTDLL = 0x40000 };

HMODULE GetModuleHandleW(LPCWSTR name)
{
   return !name ? module_id(MODULE_SELF) : !wcscmp(name, L"gdi32.dll") ? module_id(MODULE_GDI32) :
          !wcscmp(name, L"ntdll.dll") ? module_id(MODULE_NTDLL) : nullptr;
}
BOOL GetModuleHandleExW(DWORD flags, LPCWSTR, HMODULE *out)
{
   if (!(flags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT)) ++module_references;
   *out = module_id(MODULE_SELF);
   return TRUE;
}
DWORD GetModuleFileNameW(HMODULE, WCHAR *out, DWORD size)
{
   static const wchar_t path[] = L"C:\\host\\tgd3d.dll";
   if (size < ARRAYSIZE(path)) return 0;
   wcscpy(out, path);
   return ARRAYSIZE(path) - 1;
}
HMODULE LoadLibraryExW(LPCWSTR name, HANDLE, DWORD)
{
   const wchar_t *base = wcsrchr(name, L'\\');
   return !wcscmp(base ? base + 1 : name, L"libvulkan_nouveau.dll") ? module_id(MODULE_VULKAN) : nullptr;
}
HMODULE LoadLibraryW(LPCWSTR name) { return LoadLibraryExW(name, nullptr, 0); }
BOOL FreeLibrary(HMODULE module)
{
   if (module == module_id(MODULE_SELF) || module == reinterpret_cast<HMODULE>(&host_image)) --module_references;
   return TRUE;
}
void FreeLibraryAndExitThread(HMODULE module, DWORD)
{
   FreeLibrary(module);
   --driver_threads;
   pthread_exit(nullptr);
}

static NTSTATUS share_objects(UINT count, const UINT *objects, void *, DWORD, HANDLE *out)
{
   HOST_CHECK(count == 1);
   Fence *fence = fence_from_handle(objects[0]);
   HOST_CHECK(fence);
   *out = reinterpret_cast<HANDLE>(reinterpret_cast<uintptr_t>(fence) | 1);
   ++fence->shared;
   return 0;
}
static BOOLEAN shutdown_in_progress() { return exiting; }
FARPROC GetProcAddress(HMODULE module, LPCSTR name)
{
   if (module == module_id(MODULE_NTDLL) && !strcmp(name, "RtlDllShutdownInProgress"))
      return reinterpret_cast<FARPROC>(shutdown_in_progress);
   if (module == module_id(MODULE_VULKAN) && !strcmp(name, "vk_icdGetInstanceProcAddr"))
      return reinterpret_cast<FARPROC>(get_instance_proc_addr);
   if (module == module_id(MODULE_GDI32) && !strcmp(name, "D3DKMTShareObjects"))
      return reinterpret_cast<FARPROC>(share_objects);
   return nullptr;
}

extern "C" void *disk_cache_get_aligned(struct disk_cache *cache, const uint8_t *key, size_t max_size, size_t *size, bool *oom)
{
   *oom = false;
   void *data = cache ? disk_cache_get(cache, key, size) : nullptr, *out = nullptr;
   if (data && *size <= max_size) {
      out = _aligned_malloc(*size, 16);
      if (out) memcpy(out, data, *size);
      else *oom = true;
   }
   free(data);
   if (!out) *size = 0;
   return out;
}

/* ------------------------------------------------------------------ */
/* Event tracing                                                        */

ULONG EventRegister(const GUID *, PENABLECALLBACK callback, void *context, REGHANDLE *handle)
{
   trace_callback = callback;
   trace_context = context;
   *handle = 1;
   if (callback && trace_on) trace_control(trace_level, trace_keyword);
   return 0;
}
ULONG EventUnregister(REGHANDLE) { trace_callback = nullptr; return 0; }
uint8_t EventEnabled(REGHANDLE, const EVENT_DESCRIPTOR *d)
{
   ++trace_enabled_queries;
   return trace_on && (!d->Level || d->Level <= trace_level) && (!d->Keyword || (d->Keyword & trace_keyword));
}
ULONG EventWrite(REGHANDLE, const EVENT_DESCRIPTOR *d, ULONG parts, EVENT_DATA_DESCRIPTOR *data)
{
   ++trace_writes;
   HOST_CHECK(d->Id < ARRAYSIZE(trace_events));
   ++trace_events[d->Id];
   const Outside here;
   if (trace_seen && parts) trace_seen(d->Id, reinterpret_cast<const void *>(uintptr_t(data->Ptr)), data->Size);
   return 0;
}
