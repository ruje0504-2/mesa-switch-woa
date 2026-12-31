/* SPDX-License-Identifier: MIT
 * What the driver does if the compiler answers late, wrongly or not at all,
 * and that nothing stays behind of it. This program is its own compiler: it
 * works with two copies of itself, in a directory which it makes and removes,
 * and one of them has the name which client.h starts. The questions say what
 * the compiler is to do. */

/* More patience than a game has, for a busy machine. The answers which are
 * expected in time have none to spare otherwise. */
#define TG_WAIT_GREETING 1500u
#define TG_WAIT_ANSWER 300u
#define TG_WAIT_END 4000u
#include "client.h"
#include "serve.h"
#include <cstdio>
#include <initializer_list>

enum : uint32_t {
   ANSWER = 1 << 16, REFUSE = 2 << 16, LEAVE = 3 << 16, HANG = 4 << 16,
   OTHER_QUESTION = 5 << 16, OTHER_VERSION = 6 << 16,
   DELAY = 0xffff, // Milliseconds before that.
};

/* The compiler. */
static tg_mail *mail;
static HANDLE reply;

static bool compile(const uint32_t *words, uint32_t, bool vertex, tgd3d_gm20b_program *out)
{
   const uint32_t what = words[2] & ~DELAY;
   Sleep(words[2] & DELAY);
   if (what == LEAVE) TerminateProcess(GetCurrentProcess(), 9);
   while (what == HANG) YieldProcessor();
   if (what == OTHER_QUESTION || what == OTHER_VERSION) {
      mail->done = mail->sequence + (what == OTHER_QUESTION);
      mail->version += what == OTHER_VERSION;
      SetEvent(reply);
      Sleep(INFINITE);
   }
   out->vertex = vertex;
   out->gprs = 4;
   out->code_bytes = 64;
   out->code[0] = words[1];
   return what == ANSWER;
}

static int serve(int argc, char **argv)
{
   char greeting[16] = {}, longest[16] = {};
   GetEnvironmentVariableA("TG_TEST_GREETING", greeting, sizeof greeting);
   GetEnvironmentVariableA("TG_TEST_LONGEST", longest, sizeof longest);
   Sleep(DWORD(atoi(greeting)));
   const auto handle = [&](int i) { return HANDLE(uintptr_t(strtoull(argv[i], nullptr, 10))); };
   mail = static_cast<tg_mail *>(MapViewOfFile(handle(1), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(tg_mail)));
   reply = handle(3);
   if (strchr(greeting, 'x')) { // The greeting of another architecture.
      SetEvent(reply);
      Sleep(INFINITE);
   }
   return tg_serve(argc, argv, compile, uint32_t(atoi(longest)));
}

/* The client. */
static int failures;
static void check(bool ok, const char *what)
{
   if (!ok) ++failures;
   std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
   std::fflush(stdout);
}

static tg_answer open(tg_worker *w, const char *greeting, const char *longest)
{
   SetEnvironmentVariableA("TG_TEST_GREETING", greeting);
   SetEnvironmentVariableA("TG_TEST_LONGEST", longest);
   return tg_open(w);
}

/* One question. Unless it is the first one which gets no answer, that has to be
 * known without waiting. */
enum Wait { WAITS, KNOWN };
static void ask(tg_worker *w, uint32_t what, tg_answer expected, const char *name, Wait wait = WAITS)
{
   static uint32_t number;
   const uint32_t tokens[3] = {0, ++number, what};
   tgd3d_gm20b_program program = {};
   uint64_t ticks;
   const ULONGLONG start = GetTickCount64();
   const tg_answer answer = tg_request(w, tokens, 3, &program, &ticks);
   const ULONGLONG took = GetTickCount64() - start;
   check(answer == expected && took < (wait == KNOWN ? TG_WAIT_ANSWER / 2 : TG_WAIT_ANSWER * 3) &&
         (answer != TG_ANSWER_PROGRAM || program.code[0] == number), name);
}

/* Whatever the compiler is doing, this takes no time, and then it is gone. */
static void close(tg_worker *w, const char *name)
{
   HANDLE process = nullptr;
   DuplicateHandle(GetCurrentProcess(), w->process, GetCurrentProcess(), &process, SYNCHRONIZE, FALSE, 0);
   const ULONGLONG start = GetTickCount64();
   tg_close(w);
   const ULONGLONG took = GetTickCount64() - start;
   check(process && took < 100 && WaitForSingleObject(process, 2000) == WAIT_OBJECT_0 && !w->process && !w->job, name);
   if (process) CloseHandle(process);
}

