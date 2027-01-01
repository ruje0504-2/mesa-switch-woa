/* SPDX-License-Identifier: MIT
 *
 * The part of the Windows headers which the tgd3d sources use, for building
 * the shipped Direct3D 10/11 path on a Linux host. Names and public numeric
 * values follow the documented interfaces; structure layout does not matter
 * here, because the driver and the program calling it are built against this
 * same file. It is neither an SDK replacement nor an ABI reference, and no
 * target build ever sees it. See ../README.md.
 *
 * The enumerations say that they are of type int, as Microsoft's compiler has
 * them without being told. So every value of 32 bits can be in one, and the
 * runtime and the application do hand over some which no header knows.
 */
#ifndef TGD3D_HOST_WINDOWS_H
#define TGD3D_HOST_WINDOWS_H

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>

#define APIENTRY
#define WINAPI
#define CALLBACK
#define NTAPI
#define TRUE 1
#define FALSE 0
#define CONST const
#define VOID void
#define ARRAYSIZE(a) (sizeof(a) / sizeof((a)[0]))
#define UNREFERENCED_PARAMETER(x) ((void)(x))
/* The C spelling, which the target's compiler accepts in C++ too. */
#ifndef _Static_assert
#define _Static_assert static_assert
#endif
#define MAX_PATH 260
#define INFINITE 0xffffffffu
#define CP_UTF8 65001
#define HIWORD(value) (static_cast<uint16_t>(static_cast<uint32_t>(value) >> 16))
#define LOWORD(value) (static_cast<uint16_t>(static_cast<uint32_t>(value)))

using BOOL = int; using INT = int; using INT32 = int32_t; using LONG = int32_t; using LONGLONG = int64_t;
using INT64 = int64_t;
using BYTE = uint8_t; using UCHAR = uint8_t; using BOOLEAN = uint8_t; using UINT8 = uint8_t; using UINT16 = uint16_t; using USHORT = uint16_t; using WORD = uint16_t;
using UINT = unsigned int; using UINT32 = uint32_t; using ULONG = uint32_t; using DWORD = uint32_t;
using UINT64 = uint64_t; using ULONGLONG = uint64_t; using ULONG64 = uint64_t;
using UINT_PTR = uintptr_t; using ULONG_PTR = uintptr_t; using INT_PTR = intptr_t; using LONG_PTR = intptr_t;
using DWORD_PTR = uintptr_t;
using SIZE_T = size_t; using FLOAT = float; using CHAR = char; using WCHAR = wchar_t; using HRESULT = int32_t;
using HANDLE = void *; using PVOID = void *; using LPVOID = void *;
using LPSTR = char *; using LPCSTR = const char *; using LPWSTR = wchar_t *; using LPCWSTR = const wchar_t *;
using PCWSTR = const wchar_t *; using PWSTR = wchar_t *;
struct HINSTANCE__; using HINSTANCE = HINSTANCE__ *; using HMODULE = HINSTANCE;
struct HWND__; using HWND = HWND__ *;
struct HMONITOR__; using HMONITOR = HMONITOR__ *;
struct HDC__; using HDC = HDC__ *;
struct GUID { uint32_t Data1; uint16_t Data2, Data3; uint8_t Data4[8]; };
using IID = GUID;
struct RECT { LONG left, top, right, bottom; };
struct POINT { LONG x, y; };
struct LUID { DWORD LowPart; LONG HighPart; };
union LARGE_INTEGER { struct { DWORD LowPart; LONG HighPart; }; LONGLONG QuadPart; };
struct FILETIME { DWORD dwLowDateTime, dwHighDateTime; };
struct SECURITY_ATTRIBUTES { DWORD nLength; void *lpSecurityDescriptor; BOOL bInheritHandle; };
using FARPROC = INT_PTR (*)();

