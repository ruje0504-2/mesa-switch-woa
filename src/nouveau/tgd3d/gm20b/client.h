/* SPDX-License-Identifier: MIT */
#include "mail.h"
#include <wchar.h>

/* Single synchronous caller. The driver holds its compiler lock across a request. */

struct tg_worker {
   HANDLE pass[3], process;
   HANDLE job; /* The only one of its kind. The worker ends when it is closed. */
   struct tg_mail *mail;
   uint32_t sequence; /* Of the last question. */
   /* The worker owes the answer to it, or its greeting. Until that has come
    * the mailbox is not touched and nobody waits another time. */
   bool owes;
   ULONGLONG since; /* In 100 ns, without the time in which the machine slept. */
};

enum tg_answer {
   TG_ANSWER_PROGRAM,
   TG_ANSWER_UNSUPPORTED, /* The regular translator has to do this one. */
   TG_ANSWER_LATE,        /* So it has this time, later ones may ask again. */
   TG_ANSWER_LOST,        /* There will be no more answers. */
};

/* A game may start the worker while it loads its levels from the same disk,
 * and the disk may have to bring back its memory at any time. No thread waits
 * longer than this for it, but an answer which takes longer is not the last.
 * After TG_WAIT_END it is, for its greeting as for any other. A worker which
 * is busy with a shader for so long also leaves by itself, see tg_serve(), but
 * one which hangs before it gets there cannot. All of them in milliseconds. */
#ifndef TG_WAIT_ANSWER
#define TG_WAIT_GREETING 400u
#define TG_WAIT_ANSWER 80u
#define TG_WAIT_END 10000u
#endif

static void tg_owes(struct tg_worker *w)
{
   w->owes = true;
   QueryUnbiasedInterruptTime(&w->since);
}

/* Takes in what the worker owes. Whether that is still wanted or came too late
 * for its question, it has to be the answer to it before there is another. */
static enum tg_answer tg_await(struct tg_worker *w, DWORD timeout)
{
   const HANDLE wait[] = { w->pass[2], w->process };
   ULONGLONG now;
   switch (WaitForMultipleObjects(2, wait, FALSE, timeout)) {
   case WAIT_OBJECT_0: break;
   case WAIT_TIMEOUT:
      QueryUnbiasedInterruptTime(&now);
      return now - w->since < TG_WAIT_END * 10000ull ? TG_ANSWER_LATE : TG_ANSWER_LOST;
   default: return TG_ANSWER_LOST;
   }
   MemoryBarrier();
   const struct tg_mail *m = w->mail;
   if (m->version != TG_IPC_VERSION || m->abi != IMAGE_FILE_MACHINE_ARM64 || m->done != w->sequence)
      return TG_ANSWER_LOST;
   w->owes = false;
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
   w->job = CreateJobObjectW(NULL, NULL);
   JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
   memset(&limits, 0, sizeof(limits));
   limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
   if (!w->pass[0] || !w->pass[1] || !w->pass[2] || !w->job ||
       !SetInformationJobObject(w->job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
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
   /* Nor does the worker keep the game's current directory in use. */
   memcpy(directory, exe, (size_t)(name - exe + 1) * sizeof(WCHAR));
   directory[name - exe + 1] = 0;
   memcpy(name + 1, filename, sizeof(filename));
   int len = swprintf(args, 512, L"\"%ls\" %u %u %u", exe,
                      (unsigned)(uintptr_t)w->pass[0], (unsigned)(uintptr_t)w->pass[1],
                      (unsigned)(uintptr_t)w->pass[2]);
   if (len < 0 || len >= 512) return TG_ANSWER_LOST;
   SIZE_T bytes = 0;
   STARTUPINFOEXW si;
   memset(&si, 0, sizeof(si));
   si.StartupInfo.cb = sizeof(si);
   InitializeProcThreadAttributeList(NULL, 2, 0, &bytes);
   if (!bytes) return TG_ANSWER_LOST;
   si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(bytes);
   if (!si.lpAttributeList ||
       !InitializeProcThreadAttributeList(si.lpAttributeList, 2, 0, &bytes)) {
      free(si.lpAttributeList);
      return TG_ANSWER_LOST;
   }
   PROCESS_INFORMATION pi;
   memset(&pi, 0, sizeof(pi));
   /* It is in the job from its first moment on, so that there is none in which
    * the game could end without it. It has nothing to say, and with a console
    * there would be a second process. */
   bool ok = UpdateProcThreadAttribute(si.lpAttributeList, 0,
                                      PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                      w->pass, sizeof(w->pass), NULL, NULL) &&
             UpdateProcThreadAttribute(si.lpAttributeList, 0,
                                      PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                      &w->job, sizeof(w->job), NULL, NULL) &&
             CreateProcessW(exe, args, NULL, NULL, TRUE,
                            DETACHED_PROCESS | EXTENDED_STARTUPINFO_PRESENT,
                            NULL, directory, &si.StartupInfo, &pi);
   DeleteProcThreadAttributeList(si.lpAttributeList);
   free(si.lpAttributeList);
   if (!ok) return TG_ANSWER_LOST;
   w->process = pi.hProcess;
   tg_owes(w);
   CloseHandle(pi.hThread);
   for (int i = 0; i < 3; ++i)
      SetHandleInformation(w->pass[i], HANDLE_FLAG_INHERIT, 0);
   return tg_await(w, TG_WAIT_GREETING);
}

/* Does not wait. The worker ends whatever it is doing, for nobody will read
 * what it owes, and the system does the same if the game ends without this. */
static void tg_close(struct tg_worker *w)
{
   if (w->mail) UnmapViewOfFile(w->mail);
   for (unsigned i = 0; i < 3; ++i)
      if (w->pass[i]) CloseHandle(w->pass[i]);
   if (w->process) CloseHandle(w->process);
   if (w->job) CloseHandle(w->job);
   memset(w, 0, sizeof(*w));
}

static enum tg_answer tg_request(struct tg_worker *w, const uint32_t *words, uint32_t n,
                                 struct tgd3d_gm20b_program *out, uint64_t *backend)
{
   if (n > TG_IPC_MAX || (n && (!words || n < 3 || !out))) return TG_ANSWER_UNSUPPORTED;
   enum tg_answer answer;
   if (w->owes && (answer = tg_await(w, 0)) != TG_ANSWER_PROGRAM) return answer;
   struct tg_mail *m = w->mail;
   m->sequence = ++w->sequence;
   m->operation = n ? TG_IPC_COMPILE : TG_IPC_NOOP;
   m->count = n;
   m->vertex = n ? words[0] >> 16 : 0;
   if (n)
      memcpy(m->tokens, words, n * sizeof(uint32_t));
   MemoryBarrier();
   tg_owes(w);
   if (!SetEvent(w->pass[1])) return TG_ANSWER_LOST;
   if ((answer = tg_await(w, TG_WAIT_ANSWER)) != TG_ANSWER_PROGRAM) return answer;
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
