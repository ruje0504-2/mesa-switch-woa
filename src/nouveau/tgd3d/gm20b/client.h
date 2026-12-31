/* SPDX-License-Identifier: MIT */
#include "mail.h"
#include <wchar.h>

/* Single synchronous caller. The driver holds its compiler lock across a request. */

struct tg_worker {
   HANDLE pass[4], process;
   struct tg_mail *mail;
   uint32_t sequence;
};

static bool tg_ready(struct tg_worker *w)
{
   HANDLE wait[] = { w->pass[2], w->process };
   /* Allow for a cold start once. A stalled worker is retired by the
    * caller and subsequent requests use the regular translator. */
   const DWORD timeout = w->sequence ? 80 : 400;
   if (WaitForMultipleObjects(2, wait, FALSE, timeout) != WAIT_OBJECT_0)
      return false;
   MemoryBarrier();
   return true;
}

static bool tg_open(struct tg_worker *w)
{
   SECURITY_ATTRIBUTES attrs = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
   w->pass[0] = CreateFileMappingW(INVALID_HANDLE_VALUE, &attrs, PAGE_READWRITE,
                                    0, sizeof(*w->mail), NULL);
   w->pass[1] = CreateEventW(&attrs, FALSE, FALSE, NULL);
   w->pass[2] = CreateEventW(&attrs, FALSE, FALSE, NULL);
   if (!w->pass[0] || !w->pass[1] || !w->pass[2] ||
       !DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(),
                        &w->pass[3], SYNCHRONIZE, TRUE, 0))
      return false;
   w->mail = (struct tg_mail *)MapViewOfFile(w->pass[0], FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*w->mail));
   if (!w->mail)
      return false;
   w->mail->version = TG_IPC_VERSION;
   WCHAR exe[MAX_PATH], args[512];
   /* The executable must be a sibling of the loaded UMD. Ignore the game's
    * current directory, executable search path and any filename in the request. */
   static const WCHAR filename[] = L"tg-compiler-arm64.exe";
   HMODULE module = NULL;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, filename, &module))
      return false;
   DWORD n = GetModuleFileNameW(module, exe, MAX_PATH);
   if (n == 0 || n >= MAX_PATH) return false;
   WCHAR *name = wcsrchr(exe, L'\\');
   if (!name || (size_t)(name - exe) + 1 + sizeof(filename) / sizeof(WCHAR) > MAX_PATH)
      return false;
   memcpy(name + 1, filename, sizeof(filename));
   int len = swprintf(args, 512, L"\"%ls\" %u %u %u %u", exe,
                      (unsigned)(uintptr_t)w->pass[0], (unsigned)(uintptr_t)w->pass[1],
                      (unsigned)(uintptr_t)w->pass[2], (unsigned)(uintptr_t)w->pass[3]);
   if (len < 0 || len >= 512) return false;
   SIZE_T bytes = 0;
   STARTUPINFOEXW si;
   memset(&si, 0, sizeof(si));
   si.StartupInfo.cb = sizeof(si);
   InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
   if (!bytes) return false;
   si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(bytes);
   if (!si.lpAttributeList ||
       !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) {
      free(si.lpAttributeList);
      return false;
   }
   PROCESS_INFORMATION pi;
   memset(&pi, 0, sizeof(pi));
   bool ok = UpdateProcThreadAttribute(si.lpAttributeList, 0,
                                      PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      w->pass, sizeof(w->pass), NULL, NULL) &&
             CreateProcessW(exe, args, NULL, NULL, TRUE,
                            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                            NULL, NULL, &si.StartupInfo, &pi);
   DeleteProcThreadAttributeList(si.lpAttributeList);
   free(si.lpAttributeList);
   if (!ok) return false;
   w->process = pi.hProcess;
   CloseHandle(pi.hThread);
   for (int i = 0; i < 4; ++i)
      SetHandleInformation(w->pass[i], HANDLE_FLAG_INHERIT, 0);
   return tg_ready(w) && w->mail->abi == IMAGE_FILE_MACHINE_ARM64;
}

static bool tg_close(struct tg_worker *w, bool wait)
{
   bool ok = true;
   if (w->process) {
      w->mail->operation = TG_IPC_STOP;
      SetEvent(w->pass[1]);
      DWORD status;
      if (wait)
         ok = WaitForSingleObject(w->process, 2500) == WAIT_OBJECT_0 &&
              GetExitCodeProcess(w->process, &status) && !status;
      CloseHandle(w->process);
   }
   if (w->mail) UnmapViewOfFile(w->mail);
   for (unsigned i = 0; i < 4; ++i)
      if (w->pass[i]) CloseHandle(w->pass[i]);
   memset(w, 0, sizeof(*w));
   return ok;
}

static bool tg_request(struct tg_worker *w, const uint32_t *words, uint32_t n,
                       struct tgd3d_gm20b_program *out, uint64_t *backend,
                       bool *unsupported)
{
   *unsupported = false;
   if (n > TG_IPC_MAX || (n && (!words || n < 3 || !out))) return false;
   const uint32_t seq = ++w->sequence;
   struct tg_mail *m = w->mail;
   m->sequence = seq;
   m->operation = n ? TG_IPC_COMPILE : TG_IPC_NOOP;
   m->count = n;
   m->vertex = n ? words[0] >> 16 : 0;
   if (n)
      memcpy(m->tokens, words, n * sizeof(uint32_t));
   MemoryBarrier();
   if (!SetEvent(w->pass[1]) || !tg_ready(w) || m->done != seq ||
       m->version != TG_IPC_VERSION)
      return false;
   *backend = m->ticks;
   if (n && m->code == 0) {
      *unsupported = true;
      return false;
   }
   if (m->code != (n ? 1u : 2u)) return false;
   if (n) {
      const uint32_t size = m->result.code_bytes;
      if (!size || (size & 63) || size > sizeof(out->code) ||
          m->result.vertex != (words[0] >> 16) || m->result.gprs < 4 ||
          m->result.gprs > 255) return false;
      memcpy(out, &m->result, offsetof(struct tgd3d_gm20b_program, code) + size);
   }
   return true;
}