#define HOST_HRESULT(value) (static_cast<HRESULT>(value))
#define SUCCEEDED(hr) (static_cast<HRESULT>(hr) >= 0)
#define FAILED(hr) (static_cast<HRESULT>(hr) < 0)
#define S_OK HOST_HRESULT(0)
#define S_FALSE HOST_HRESULT(1)
#define E_NOTIMPL HOST_HRESULT(0x80004001u)
#define E_NOINTERFACE HOST_HRESULT(0x80004002u)
#define E_FAIL HOST_HRESULT(0x80004005u)
#define E_PENDING HOST_HRESULT(0x8000000Au)
#define E_ACCESSDENIED HOST_HRESULT(0x80070005u)
#define E_OUTOFMEMORY HOST_HRESULT(0x8007000Eu)
#define E_INVALIDARG HOST_HRESULT(0x80070057u)
#define HRESULT_FROM_WIN32(error) HOST_HRESULT((error) ? 0x80070000u | ((error) & 0xffffu) : 0u)
#define HRESULT_FROM_NT(status) HOST_HRESULT(static_cast<uint32_t>(status) | 0x10000000u)
#define DXGI_ERROR_INVALID_CALL HOST_HRESULT(0x887A0001u)
#define DXGI_ERROR_UNSUPPORTED HOST_HRESULT(0x887A0004u)
#define DXGI_ERROR_DEVICE_REMOVED HOST_HRESULT(0x887A0005u)
#define DXGI_ERROR_DEVICE_RESET HOST_HRESULT(0x887A0007u)
#define DXGI_ERROR_WAS_STILL_DRAWING HOST_HRESULT(0x887A000Au)
#define ERROR_SUCCESS 0u
#define ERROR_ACCESS_DENIED 5u
#define ERROR_NOT_ENOUGH_MEMORY 8u
#define ERROR_OUTOFMEMORY 14u
#define ERROR_INSUFFICIENT_BUFFER 122u
#define ERROR_ENVVAR_NOT_FOUND 203u
#define ERROR_NO_SYSTEM_RESOURCES 1450u
#define ERROR_NONPAGED_SYSTEM_RESOURCES 1451u
#define ERROR_PAGED_SYSTEM_RESOURCES 1452u
#define ERROR_WORKING_SET_QUOTA 1453u
#define ERROR_PAGEFILE_QUOTA 1454u
#define ERROR_COMMITMENT_LIMIT 1455u
#define ERROR_NOT_ENOUGH_QUOTA 1816u
#define ERROR_TIMEOUT 1460u
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 258u
#define WAIT_FAILED 0xffffffffu
#define TIMER_MODIFY_STATE 2u
#define SYNCHRONIZE 0x100000u
#define GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS 4u
#define GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT 2u
#define LOAD_WITH_ALTERED_SEARCH_PATH 8u

/* Locks. The section is one interlocked operation to enter and one to leave
 * when free, like the kernel32 one, and has the same recursion rule. */
struct CRITICAL_SECTION { int32_t LockCount; int32_t RecursionCount; uint32_t OwningThread; uint32_t LockSemaphore; };
struct SRWLOCK { void *Ptr; };
#define SRWLOCK_INIT {nullptr}
struct CONDITION_VARIABLE { uint32_t Sequence; };
#define CONDITION_VARIABLE_INIT {0}
inline void InitializeSRWLock(SRWLOCK *lock) { lock->Ptr = nullptr; }
void InitializeCriticalSection(CRITICAL_SECTION *);
void DeleteCriticalSection(CRITICAL_SECTION *);
void EnterCriticalSection(CRITICAL_SECTION *);
BOOL TryEnterCriticalSection(CRITICAL_SECTION *);
void LeaveCriticalSection(CRITICAL_SECTION *);
void AcquireSRWLockExclusive(SRWLOCK *);
BOOL TryAcquireSRWLockExclusive(SRWLOCK *);
void ReleaseSRWLockExclusive(SRWLOCK *);
void AcquireSRWLockShared(SRWLOCK *);
void ReleaseSRWLockShared(SRWLOCK *);
BOOL SleepConditionVariableCS(CONDITION_VARIABLE *, CRITICAL_SECTION *, DWORD);
BOOL SleepConditionVariableSRW(CONDITION_VARIABLE *, SRWLOCK *, DWORD, ULONG); /* held exclusively */
void WakeConditionVariable(CONDITION_VARIABLE *);
void WakeAllConditionVariable(CONDITION_VARIABLE *);
/* Nobody can wait for a thread: its handle only serves to be closed. */
using LPTHREAD_START_ROUTINE = DWORD (WINAPI *)(void *);
#define STACK_SIZE_PARAM_IS_A_RESERVATION 0x10000u
HANDLE CreateThread(SECURITY_ATTRIBUTES *, SIZE_T, LPTHREAD_START_ROUTINE, void *, DWORD, DWORD *);
HANDLE GetCurrentThread();
#define THREAD_PRIORITY_ABOVE_NORMAL 1
int GetThreadPriority(HANDLE);
BOOL SetThreadPriority(HANDLE, int);
#if defined(__i386__) || defined(__x86_64__)
#define YieldProcessor() __builtin_ia32_pause()
#else
#define YieldProcessor() __asm__ volatile("yield")
#endif
BOOL GetProcessAffinityMask(HANDLE, DWORD_PTR *, DWORD_PTR *);
DWORD GetCurrentThreadId();
DWORD GetCurrentProcessId();
HANDLE GetCurrentProcess();
BOOL TerminateProcess(HANDLE, UINT);
void FlushProcessWriteBuffers();
#define MemoryBarrier() __atomic_thread_fence(__ATOMIC_SEQ_CST)
inline LONG InterlockedIncrement(volatile LONG *v) { return __atomic_add_fetch(v, 1, __ATOMIC_SEQ_CST); }
inline LONG InterlockedDecrement(volatile LONG *v) { return __atomic_sub_fetch(v, 1, __ATOMIC_SEQ_CST); }

