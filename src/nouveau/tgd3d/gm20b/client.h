/* SPDX-License-Identifier: MIT */
#include "mail.h"
#include <wchar.h>

/* Single synchronous caller. The driver holds its compiler lock across a request. */

struct tg_worker {
   HANDLE pass[4], process;
   struct tg_mail *mail;
   uint32_t sequence;
   /* The worker owes its greeting or an answer, since then. Until it has
    * come the mailbox is not touched and nobody waits another time. */
   bool owes, greeted;
   ULONGLONG since;
};

enum tg_answer {
   TG_ANSWER_PROGRAM,
   TG_ANSWER_UNSUPPORTED, /* The regular translator has to do this one. */
   TG_ANSWER_LATE,        /* So it has this time, later ones may ask again. */
   TG_ANSWER_LOST,        /* There will be no more answers. */
};

/* A game may start the worker while it loads its levels from the same disk,
 * and the disk may have to bring back its memory at any time. No thread waits
 * longer than this for it, but an answer which takes longer is not the last. */
#define TG_WAIT_GREETING 400u
#define TG_WAIT_ANSWER 80u
#define TG_WAIT_EVER 10000u

static enum tg_answer tg_await(struct tg_worker *w, DWORD timeout)
{
   HANDLE wait[] = { w->pass[2], w->process };
   switch (WaitForMultipleObjects(2, wait, FALSE, timeout)) {
   case WAIT_OBJECT_0: break;
   case WAIT_TIMEOUT:
      return GetTickCount64() - w->since > TG_WAIT_EVER ? TG_ANSWER_LOST : TG_ANSWER_LATE;
   default: return TG_ANSWER_LOST;
   }
   MemoryBarrier();
   w->owes = false;
   if (!w->greeted) {
      if (w->mail->abi != IMAGE_FILE_MACHINE_ARM64) return TG_ANSWER_LOST;
      w->greeted = true;
   }
   return TG_ANSWER_PROGRAM;
}

/* TG_ANSWER_PROGRAM if the worker can be asked. */
static enum tg_answer tg_open(struct tg_worker *w)
{
   SECURITY_ATTRIBUTES attrs = { sizeof(SECURITY_ATTRIBUTES), NULL, TRUE };
   w->pass[0] = CreateFileMappingW(INVALID_HANDLE_VALUE, &attrs, PAGE_READWRITE,
                                    0, sizeof(*w->mail), NULL);
   w->pass[1] = CreateEventW(&attrs, FALSE, FALSE, NULL);
   w->pass[2] = CreateEventW(&attrs, FALSE, FALSE, NULL);
   if (!w->pass[0] || !w->pass[1] || !w->pass[2] ||
       !DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(),
                        &w->pass[3], SYNCHRONIZE, TRUE, 0))
      return TG_ANSWER_LOST;
   w->mail = (struct tg_mail *)MapViewOfFile(w->pass[0], FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*w->mail));
   if (!w->mail)
      return TG_ANSWER_LOST;
   w->mail->version = TG_IPC_VERSION;
   WCHAR exe[MAX_PATH], directory[MAX_PATH], args[512];
   /* The executable must be a sibling of the loaded UMD. Ignore the game's
    * current directory, executable search path and any filename in the request. */
   static const WCHAR filename[] = L"tg-compiler-arm64.exe";
   HMODULE module = NULL;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, filename, &module))
      return TG_ANSWER_LOST;
   DWORD n = GetModuleFileNameW(module, exe, MAX_PATH);
   if (n == 0 || n >= MAX_PATH) return TG_ANSWER_LOST;
   WCHAR *name = wcsrchr(exe, L'\\');
   if (!name || (size_t)(name - exe) + 1 + sizeof(filename) / sizeof(WCHAR) > MAX_PATH)
      return TG_ANSWER_LOST;
   /* Nor is that directory kept in use by a worker which outlives the game. */
   memcpy(directory, exe, (size_t)(name - exe + 1) * sizeof(WCHAR));
   directory[name - exe + 1] = 0;
   memcpy(name + 1, filename, sizeof(filename));
   int len = swprintf(args, 512, L"\"%ls\" %u %u %u %u", exe,
                      (unsigned)(uintptr_t)w->pass[0], (unsigned)(uintptr_t)w->pass[1],
                      (unsigned)(uintptr_t)w->pass[2], (unsigned)(uintptr_t)w->pass[3]);
   if (len < 0 || len >= 512) return TG_ANSWER_LOST;
   SIZE_T bytes = 0;
   STARTUPINFOEXW si;
   memset(&si, 0, sizeof(si));
   si.StartupInfo.cb = sizeof(si);
   InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
   if (!bytes) return TG_ANSWER_LOST;
   si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(bytes);
   if (!si.lpAttributeList ||
       !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) {
      free(si.lpAttributeList);
      return TG_ANSWER_LOST;
   }
   PROCESS_INFORMATION pi;
   memset(&pi, 0, sizeof(pi));
   bool ok = UpdateProcThreadAttribute(si.lpAttributeList, 0,
                                      PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      w->pass, sizeof(w->pass), NULL, NULL) &&
             CreateProcessW(exe, args, NULL, NULL, TRUE,
                            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                            NULL, directory, &si.StartupInfo, &pi);
   DeleteProcThreadAttributeList(si.lpAttributeList);
   free(si.lpAttributeList);
   if (!ok) return TG_ANSWER_LOST;
   w->process = pi.hProcess;
   w->owes = true;
   w->since = GetTickCount64();
   CloseHandle(pi.hThread);
   for (int i = 0; i < 4; ++i)
      SetHandleInformation(w->pass[i], HANDLE_FLAG_INHERIT, 0);
   return tg_await(w, TG_WAIT_GREETING);
}