static void answers()
{
   tg_worker w{};
   check(open(&w, "0", "60000") == TG_ANSWER_PROGRAM, "a compiler which is there at once");
   ask(&w, ANSWER, TG_ANSWER_PROGRAM, "an answer");
   ask(&w, REFUSE, TG_ANSWER_UNSUPPORTED, "a shader for the other translator");
   ask(&w, ANSWER | 1000, TG_ANSWER_LATE, "an answer which takes too long");
   ask(&w, ANSWER, TG_ANSWER_LATE, "no waiting while it is outstanding", KNOWN);
   ask(&w, ANSWER, TG_ANSWER_LATE, "however many ask", KNOWN);
   Sleep(1200);
   ask(&w, ANSWER, TG_ANSWER_PROGRAM, "the next one after it, not the late one");
   close(&w, "a compiler with nothing to do ends when it is closed");

   check(open(&w, "0", "60000") == TG_ANSWER_PROGRAM, "one which leaves");
   ask(&w, LEAVE, TG_ANSWER_LOST, "is noticed", KNOWN);
   close(&w, "and closed");

   check(open(&w, "2500", "60000") == TG_ANSWER_LATE, "one which starts slowly");
   ask(&w, ANSWER, TG_ANSWER_LATE, "is not waited for again", KNOWN);
   Sleep(2000);
   ask(&w, ANSWER, TG_ANSWER_PROGRAM, "and answers once it is there");
   ask(&w, HANG, TG_ANSWER_LATE, "an answer without an end");
   close(&w, "the compiler ends although it is busy with it");
   check(open(&w, "60000", "60000") == TG_ANSWER_LATE, "one which has not begun");
   close(&w, "ends as well");

   check(open(&w, "0", "1000") == TG_ANSWER_PROGRAM, "one with a limit");
   ask(&w, ANSWER, TG_ANSWER_PROGRAM, "answers");
   Sleep(TG_WAIT_END + 500);
   ask(&w, ANSWER, TG_ANSWER_PROGRAM, "however long nobody asks");
   ask(&w, HANG, TG_ANSWER_LATE, "but if there is no end to an answer");
   check(WaitForSingleObject(w.process, 5000) == WAIT_OBJECT_0, "it leaves by itself");
   ask(&w, ANSWER, TG_ANSWER_LOST, "and nobody asks it again", KNOWN);
   close(&w, "and it is closed");

   /* Without such a limit, or if it hangs before that, the next question ends
    * it after a while. The device goes on, with the other translator. */
   check(open(&w, "60000", "60000") == TG_ANSWER_LATE, "one which never begins");
   ask(&w, ANSWER, TG_ANSWER_LATE, "could still do so", KNOWN);
   Sleep(TG_WAIT_END);
   ask(&w, ANSWER, TG_ANSWER_LOST, "but not for ever", KNOWN);
   close(&w, "and it ends");
   check(open(&w, "0", "60000") == TG_ANSWER_PROGRAM, "one without a limit");
   ask(&w, HANG, TG_ANSWER_LATE, "which gets to no end");
   ask(&w, ANSWER, TG_ANSWER_LATE, "could still do so", KNOWN);
   Sleep(TG_WAIT_END);
   ask(&w, ANSWER, TG_ANSWER_LOST, "but not for ever", KNOWN);
   close(&w, "and it ends");

   /* An answer has to belong to the question and the interface, whether
    * somebody waits for it or finds it before the next question. */
   check(open(&w, "0x", "60000") == TG_ANSWER_LOST, "a compiler of another architecture");
   close(&w, "ends");
   for (const uint32_t what : {OTHER_QUESTION, OTHER_VERSION}) {
      const bool question = what == OTHER_QUESTION;
      check(open(&w, "0", "60000") == TG_ANSWER_PROGRAM, "one which confuses something");
      ask(&w, what, TG_ANSWER_LOST, question ? "an answer to another question" : "an answer of another version", KNOWN);
      close(&w, "is the last one");
      check(open(&w, "0", "60000") == TG_ANSWER_PROGRAM, "and another one");
      ask(&w, what | 600, TG_ANSWER_LATE, question ? "a late answer to another question" : "a late answer of another version");
      Sleep(800);
      ask(&w, ANSWER, TG_ANSWER_LOST, "nothing is asked after it", KNOWN);
      close(&w, "and it is closed");
   }
}

/* A game which does not close anything. */
static void disappear(bool busy)
{
   tg_worker w{};
   check(open(&w, "0", "60000") == TG_ANSWER_PROGRAM, "a compiler");
   if (busy) ask(&w, HANG, TG_ANSWER_LATE, "which is busy for ever");
   TerminateProcess(GetCurrentProcess(), failures != 0);
}

