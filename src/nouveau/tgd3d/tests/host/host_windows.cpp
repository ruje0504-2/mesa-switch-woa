/* SPDX-License-Identifier: MIT
 *
 * Just enough Win32 to run the tgd3d sources on Linux. Locks and time behave
 * like the originals; modules, events and tracing only do what tgd3d asks.
 */
#include "host_support.h"

#include <cerrno>
#include <climits>
#include <cstdarg>
#include <ctime>
#include <linux/futex.h>
#include <linux/membarrier.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace host {
uint64_t section_entries;
uint64_t trace_enabled_queries, trace_writes;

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

/* Events and waitable timers. */
struct Object {
   volatile uint32_t signaled = 0;
   uint64_t due = 0; /* timers: absolute nanoseconds, zero if not set */
   bool manual = false;
};

}

using namespace host;

/* ------------------------------------------------------------------ */
/* Locks                                                                */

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
      return TRUE;
   }
   if (__atomic_load_n(&s->OwningThread, __ATOMIC_RELAXED) == self) {
      __atomic_fetch_add(&s->LockCount, 1, __ATOMIC_RELAXED);
      ++s->RecursionCount;
      ++section_entries;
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

BOOL SleepConditionVariableCS(CONDITION_VARIABLE *v, CRITICAL_SECTION *s, DWORD ms)
{
   const uint32_t seen = __atomic_load_n(&v->Sequence, __ATOMIC_ACQUIRE);
   HOST_CHECK(s->RecursionCount == 1);
   LeaveCriticalSection(s);
   const uint64_t end = now_ns() + uint64_t(ms) * 1000000;
   bool woken = false;
   while (!(woken = __atomic_load_n(&v->Sequence, __ATOMIC_ACQUIRE) != seen) && (ms == INFINITE || now_ns() < end)) {
      const timespec slice = {0, 1000000};
      syscall(SYS_futex, &v->Sequence, FUTEX_WAIT_PRIVATE, seen, &slice, nullptr, 0);
   }
   EnterCriticalSection(s);
   if (!woken) SetLastError(ERROR_TIMEOUT);
   return woken;
}
void WakeAllConditionVariable(CONDITION_VARIABLE *v)
{
   __atomic_fetch_add(&v->Sequence, 1, __ATOMIC_RELEASE);
   syscall(SYS_futex, &v->Sequence, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}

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

DWORD GetEnvironmentVariableW(LPCWSTR name, WCHAR *out, DWORD size)
{
   char key[128];
   size_t n = 0;
   for (; name[n] && n < sizeof(key) - 1; n++) key[n] = (char)name[n];
   key[n] = 0;
   const char *value = getenv(key);
   if (!value) return 0;
   const DWORD length = strlen(value);
   if (length + 1 > size) return length + 1;
   for (DWORD i = 0; i <= length; i++) out[i] = value[i];
   return length;
}

BOOL QueryPerformanceFrequency(LARGE_INTEGER *f) { f->QuadPart = 19200000; return TRUE; }
BOOL QueryPerformanceCounter(LARGE_INTEGER *c)
{
   c->QuadPart = (LONGLONG)(now_ns() * 12 / 625); /* 19.2 MHz, as on the Tegra X1 */
   return TRUE;
}
ULONGLONG GetTickCount64() { return now_ns() / 1000000; }
BOOL GetProcessTimes(HANDLE, FILETIME *a, FILETIME *b, FILETIME *c, FILETIME *d)
{
   *a = *b = *c = *d = FILETIME{1, 0};
   return TRUE;
}

HANDLE CreateEventW(SECURITY_ATTRIBUTES *, BOOL manual, BOOL initial, LPCWSTR)
{
   auto *object = new Object;
   object->manual = manual;
   object->signaled = initial;
   return object;
}
HANDLE CreateWaitableTimerExW(void *, LPCWSTR, DWORD, DWORD) { return new Object; }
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
      if (object->signaled) { if (!object->manual) object->signaled = 0; return WAIT_OBJECT_0; }
      if (ms != INFINITE && now >= end) return WAIT_TIMEOUT;
      usleep(100);
   }
}
BOOL CloseHandle(HANDLE h)
{
   /* Shared fence handles are Fence pointers with the low bit set. */
   if (h && !(reinterpret_cast<uintptr_t>(h) & 1)) delete static_cast<Object *>(h);
   return TRUE;
}
void Sleep(DWORD ms) { usleep(ms * 1000); }

int MultiByteToWideChar(UINT, DWORD, LPCSTR in, int n, WCHAR *out, int size)
{
   const int length = n < 0 ? (int)strlen(in) + 1 : n;
   for (int i = 0; out && i < length && i < size; i++) out[i] = (unsigned char)in[i];
   return length;
}
int WideCharToMultiByte(UINT, DWORD, LPCWSTR in, int n, char *out, int size, LPCSTR, BOOL *)
{
   const int length = n < 0 ? (int)wcslen(in) + 1 : n;
   for (int i = 0; out && i < length && i < size; i++) out[i] = (char)in[i];
   return length;
}

/* ------------------------------------------------------------------ */
/* Modules                                                              */

extern "C" { IMAGE_DOS_HEADER __ImageBase = {0x5a4d, 0}; }

static HINSTANCE module_id(intptr_t id) { return reinterpret_cast<HINSTANCE>(id); }
enum { MODULE_SELF = 0x10000, MODULE_GDI32 = 0x20000, MODULE_VULKAN = 0x30000 };

HMODULE GetModuleHandleW(LPCWSTR name)
{
   return !name ? module_id(MODULE_SELF) : !wcscmp(name, L"gdi32.dll") ? module_id(MODULE_GDI32) : nullptr;
}
BOOL GetModuleHandleExW(DWORD, LPCWSTR, HMODULE *out) { *out = module_id(MODULE_SELF); return TRUE; }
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
BOOL FreeLibrary(HMODULE) { return TRUE; }

static NTSTATUS share_objects(UINT count, const UINT *objects, void *, DWORD, HANDLE *out)
{
   HOST_CHECK(count == 1);
   Fence *fence = fence_from_handle(objects[0]);
   HOST_CHECK(fence);
   *out = reinterpret_cast<HANDLE>(reinterpret_cast<uintptr_t>(fence) | 1);
   return 0;
}
FARPROC GetProcAddress(HMODULE module, LPCSTR name)
{
   if (module == module_id(MODULE_VULKAN) && !strcmp(name, "vk_icdGetInstanceProcAddr"))
      return reinterpret_cast<FARPROC>(get_instance_proc_addr);
   if (module == module_id(MODULE_GDI32) && !strcmp(name, "D3DKMTShareObjects"))
      return reinterpret_cast<FARPROC>(share_objects);
   return nullptr;
}

extern "C" void *disk_cache_get_aligned(struct disk_cache *, const uint8_t *, size_t, size_t *size, bool *oom)
{
   *size = 0;
   *oom = false;
   return nullptr;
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
ULONG EventWrite(REGHANDLE, const EVENT_DESCRIPTOR *, ULONG, EVENT_DATA_DESCRIPTOR *) { ++trace_writes; return 0; }