static bool tg_close(struct tg_worker *w, bool wait)
{
   bool ok = true;
   if (w->process) {
      if (w->owes && GetTickCount64() - w->since > TG_WAIT_EVER)
         TerminateProcess(w->process, 1);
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

static enum tg_answer tg_request(struct tg_worker *w, const uint32_t *words, uint32_t n,
                                 struct tgd3d_gm20b_program *out, uint64_t *backend)
{
   if (n > TG_IPC_MAX || (n && (!words || n < 3 || !out))) return TG_ANSWER_UNSUPPORTED;
   enum tg_answer answer;
   if (w->owes && (answer = tg_await(w, 0)) != TG_ANSWER_PROGRAM) return answer;
   const uint32_t seq = ++w->sequence;
   struct tg_mail *m = w->mail;
   m->sequence = seq;
   m->operation = n ? TG_IPC_COMPILE : TG_IPC_NOOP;
   m->count = n;
   m->vertex = n ? words[0] >> 16 : 0;
   if (n)
      memcpy(m->tokens, words, n * sizeof(uint32_t));
   MemoryBarrier();
   w->owes = true;
   w->since = GetTickCount64();
   if (!SetEvent(w->pass[1])) return TG_ANSWER_LOST;
   if ((answer = tg_await(w, TG_WAIT_ANSWER)) != TG_ANSWER_PROGRAM) return answer;
   if (m->done != seq || m->version != TG_IPC_VERSION) return TG_ANSWER_LOST;
   *backend = m->ticks;
   if (n && m->code == 0) return TG_ANSWER_UNSUPPORTED;
   if (m->code != (n ? 1u : 2u)) return TG_ANSWER_LOST;
   if (n) {
      const uint32_t size = m->result.code_bytes;
      if (!size || (size & 63) || size > sizeof(out->code) ||
          m->result.vertex != (words[0] >> 16) || m->result.gprs < 4 ||
          m->result.gprs > 255) return TG_ANSWER_LOST;
      memcpy(out, &m->result, offsetof(struct tgd3d_gm20b_program, code) + size);
   }
   return TG_ANSWER_PROGRAM;
}