/* Runs a copy of this program. All the processes which come of it are in the
 * job, and none may be left after the copy has ended. */
static void run(const WCHAR *exe, const WCHAR *mode, DWORD processes, const char *name)
{
   std::printf("%s\n", name);
   std::fflush(stdout);
   WCHAR args[64];
   swprintf(args, 64, L"test %ls", mode);
   STARTUPINFOW si = {};
   si.cb = sizeof si;
   PROCESS_INFORMATION pi = {};
   JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
   limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
   const HANDLE job = CreateJobObjectW(nullptr, nullptr);
   DWORD status = 1;
   if (job && SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits) &&
       CreateProcessW(exe, args, nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
      if (!AssignProcessToJobObject(job, pi.hProcess) || ResumeThread(pi.hThread) == DWORD(-1) ||
          WaitForSingleObject(pi.hProcess, 60000) != WAIT_OBJECT_0 || !GetExitCodeProcess(pi.hProcess, &status))
         TerminateProcess(pi.hProcess, 1);
      CloseHandle(pi.hThread);
      CloseHandle(pi.hProcess);
   }
   check(!status, name);
   JOBOBJECT_BASIC_ACCOUNTING_INFORMATION count = {};
   const ULONGLONG start = GetTickCount64();
   BOOL known;
   while ((known = QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &count, sizeof count, nullptr)) &&
          count.ActiveProcesses && GetTickCount64() - start < 2000)
      Sleep(5);
   check(known && count.TotalProcesses >= processes && !count.ActiveProcesses, "no process of it is left");
   if (job) CloseHandle(job);
}

static bool copy(const WCHAR *directory, const WCHAR *name, WCHAR (&path)[MAX_PATH])
{
   WCHAR self[MAX_PATH];
   const DWORD length = GetModuleFileNameW(nullptr, self, MAX_PATH);
   const int n = swprintf(path, MAX_PATH, L"%ls\\%ls", directory, name);
   return length && length < MAX_PATH && n > 0 && n < MAX_PATH && CopyFileW(self, path, TRUE);
}

/* The system may still have an eye on a program which has just ended. */
template<typename F> static bool eventually(F remove)
{
   for (int i = 0; i < 100; ++i, Sleep(50))
      if (remove()) return true;
   return false;
}

int main(int argc, char **argv)
{
   if (argc == 4) return serve(argc, argv);
   if (argc == 2) {
      if (!strcmp(argv[1], "answers")) answers();
      else if (!strcmp(argv[1], "idle")) disappear(false);
      else if (!strcmp(argv[1], "busy")) disappear(true);
      else {
         tg_worker w{};
         check(open(&w, "0", "60000") == TG_ANSWER_LOST && !w.process, "there is no compiler");
         tg_close(&w);
      }
      return failures != 0;
   }

   WCHAR temp[MAX_PATH], directory[MAX_PATH], test[MAX_PATH], compiler[MAX_PATH];
   const DWORD length = GetTempPathW(MAX_PATH, temp);
   bool made = false;
   for (int i = 0; length && length < MAX_PATH && i < 100 && !made; ++i) {
      const int n = swprintf(directory, MAX_PATH, L"%lstg-late-%lu-%d", temp, GetCurrentProcessId(), i);
      if (n <= 0 || n >= MAX_PATH) break;
      made = CreateDirectoryW(directory, nullptr); // Not one which is there.
   }
   check(made, "a directory for the test");
   if (!made) return 1;
   const bool have_test = copy(directory, L"test.exe", test);
   const bool have_compiler = copy(directory, L"tg-compiler-arm64.exe", compiler);
   check(have_test && have_compiler, "with a compiler");
   if (have_test && have_compiler) {
      run(test, L"answers", 13, "late, wrong and lost answers");
      run(test, L"idle", 2, "a game which ends without closing the compiler");
      run(test, L"busy", 2, "a game which ends while the compiler is busy for ever");
   }
   if (have_compiler)
      check(eventually([&] { return DeleteFileW(compiler); }), "the compiler can be removed");
   if (have_test) {
      run(test, L"missing", 1, "no compiler at all");
      check(eventually([&] { return DeleteFileW(test); }), "the test can be removed");
   }
   check(eventually([&] { return RemoveDirectoryW(directory); }), "with its directory");
   std::printf("%s\n", failures ? "FAILED" : "PASS late, wrong and lost answers of the compiler");
   return failures != 0;
}
