/* SPDX-License-Identifier: MIT
 * What the driver does if the compiler answers late, or not at all. This
 * program is its own compiler: it copies itself beside itself under the name
 * which client.h starts. The questions say how long it is to take. */
#include "client.h"
#include <cstdio>

enum : uint32_t { ANSWER = 0x100, REFUSE = 0x200, LEAVE = 0x300, DELAY = 0xffff };

static HANDLE handle_of(const char *text) { return HANDLE(uintptr_t(strtoull(text, nullptr, 10))); }

static int serve(char **argv)
{
   const HANDLE request = handle_of(argv[2]), reply = handle_of(argv[3]), parent = handle_of(argv[4]);
   auto *mail = static_cast<tg_mail *>(MapViewOfFile(handle_of(argv[1]), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(tg_mail)));
   if (!mail || mail->version != TG_IPC_VERSION) return 2;
   char greeting[16] = {};
   GetEnvironmentVariableA("TG_TEST_GREETING", greeting, sizeof greeting);
   Sleep(DWORD(atoi(greeting)));
   mail->abi = strchr(greeting, 'x') ? 0 : IMAGE_FILE_MACHINE_ARM64;
   SetEvent(reply);
   const HANDLE wait[] = {parent, request};
   while (WaitForMultipleObjects(2, wait, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
      const uint32_t sequence = mail->sequence;
      if (mail->operation == TG_IPC_STOP) return 0;
      const uint32_t what = mail->tokens[2];
      Sleep(what & DELAY);
      if ((what & ~DELAY) == LEAVE << 16) return 7;
      mail->result = {};
      mail->result.vertex = mail->vertex;
      mail->result.gprs = 4;
      mail->result.code_bytes = 64;
      mail->result.code[0] = mail->tokens[1];
      mail->code = (what & ~DELAY) == ANSWER << 16;
      mail->done = sequence;
      MemoryBarrier();
      SetEvent(reply);
   }
   return 1;
}

static int failures;
static void check(bool ok, const char *what)
{
   if (!ok) ++failures;
   std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
}

/* One question, which has to be answered as given and in time. */
static void ask(tg_worker *w, uint32_t what, uint32_t delay, tg_answer expected, DWORD longest, const char *name)
{
   static uint32_t number;
   const uint32_t tokens[3] = {0, ++number, what << 16 | delay};
   tgd3d_gm20b_program program = {};
   uint64_t ticks;
   const ULONGLONG start = GetTickCount64();
   const tg_answer answer = tg_request(w, tokens, 3, &program, &ticks);
   const ULONGLONG took = GetTickCount64() - start;
   check(answer == expected && took <= longest && (answer != TG_ANSWER_PROGRAM || program.code[0] == number), name);
}

int main(int argc, char **argv)
{
   if (argc == 5) return serve(argv);
   WCHAR self[MAX_PATH], worker[MAX_PATH];
   if (!GetModuleFileNameW(nullptr, self, MAX_PATH)) return 2;
   wcscpy(worker, self);
   wcscpy(wcsrchr(worker, L'\\') + 1, L"tg-compiler-arm64.exe");
   if (!CopyFileW(self, worker, FALSE)) return 2;

   tg_worker w{};
   SetEnvironmentVariableA("TG_TEST_GREETING", "0");
   check(tg_open(&w) == TG_ANSWER_PROGRAM, "a worker which is there at once");
   ask(&w, ANSWER, 0, TG_ANSWER_PROGRAM, 70, "an answer");
   ask(&w, REFUSE, 0, TG_ANSWER_UNSUPPORTED, 70, "a shader for the other translator");
   ask(&w, ANSWER, 400, TG_ANSWER_LATE, 200, "an answer which takes too long");
   ask(&w, ANSWER, 0, TG_ANSWER_LATE, 20, "no waiting while it is outstanding");
   ask(&w, ANSWER, 0, TG_ANSWER_LATE, 20, "however many ask");
   Sleep(500);
   ask(&w, ANSWER, 0, TG_ANSWER_PROGRAM, 70, "the next one after it, not the late one");
   ask(&w, LEAVE, 0, TG_ANSWER_LOST, 70, "a worker which leaves");
   check(!tg_close(&w, true) && !w.process, "is reported when it is closed");

   SetEnvironmentVariableA("TG_TEST_GREETING", "900");
   ULONGLONG start = GetTickCount64();
   check(tg_open(&w) == TG_ANSWER_LATE && GetTickCount64() - start < 700, "a worker which starts slowly");
   ask(&w, ANSWER, 0, TG_ANSWER_LATE, 20, "is not waited for again");
   Sleep(900);
   ask(&w, ANSWER, 0, TG_ANSWER_PROGRAM, 70, "and answers once it is there");
   ask(&w, ANSWER, 300, TG_ANSWER_LATE, 200, "a late answer");
   check(tg_close(&w, true), "leaves when it has finished");

   w = {};
   SetEnvironmentVariableA("TG_TEST_GREETING", "0x");
   check(tg_open(&w) == TG_ANSWER_LOST, "a worker of another architecture");
   tg_close(&w, true);
   w = {};
   SetEnvironmentVariableA("TG_TEST_GREETING", "0");
   check(tg_open(&w) == TG_ANSWER_PROGRAM, "another one");
   ask(&w, ANSWER, 12000, TG_ANSWER_LATE, 200, "an answer which takes for ever");
   Sleep(10200);
   ask(&w, ANSWER, 0, TG_ANSWER_LOST, 20, "is given up");
   start = GetTickCount64();
   check(!tg_close(&w, true) && GetTickCount64() - start < 1000, "with its worker");
   DeleteFileW(worker);
   check(tg_open(&w) == TG_ANSWER_LOST, "no worker at all");
   tg_close(&w, false);
   std::printf("%s\n", failures ? "FAILED" : "PASS late and lost answers of the compiler");
   return failures != 0;
}