DWORD GetLastError();
void SetLastError(DWORD);
/* Reads the variable of the same name from the host environment. */
DWORD GetEnvironmentVariableW(LPCWSTR, WCHAR *, DWORD);
BOOL SetEnvironmentVariableW(LPCWSTR, LPCWSTR);
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
ULONGLONG GetTickCount64();
DWORD GetTickCount();
BOOL GetProcessTimes(HANDLE, FILETIME *, FILETIME *, FILETIME *, FILETIME *);
/* Runs this program once more, to its end, with what follows the quoted path. */
struct STARTUPINFOW { DWORD cb; };
struct PROCESS_INFORMATION { HANDLE hProcess, hThread; };
BOOL CreateProcessW(LPCWSTR, WCHAR *, SECURITY_ATTRIBUTES *, SECURITY_ATTRIBUTES *, BOOL, DWORD, void *, LPCWSTR,
                    STARTUPINFOW *, PROCESS_INFORMATION *);
BOOL GetExitCodeProcess(HANDLE, DWORD *);
DWORD GetTempPathW(DWORD, WCHAR *); /* the current directory */
BOOL CreateDirectoryW(LPCWSTR, SECURITY_ATTRIBUTES *);
HANDLE CreateEventW(SECURITY_ATTRIBUTES *, BOOL, BOOL, LPCWSTR);
HANDLE CreateWaitableTimerExW(void *, LPCWSTR, DWORD, DWORD);
BOOL SetWaitableTimer(HANDLE, const LARGE_INTEGER *, LONG, void *, void *, BOOL);
DWORD WaitForSingleObject(HANDLE, DWORD);
BOOL CloseHandle(HANDLE);
BOOL SetEvent(HANDLE);
BOOL GetHandleInformation(HANDLE, DWORD *);
void Sleep(DWORD);
BOOL SwitchToThread();
/* Only its address counts. It is found without a call, as under Windows: the
 * compiler would otherwise save registers for that in every entry. */
inline struct _TEB *NtCurrentTeb()
{
   static thread_local __attribute__((tls_model("initial-exec"))) char teb;
   return reinterpret_cast<struct _TEB *>(&teb);
}
#define CSTR_EQUAL 2
int CompareStringOrdinal(LPCWSTR, int, LPCWSTR, int, BOOL);
UINT GetSystemDirectoryW(WCHAR *, UINT);
int MultiByteToWideChar(UINT, DWORD, LPCSTR, int, WCHAR *, int);
int WideCharToMultiByte(UINT, DWORD, LPCWSTR, int, char *, int, LPCSTR, BOOL *);

/* The driver loads its Vulkan driver from beside itself. The host answers
 * with the module chosen by the test program. */
HMODULE GetModuleHandleW(LPCWSTR);
BOOL GetModuleHandleExW(DWORD, LPCWSTR, HMODULE *);
DWORD GetModuleFileNameW(HMODULE, WCHAR *, DWORD);
HMODULE LoadLibraryW(LPCWSTR);
HMODULE LoadLibraryExW(LPCWSTR, HANDLE, DWORD);
BOOL FreeLibrary(HMODULE);
[[noreturn]] void FreeLibraryAndExitThread(HMODULE, DWORD);
FARPROC GetProcAddress(HMODULE, LPCSTR);

