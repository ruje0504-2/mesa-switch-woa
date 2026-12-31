/* SPDX-License-Identifier: MIT */
#include "mail.h"
#if !defined(__aarch64__) || defined(_M_ARM64EC)
#error This target is a standalone native ARM64 executable
#endif

static int serve(HANDLE memory, HANDLE request, HANDLE reply, HANDLE parent)
{
   struct tg_mail *mail = MapViewOfFile(memory, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*mail));
   if (!mail)
      return 2;
   int ret = 0;
   if (mail->version != TG_IPC_VERSION) {
      ret = 3;
      goto out;
   }
   mail->abi = IMAGE_FILE_MACHINE_ARM64;
   if (!SetEvent(reply)) {
      ret = 4;
      goto out;
   }
   DWORD signalled;
   HANDLE wait[] = { parent, request };
   while ((signalled = WaitForMultipleObjects(2, wait, FALSE, INFINITE)) == WAIT_OBJECT_0 + 1) {
      MemoryBarrier();
      const uint32_t seq = mail->sequence;
      const uint32_t op = mail->operation;
      const uint32_t count = mail->count;
      const uint32_t vs = mail->vertex;
      if (op == TG_IPC_STOP)
         break;
      uint32_t rc = 0;
      const uint64_t start = tg_ticks();
      if (op == TG_IPC_COMPILE && count >= 3 && count <= TG_IPC_MAX && vs <= 1) {
         uint32_t copy[TG_IPC_MAX];
         memcpy(copy, mail->tokens, count * sizeof(copy[0]));
         struct tgd3d_gm20b_program p = {0};
         if (tgd3d_gm20b_compile_dxbc(copy, count, vs != 0, &p)) {
            const size_t header = offsetof(struct tgd3d_gm20b_program, code);
            if (p.code_bytes && p.code_bytes <= sizeof(p.code)) {
               memcpy(&mail->result, &p, header + p.code_bytes);
               rc = 1;
            }
         }
      } else if (op == TG_IPC_NOOP) {
         rc = 2;
      }
      mail->code = rc;
      mail->ticks = tg_ticks() - start;
      mail->done = seq;
      MemoryBarrier();
      if (!SetEvent(reply)) {
         ret = 5;
         goto out;
      }
   }
   if (signalled == WAIT_FAILED)
      ret = 6;
out:
   UnmapViewOfFile(mail);
   return ret;
}

int main(int argc, char **argv)
{
   if (argc != 5) return 1;
   HANDLE args[4];
   for (unsigned i = 0; i < 4; ++i) {
      char *end = NULL;
      uintptr_t u = (uintptr_t)strtoull(argv[i+1], &end, 10);
      if (!end || *end || u == 0 || u > UINT32_MAX)
         return 1;
      args[i] = (HANDLE)u;
   }
   int status = serve(args[0], args[1], args[2], args[3]);
   for (unsigned i = 0; i < 4; ++i)
      CloseHandle(args[i]);
   return status;
}
