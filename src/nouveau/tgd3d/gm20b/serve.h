/* SPDX-License-Identifier: MIT */
#ifndef TG_ARM_SERVE_H
#define TG_ARM_SERVE_H
#include "mail.h"

/* The compiler process. test_late.cpp runs the same loop with a compiler
 * which takes as long as it is told. */

typedef bool (*tg_compile)(const uint32_t *words, uint32_t count, bool vertex,
                           struct tgd3d_gm20b_program *out);

static void CALLBACK tg_give_up(PTP_CALLBACK_INSTANCE instance, void *context, PTP_TIMER timer)
{
   (void)instance; (void)context; (void)timer;
   TerminateProcess(GetCurrentProcess(), 8);
}

/* Answers until the process is ended from outside, see tg_close(). A shader
 * which takes more than `longest` milliseconds ends it as well: the client has
 * no thread to look after it and may never ask again, while a loop without an
 * end would keep one of the few cores of the machine. */
static int tg_serve(int argc, char **argv, tg_compile compile, uint32_t longest)
{
   HANDLE pass[3]; /* The mailbox and the events for questions and answers. */
   if (argc != 4) return 1;
   for (int i = 0; i < 3; ++i) {
      char *end = NULL;
      const uint64_t value = strtoull(argv[i + 1], &end, 10);
      if (*end || !value || value > UINT32_MAX) return 1;
      pass[i] = (HANDLE)(uintptr_t)value;
   }
   struct tg_mail *mail = (struct tg_mail *)MapViewOfFile(pass[0], FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*mail));
   if (!mail) return 2;
   if (mail->version != TG_IPC_VERSION) return 3;
   PTP_TIMER alarm = CreateThreadpoolTimer(tg_give_up, NULL, NULL);
   if (!alarm) return 4;
   ULARGE_INTEGER due;
   due.QuadPart = 0 - (ULONGLONG)longest * 10000; /* From now on, in 100 ns. */
   FILETIME limit;
   limit.dwLowDateTime = due.LowPart;
   limit.dwHighDateTime = due.HighPart;

   mail->abi = IMAGE_FILE_MACHINE_ARM64;
   if (!SetEvent(pass[2])) return 5;
   while (WaitForSingleObject(pass[1], INFINITE) == WAIT_OBJECT_0) {
      MemoryBarrier();
      const uint32_t sequence = mail->sequence, operation = mail->operation;
      const uint32_t count = mail->count, vertex = mail->vertex;
      const uint64_t start = tg_ticks();
      uint32_t code = 0;
      if (operation == TG_IPC_COMPILE && count >= 3 && count <= TG_IPC_MAX && vertex <= 1) {
         uint32_t words[TG_IPC_MAX];
         struct tgd3d_gm20b_program program;
         memcpy(words, mail->tokens, count * sizeof(words[0]));
         memset(&program, 0, sizeof(program));
         SetThreadpoolTimer(alarm, &limit, 0, 0);
         const bool made = compile(words, count, vertex != 0, &program);
         SetThreadpoolTimer(alarm, NULL, 0, 0);
         if (made && program.code_bytes && program.code_bytes <= sizeof(program.code)) {
            memcpy(&mail->result, &program, offsetof(struct tgd3d_gm20b_program, code) + program.code_bytes);
            code = 1;
         }
      } else if (operation == TG_IPC_NOOP) {
         code = 2;
      }
      mail->code = code;
      mail->ticks = tg_ticks() - start;
      mail->done = sequence;
      MemoryBarrier();
      if (!SetEvent(pass[2])) return 6;
   }
   return 7;
}
#endif