/* Pages without access, for tests of over-reads. */
#define MEM_COMMIT 0x1000u
#define MEM_RESERVE 0x2000u
#define MEM_TOP_DOWN 0x100000u
#define MEM_RELEASE 0x8000u
#define PAGE_NOACCESS 1u
#define PAGE_READWRITE 4u
struct SYSTEM_INFO { DWORD dwPageSize, dwAllocationGranularity, dwNumberOfProcessors; };
void GetSystemInfo(SYSTEM_INFO *);
void *VirtualAlloc(void *, SIZE_T, DWORD, DWORD);
BOOL VirtualProtect(void *, SIZE_T, DWORD, DWORD *);
BOOL VirtualFree(void *, SIZE_T, DWORD);

/* Image headers, only as far as looking for a build identity goes. */
struct IMAGE_DOS_HEADER { uint16_t e_magic; int32_t e_lfanew; };
struct IMAGE_DATA_DIRECTORY { DWORD VirtualAddress, Size; };
struct IMAGE_NT_HEADERS {
   DWORD Signature;
   struct { DWORD SizeOfImage, NumberOfRvaAndSizes; IMAGE_DATA_DIRECTORY DataDirectory[16]; } OptionalHeader;
};
struct IMAGE_DEBUG_DIRECTORY { DWORD Type, SizeOfData, AddressOfRawData, PointerToRawData; };
#define IMAGE_DIRECTORY_ENTRY_DEBUG 6
#define IMAGE_DEBUG_TYPE_CODEVIEW 2

/* malloc.h, and the one Mesa declaration that only Windows builds see. */
inline void *_aligned_malloc(size_t size, size_t alignment)
{
   void *p = nullptr;
   if (!alignment || (alignment & (alignment - 1))) return nullptr;
   return posix_memalign(&p, std::max(alignment, sizeof(void *)), size) ? nullptr : p;
}
inline void _aligned_free(void *p) { free(p); }
extern "C" void *disk_cache_get_aligned(struct disk_cache *, const uint8_t *key, size_t max_size,
                                        size_t *size, bool *out_of_memory);

/* winternl.h */
using NTSTATUS = int32_t;
struct UNICODE_STRING { USHORT Length, MaximumLength; WCHAR *Buffer; };
struct OBJECT_ATTRIBUTES {
   ULONG Length; HANDLE RootDirectory; UNICODE_STRING *ObjectName; ULONG Attributes;
   void *SecurityDescriptor, *SecurityQualityOfService;
};

inline BOOL IntersectRect(RECT *out, const RECT *a, const RECT *b)
{
   const RECT r{std::max(a->left, b->left), std::max(a->top, b->top),
                std::min(a->right, b->right), std::min(a->bottom, b->bottom)};
   const bool nonempty = r.left < r.right && r.top < r.bottom;
   *out = nonempty ? r : RECT{};
   return nonempty;
}

/* evntprov.h */
using REGHANDLE = ULONGLONG;
struct EVENT_DESCRIPTOR {
   USHORT Id; uint8_t Version, Channel, Level, Opcode; USHORT Task; ULONGLONG Keyword;
};
struct EVENT_DATA_DESCRIPTOR { ULONGLONG Ptr; ULONG Size, Reserved; };
struct EVENT_FILTER_DESCRIPTOR { ULONGLONG Ptr; ULONG Size, Type; };
using PENABLECALLBACK = void (NTAPI *)(const GUID *, ULONG, uint8_t, ULONGLONG, ULONGLONG,
                                       EVENT_FILTER_DESCRIPTOR *, void *);
#define EVENT_CONTROL_CODE_DISABLE_PROVIDER 0u
#define EVENT_CONTROL_CODE_ENABLE_PROVIDER 1u
#define EVENT_CONTROL_CODE_CAPTURE_STATE 2u
ULONG EventRegister(const GUID *, PENABLECALLBACK, void *, REGHANDLE *);
ULONG EventUnregister(REGHANDLE);
uint8_t EventEnabled(REGHANDLE, const EVENT_DESCRIPTOR *);
ULONG EventWrite(REGHANDLE, const EVENT_DESCRIPTOR *, ULONG, EVENT_DATA_DESCRIPTOR *);
inline void EventDataDescCreate(EVENT_DATA_DESCRIPTOR *d, const void *data, ULONG size)
{
   d->Ptr = reinterpret_cast<uintptr_t>(data); d->Size = size; d->Reserved = 0;
}

#endif
