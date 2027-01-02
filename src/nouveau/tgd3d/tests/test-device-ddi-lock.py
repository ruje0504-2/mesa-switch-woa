#!/usr/bin/env python3
"""Check the production DeviceDdiMutex, which grants its most frequent thread a cheaper way in.

1. ddi_lock_model.cpp runs it on simulated threads and explores their
   interleavings under the C++ memory model.
2. Deliberately broken variants have to be found by the same search.
3. Real threads run it under ThreadSanitizer, and without it for longer. For
   FlushProcessWriteBuffers() this needs the membarrier() of Linux.
4. A thread that ended inside while the process exits must not make others wait
   for ever: like a critical section it left behind, the lock ends the process.
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

tests = Path(__file__).resolve().parent
header = (tests.parent / "tgd3d.h").read_text()
mutex = header[header.index("struct DeviceDdiMutex {"):header.index("struct FrameCounters {")]
device = (tests.parent / "tgd3d_device.cpp").read_text()
poll = device[device.index("static const auto process_exiting"):device.index("void mark_amortized_processing(")]
cxx = os.environ.get("CXX", "clang++")
LIMIT = 3600  # seconds, for what takes minutes on an idle machine


def replaced(text, old, new):
    assert text.count(old) == 1, f"{text.count(old)} times in DeviceDdiMutex: {old}"
    return text.replace(old, new)


# A grant after two entries, few slots: the interesting situations come early.
small = replaced(mutex, "FIRST_GRANT_ENTRIES = 64, LAST_GRANT_ENTRIES = 4096", "FIRST_GRANT_ENTRIES = 2, LAST_GRANT_ENTRIES = 2")
small = replaced(small, "Grant grants[32];", "Grant grants[3];")
simulated = small.replace("std::atomic<", "std_model::atomic<")

interrupt = "         FlushProcessWriteBuffers();\n"
withdraw = "         other->valid.store(false, std::memory_order_relaxed);\n"
wait = ("         for (unsigned polls = 0; other->inside.load(std::memory_order_relaxed) != OUTSIDE; ++polls)\n"
        "            ddi_lock_poll(polls);\n")
forget = "         current.store(&nobody, std::memory_order_relaxed);\n"
alone = "         std_model::fence();\n"
taking = withdraw + interrupt + wait + interrupt + forget

variants = {
    "the grant is read before the flag is raised": (
        "         own->inside.store(INSIDE, std::memory_order_relaxed);\n"
        "         std::atomic_signal_fence(std::memory_order_seq_cst); /* the compiler keeps the order */\n"
        "         if (__builtin_expect(own->valid.load(std::memory_order_relaxed), true))\n",
        "         const bool valid = own->valid.load(std::memory_order_relaxed);\n"
        "         own->inside.store(INSIDE, std::memory_order_relaxed);\n"
        "         if (valid)\n"),
    "nobody interrupts the thread which has the grant": (taking, withdraw + wait + interrupt + forget),
    "the interruption comes before the grant is withdrawn": (taking, interrupt + withdraw + wait + interrupt + forget),
    "the interruption comes after the flag was read": (taking, withdraw + wait + interrupt + interrupt + forget),
    "a barrier of the withdrawing thread alone": (taking, withdraw + alone + wait + interrupt + forget),
    "nobody interrupts it again when the flag has fallen": (taking, withdraw + interrupt + wait + forget),
    "the second interruption comes before the flag has fallen": (taking, withdraw + interrupt + interrupt + wait + forget),
    "the second time a barrier of the withdrawing thread alone": (taking, withdraw + interrupt + wait + alone + forget),
    "nobody waits for the flag": (taking, withdraw + interrupt + interrupt + forget),
    "the grant is not withdrawn": (taking, interrupt + wait + interrupt + forget),
    "the current grant is forgotten too early": (taking, withdraw + forget + interrupt + wait + interrupt),
    "nobody waits for a thread with more to do": (
        "other->inside.load(std::memory_order_relaxed) != OUTSIDE; ++polls)",
        "other->inside.load(std::memory_order_relaxed) == INSIDE; ++polls)"),
    "a withdrawn grant is used": (
        "if (__builtin_expect(own->valid.load(std::memory_order_relaxed), true))\n", "if (own->valid.load(std::memory_order_relaxed) || true)\n"),
    "a refused thread leaves its flag up": (
        "         own->inside.store(OUTSIDE, std::memory_order_relaxed);\n      }\n      return nullptr;", "      }\n      return nullptr;"),
    "a nested entry counts as a new one": ("         return &nested;\n", "         return own;\n"),
    "a nested entry waits for itself": (
        "          own->inside.load(std::memory_order_relaxed) != OUTSIDE)\n         return &nested;",
        "          own->inside.load(std::memory_order_relaxed) == INSIDE)\n         return &nested;"),
    "a nested entry with more to do counts as a new one": (
        "own->inside.load(std::memory_order_relaxed) == OUTSIDE, true)) {", "own->inside.load(std::memory_order_relaxed) != INSIDE, true)) {"),
    "a thread with more to do leaves without doing it": (
        "if (__builtin_expect(by->inside.load(std::memory_order_relaxed) != INSIDE, false))", "if (!by->thread.load(std::memory_order_relaxed))"),
    "more to do is not remembered": ("own->inside.store(INSIDE_FOR_MORE, std::memory_order_relaxed);", ";"),
    "a thread with more to do never leaves": (
        "      if (by != &bySection) {\n         lower_flag(by);\n", "      if (by != &bySection) {\n"),
    "grants while closing": ("|| closing)", ")"),
    "closing with a grant of its own thread": (
        "      enter_section();\n      closing = true;\n      return &bySection;", "      Grant *by = enter();\n      closing = true;\n      return by;"),
    "a turn leaves the grant with the other thread": ("      own->thread.store(NtCurrentTeb(), std::memory_order_relaxed);\n", ""),
    "a turn brings a grant which is not valid": ("         own->valid.store(true, std::memory_order_relaxed);\n", ""),
    "a turn brings a grant which nobody looks at": ("         current.store(own, std::memory_order_relaxed);\n", ""),
}
# ThreadSanitizer does not know what FlushProcessWriteBuffers() promises. For it
# the flag hands over the data, as it would have to without the second call.
sanitized = replaced(small, "other->inside.load(std::memory_order_relaxed) != OUTSIDE; ++polls)",
                     "other->inside.load(std::memory_order_acquire) != OUTSIDE; ++polls)")
sanitized = replaced(sanitized, "own->inside.store(OUTSIDE, std::memory_order_relaxed);\n   }",
                     "own->inside.store(OUTSIDE, std::memory_order_release);\n   }")

threads = r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>
#include <linux/membarrier.h>
#include <sys/syscall.h>
using CRITICAL_SECTION = std::recursive_mutex;
using CONDITION_VARIABLE = std::condition_variable_any;
using BOOLEAN = unsigned char;
#define NTAPI
static std::atomic<unsigned> polls{0};
static std::atomic<bool> exiting{false};
static thread_local unsigned sections = 0;
static void InitializeCriticalSection(CRITICAL_SECTION *) {}
static void DeleteCriticalSection(CRITICAL_SECTION *) {}
static void EnterCriticalSection(CRITICAL_SECTION *s) { s->lock(); ++sections; }
static void LeaveCriticalSection(CRITICAL_SECTION *s) { s->unlock(); }
static void SwitchToThread() { polls.fetch_add(1, std::memory_order_relaxed); std::this_thread::yield(); }
static void Sleep(unsigned ms) { polls.fetch_add(1, std::memory_order_relaxed); std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
static void *NtCurrentTeb() { static thread_local char teb; return &teb; }
static std::atomic<unsigned> interruptions{0};
static void FlushProcessWriteBuffers()
{
   static const bool ready = !syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0);
   interruptions.fetch_add(1, std::memory_order_relaxed);
   if (!ready || syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0))
      std::abort();
}
static void *GetModuleHandleW(const wchar_t *name) { assert(!std::wcscmp(name, L"ntdll.dll")); return &exiting; }
static BOOLEAN exit_query() { return exiting; }
static void *GetProcAddress(void *module, const char *name)
{
   assert(module == &exiting && !std::strcmp(name, "RtlDllShutdownInProgress"));
   return reinterpret_cast<void *>(exit_query);
}
static void *GetCurrentProcess() { return &polls; }
static void TerminateProcess(void *process, unsigned code)
{
   assert(process == &polls && code == 0xC000004Bu && polls >= 64);
   _exit(75);
}
''' + poll + "\n#ifdef SANITIZED\n" + sanitized + "\n#elif defined(SMALL)\n" + small + "\n#else\n" + mutex + "\n#endif\n" + r'''
/* A thread is ended inside, or comes out late. */
static void blocked(bool ended)
{
   DeviceDdiMutex lock;
   std::atomic<bool> in{false};
   std::thread owner([&] {
      for (unsigned i = 0; i < 200; ++i) lock.leave(lock.enter());
      auto *by = lock.enter();
      assert(by == lock.current && by != &lock.nobody && !lock.depth);
      in = true;
      if (ended) return;
      /* Until the other thread has asked often enough, however busy the machine is. */
      for (unsigned i = 0; i < 100000 && polls <= 64; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(3));
      lock.leave(by);
   });
   while (!in) std::this_thread::yield();
   if (ended) owner.join();
   exiting = ended;
   auto *by = lock.enter();
   assert(!ended && polls > 64 && lock.depth == 1 && by == &lock.bySection && lock.current == &lock.nobody);
   lock.leave(by);
   owner.join();
}

int main(int argc, char **)
{
   if (argc > 1) blocked(true);
   blocked(false);
   polls = sections = interruptions = 0;
   const unsigned rounds = ROUNDS;
   /* One thread alone: after the first grant it never takes the section again. */
   {
      DeviceDdiMutex lock;
      for (unsigned i = 0; i < 1000; ++i) {
         auto *by = lock.enter();
         assert(lock.held() && lock.outermost(by));
         auto *inner = lock.enter();
         assert(!lock.outermost(inner));
         lock.leave(inner);
         assert(lock.held() && lock.outermost(by));
         lock.leave(by);
         assert(!lock.held());
      }
      assert(sections == DeviceDdiMutex::FIRST_GRANT_ENTRIES * 2 && !lock.depth && !interruptions);
   }
   /* Uneven use by several threads, some of which come and go. */
   struct { DeviceDdiMutex lock; uint64_t value = 0; unsigned inside = 0; } w;
   std::atomic<uint64_t> expected{0};
   auto work = [&](unsigned id, unsigned count, unsigned pause) {
      uint32_t random = id * 2654435761u + 1;
      for (unsigned i = 0; i < count; ++i) {
         auto *by = w.lock.enter();
         assert(!w.inside); w.inside = 1; ++w.value;
         random = random * 1664525u + 1013904223u;
         if (random >> 30 == 0) {
            auto *inner = w.lock.enter();
            assert(w.lock.held() && !w.lock.outermost(inner));
            ++w.value;
            expected.fetch_add(1);
            if (random >> 28 == 0) w.lock.more_to_do();
            w.lock.leave(inner);
            assert(random >> 28 || !w.lock.leave_by_grant(by));
         }
         w.inside = 0;
         w.lock.leave(by);
         expected.fetch_add(1);
         if (pause && !(i % pause)) std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
   };
   std::vector<std::thread> all;
   all.emplace_back(work, 1, rounds, 0);
   all.emplace_back(work, 2, rounds / 50, 1);
   all.emplace_back(work, 3, rounds / 4, 97);
   all.emplace_back([&] { for (unsigned i = 0; i < 60; ++i) std::thread(work, 10 + i, rounds / 400, 0).join(); });
   for (auto &t : all) t.join();
   assert(w.value == expected && !w.lock.held());
   assert(interruptions);
   std::printf("%llu entries, %u interruptions, %u polls, %u entries for the next grant\n", (unsigned long long)w.value,
               interruptions.load(), polls.load(), w.lock.entriesForGrant);
}
'''


def build(directory, name, source, *flags):
    exe = directory / name
    subprocess.run([cxx, "-std=c++20", "-pthread", "-I" + str(directory), *flags, str(source), "-o", str(exe)], check=True)
    return exe


def model(directory, name, text):
    place = directory / name
    place.mkdir()
    (place / "device_ddi_mutex.inc").write_text(text)
    # Checked jumps, a default of some compilers, take another stack for an error.
    return build(place, "model", tests / "ddi_lock_model.cpp", "-O2", "-U_FORTIFY_SOURCE")


with tempfile.TemporaryDirectory(prefix="tgd3d-ddi-lock-") as temp:
    temp = Path(temp)
    subprocess.run([str(model(temp, "production", simulated))], check=True, timeout=LIMIT)
    for number, (what, (old, new)) in enumerate(variants.items()):
        exe = model(temp, f"variant{number}", replaced(simulated, old, new))
        run = subprocess.run([str(exe), "quiet"], capture_output=True, text=True, timeout=LIMIT)
        found = run.returncode == 1 and run.stdout.strip()
        print(f"defect: {what}: {run.stdout.strip() if found else 'NOT FOUND'}")
        if not found:
            sys.exit(1)
    (temp / "threads.cpp").write_text(threads)
    for name, flags, rounds in (("race", ["-fsanitize=thread", "-O1", "-g", "-DSANITIZED"], 40000), ("grants", ["-O2", "-DSMALL"], 4000000),
                                ("shipped", ["-O2"], 4000000)):
        exe = build(temp, name, temp / "threads.cpp", f"-DROUNDS={rounds}u", *flags)
        print(name, end=": ", flush=True)
        subprocess.run([str(exe)], check=True, timeout=LIMIT)
        assert subprocess.run([str(exe), "exit"], timeout=LIMIT).returncode == 75, "the process has to end"
print("PASS the device lock excludes, hands over data, nests, closes and makes progress; every broken variant was found")
