/* SPDX-License-Identifier: MIT
 *
 * Explores the interleavings of the production DeviceDdiMutex; see
 * test-device-ddi-lock.py, which extracts it into device_ddi_mutex.inc with a
 * grant after two entries instead of 64.
 *
 * The lock runs unchanged on simulated threads. Every atomic operation, every
 * operation of the critical section and every access to the protected data is
 * a point where another thread may continue. Atomic variables follow the C++
 * memory model as far as stores become visible in program order per variable:
 * each keeps its history, a relaxed or acquire load may return any value which
 * is not older than what the thread has seen or was told by synchronization,
 * and sequentially consistent operations also see all earlier ones of that
 * kind. A thread runs its operations in the order of the program: a store which
 * others see late is one of which they load the old value. The search is
 * exhaustive up to a number of preemptions and of loads which return an old
 * value.
 */
/* The macOS SDK exposes ucontext only when X/Open is requested. */
#if defined(__APPLE__) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <csetjmp>
#include <functional>
#include <memory>
#include <string>
#include <ucontext.h>
#include <vector>

namespace model {
constexpr unsigned THREADS = 3, LOCATIONS = 24;
using Clock = std::array<uint32_t, THREADS>;
using View = std::array<uint32_t, LOCATIONS>;

/* What synchronization hands over: happens-before for plain data, and the
 * oldest value of each atomic variable which may still be read. */
struct Knowledge {
   Clock clock{};
   View view{};
   void join(const Knowledge &other)
   {
      for (unsigned i = 0; i < THREADS; i++) clock[i] = std::max(clock[i], other.clock[i]);
      for (unsigned i = 0; i < LOCATIONS; i++) view[i] = std::max(view[i], other.view[i]);
   }
};
struct Message { uint64_t value; bool release; Knowledge knowledge; };
struct Location { std::vector<Message> history; uint32_t lastSequential = 0; };

struct Section {
   int owner = -1;
   unsigned recursion = 0;
   Knowledge knowledge;
};
struct Condition { unsigned wakes = 0; };

struct Thread {
   std::function<void()> body;
   ucontext_t context;
   jmp_buf jump;
   std::unique_ptr<char[]> stack{new char[65536]};
   bool started = false, finished = false;
   std::function<bool()> runnable; /* empty: always */
   Knowledge knowledge;
};

struct Choice { unsigned picked, count; };

struct Explorer {
   unsigned maxPreemptions = 3, maxStale = 2;
   uint64_t executions = 0, steps = 0;
   std::vector<Choice> choices;
   size_t position = 0;
   unsigned preemptions = 0, stale = 0, executionSteps = 0;

   Thread threads[THREADS];
   unsigned count = 0;
   int running = -1;
   std::vector<Location> locations;
   uint64_t stores = 0; /* of all threads, for those which wait for a change */
   std::string failure;
   ucontext_t mainContext;
   jmp_buf mainJump;

   unsigned choose(unsigned options)
   {
      if (options <= 1) return 0;
      if (position == choices.size()) choices.push_back({0, options});
      return choices[position++].picked;
   }
   void fail(const std::string &what)
   {
      if (failure.empty()) failure = what;
      _longjmp(mainJump, 1); /* abandons all threads of this execution */
   }

   /* Continues with this or another thread. */
   void schedule(bool voluntary)
   {
      Thread *self = running >= 0 ? &threads[running] : nullptr;
      const bool canStay = self && !self->finished && (!self->runnable || self->runnable());
      unsigned options[THREADS], n = 0;
      if (canStay && !voluntary) options[n++] = running;
      if (!canStay || voluntary || preemptions < maxPreemptions)
         for (unsigned i = 0; i < count; i++)
            if ((int(i) != running || (canStay && voluntary)) && !threads[i].finished &&
                (!threads[i].runnable || threads[i].runnable()))
               options[n++] = i;
      if (!n) {
         for (unsigned i = 0; i < count; i++)
            if (!threads[i].finished) fail("deadlock");
         _longjmp(mainJump, 1);
      }
      const unsigned next = options[choose(n)];
      if (canStay && !voluntary && int(next) != running) preemptions++;
      threads[next].runnable = nullptr;
      if (int(next) == running) return;
      running = next;
      if (self && !self->finished && _setjmp(self->jump)) return;
      Thread &to = threads[next];
      if (to.started) _longjmp(to.jump, 1);
      to.started = true;
      setcontext(&to.context);
   }
   void point()
   {
      steps++;
      if (++executionSteps > 3000) fail("no progress");
      schedule(false);
   }
   /* Waits until the condition may hold; costs no preemption. */
   void block(std::function<bool()> runnable)
   {
      threads[running].runnable = std::move(runnable);
      schedule(true);
   }
   Knowledge &knowledge() { return threads[running].knowledge; }
   void tick() { knowledge().clock[running]++; }

   static void entry(unsigned high, unsigned low);
   bool execute(const std::function<void(Explorer &)> &setup);
   bool explore(const std::function<void(Explorer &)> &setup)
   {
      choices.clear();
      executions = 0;
      for (;;) {
         if (!execute(setup)) return false;
         executions++;
         while (!choices.empty() && choices.back().picked + 1 == choices.back().count) choices.pop_back();
         if (choices.empty()) return true;
         choices.back().picked++;
      }
   }
};
static Explorer *explorer;

void Explorer::entry(unsigned high, unsigned low)
{
   auto *thread = reinterpret_cast<Thread *>((uint64_t(high) << 32) | low);
   thread->body();
   thread->finished = true;
   explorer->schedule(true);
   std::abort();
}

bool Explorer::execute(const std::function<void(Explorer &)> &setup)
{
   position = 0;
   preemptions = stale = executionSteps = 0;
   stores = 0;
   failure.clear();
   locations.clear();
   for (auto &thread : threads) {
      thread.started = thread.finished = false;
      thread.runnable = nullptr;
      thread.knowledge = {};
      thread.body = nullptr;
   }
   count = 0;
   running = -1;
   explorer = this;
   setup(*this);
   for (unsigned i = 0; i < count; i++) {
      Thread &thread = threads[i];
      getcontext(&thread.context);
      thread.context.uc_stack.ss_sp = thread.stack.get();
      thread.context.uc_stack.ss_size = 65536;
      thread.context.uc_link = nullptr;
      const uint64_t address = reinterpret_cast<uintptr_t>(&thread);
      makecontext(&thread.context, reinterpret_cast<void (*)()>(entry), 2, unsigned(address >> 32), unsigned(address));
      thread.knowledge.clock[i] = 1;
   }
   if (!_setjmp(mainJump)) schedule(true);
   return failure.empty();
}

template<typename T> class atomic {
public:
   atomic(T value) : location(unsigned(explorer->locations.size()))
   {
      if (location >= LOCATIONS) std::abort();
      explorer->locations.push_back({{{to_word(value), false, {}}}, 0});
   }
   atomic() : atomic(T{}) {}
   T load(std::memory_order order) const
   {
      explorer->point();
      Location &at = explorer->locations[location];
      Knowledge &known = explorer->knowledge();
      uint32_t oldest = known.view[location];
      if (order == std::memory_order_seq_cst) oldest = std::max(oldest, at.lastSequential);
      const uint32_t newest = uint32_t(at.history.size()) - 1;
      uint32_t index = newest;
      if (oldest < newest && explorer->stale < explorer->maxStale) {
         index = newest - explorer->choose(newest - oldest + 1);
         if (index != newest) explorer->stale++;
      }
      known.view[location] = index;
      const Message &message = at.history[index];
      if (message.release && order != std::memory_order_relaxed) known.join(message.knowledge);
      return from_word(message.value);
   }
   void store(T value, std::memory_order order)
   {
      explorer->point();
      Location &at = explorer->locations[location];
      Knowledge &known = explorer->knowledge();
      explorer->tick();
      known.view[location] = uint32_t(at.history.size());
      const bool release = order != std::memory_order_relaxed;
      at.history.push_back({to_word(value), release, release ? known : Knowledge{}});
      if (order == std::memory_order_seq_cst) at.lastSequential = uint32_t(at.history.size()) - 1;
      explorer->stores++;
   }
private:
   static uint64_t to_word(T value) { uint64_t word = 0; __builtin_memcpy(&word, &value, sizeof(value)); return word; }
   static T from_word(uint64_t word) { T value; __builtin_memcpy(&value, &word, sizeof(value)); return value; }
   unsigned location;
};

/* Plain data: two accesses need an order, and it stays what one thread left. */
struct Data {
   int writer = -1;
   uint32_t written = 0;
   unsigned value = 0;
   void change()
   {
      Knowledge &known = explorer->knowledge();
      if (writer >= 0 && writer != explorer->running && known.clock[writer] < written)
         explorer->fail("data race");
      const unsigned before = value;
      explorer->tick();
      writer = explorer->running;
      written = known.clock[writer];
      explorer->point();
      if (value != before || writer != explorer->running) explorer->fail("two threads inside");
      value = before + 1;
   }
};
}

/* The Windows interfaces of the lock. */
using CRITICAL_SECTION = model::Section;
using CONDITION_VARIABLE = model::Condition;
static void InitializeCriticalSection(CRITICAL_SECTION *) {}
static void DeleteCriticalSection(CRITICAL_SECTION *) {}
static void EnterCriticalSection(CRITICAL_SECTION *s)
{
   auto &e = *model::explorer;
   e.point();
   while (s->owner >= 0 && s->owner != e.running) e.block([s] { return s->owner < 0; });
   s->owner = e.running;
   s->recursion++;
   e.knowledge().join(s->knowledge);
}
static void LeaveCriticalSection(CRITICAL_SECTION *s)
{
   auto &e = *model::explorer;
   e.point();
   if (s->owner != e.running || !s->recursion) e.fail("the section is left by a thread which does not hold it");
   if (--s->recursion) return;
   e.tick();
   s->knowledge = e.knowledge();
   s->owner = -1;
}
static void SleepConditionVariableCS(CONDITION_VARIABLE *v, CRITICAL_SECTION *s, unsigned)
{
   auto &e = *model::explorer;
   if (s->owner != e.running || s->recursion != 1) e.fail("waiting without the section");
   const unsigned seen = v->wakes;
   e.tick();
   s->knowledge = e.knowledge();
   s->recursion = 0;
   s->owner = -1;
   e.block([v, seen] { return v->wakes != seen; });
   EnterCriticalSection(s);
}
static void WakeAllConditionVariable(CONDITION_VARIABLE *v)
{
   model::explorer->point();
   v->wakes++;
}
static void *NtCurrentTeb() { return &model::explorer->threads[model::explorer->running]; }
/* Interrupts one processor after the other. A thread sees from then on what the
 * caller had stored before, and the caller sees in the end what that thread had
 * stored until then; both also for plain data. Nothing more is promised about a
 * third one. */
static void FlushProcessWriteBuffers()
{
   auto &e = *model::explorer;
   e.point();
   const model::Knowledge before = e.knowledge();
   model::Knowledge after = before;
   e.tick();
   for (unsigned i = 0; i < e.count; i++) {
      if (int(i) == e.running) continue;
      e.point();
      e.threads[i].knowledge.join(before);
      after.join(e.threads[i].knowledge);
   }
   e.knowledge().join(after);
}
/* A polling thread sees what others stored eventually. Once it knows all of it,
 * nothing changes for it before the next store. */
static void ddi_lock_poll(unsigned)
{
   auto &e = *model::explorer;
   bool late = false;
   for (unsigned i = 0; i < e.locations.size(); i++) {
      const uint32_t newest = uint32_t(e.locations[i].history.size()) - 1;
      late |= e.knowledge().view[i] < newest;
      e.knowledge().view[i] = newest;
   }
   if (late) return;
   const uint64_t seen = e.stores;
   e.block([&e, seen] { return e.stores != seen; });
}
constexpr unsigned INFINITE = ~0u;

namespace std_model {
using model::atomic;
/* Orders what this thread does, which it does in the model anyway. */
[[maybe_unused]] static void fence() { model::explorer->point(); }
}
#include "device_ddi_mutex.inc"

using model::Explorer;

struct World {
   DeviceDdiMutex lock;
   CONDITION_VARIABLE cv;
   model::Data data;
   model::atomic<unsigned> turn{0};
   bool busy = false, closed = false;

   /* `more`: something comes up inside which has to be done on the way out. */
   void round(unsigned nested, bool more = false)
   {
      auto *by = lock.enter();
      check(lock.held() && lock.outermost(by));
      data.change();
      for (unsigned i = 0; i < nested; i++) {
         auto *inner = lock.enter();
         check(lock.held() && !lock.outermost(inner));
         data.change();
         if (more) lock.more_to_do();
         lock.leave(inner);
         check(lock.held() && lock.outermost(by));
      }
      if (more) {
         lock.more_to_do();
         data.change();
         check(!lock.leave_by_grant(by), "nobody does the rest");
         data.change();
         lock.leave_slow(by);
      } else {
         lock.leave(by);
      }
   }
   static void check(bool ok, const char *what = "wrong depth") { if (!ok) model::explorer->fail(what); }
};
static std::unique_ptr<World> world;

static void thread(Explorer &e, std::function<void()> body) { e.threads[e.count++].body = std::move(body); }

/* release_device() waits for a callback which amortized_finish() ends. */
static void close_during_callback(Explorer &e, unsigned callerRounds, unsigned closerRounds)
{
   thread(e, [=] {
      for (unsigned i = 0; i < callerRounds; i++) world->round(0);
      auto *by = world->lock.enter();
      if (world->closed) { world->lock.leave(by); return; }
      world->busy = true;
      world->lock.more_to_do();
      World::check(!world->lock.leave_by_grant(by), "nobody does the rest");
      world->lock.leave_slow(by);
      model::explorer->point(); /* the callback */
      world->round(0);
      by = world->lock.enter();
      world->data.change();
      world->busy = false;
      WakeAllConditionVariable(&world->cv);
      world->lock.leave(by);
      world->round(0);
   });
   thread(e, [=] {
      for (unsigned i = 0; i < closerRounds; i++) world->round(0);
      auto *by = world->lock.enter_to_close();
      while (world->busy) {
         --world->lock.depth;
         SleepConditionVariableCS(&world->cv, &world->lock.section, INFINITE);
         ++world->lock.depth;
      }
      world->data.change();
      world->closed = true;
      World::check(world->lock.depth == 1 && world->lock.outermost(by));
      world->lock.leave(by);
   });
}

/* Something else decides who may use the lock, as in legacy9::QueuedDevice.
 * Whoever has the turn takes the grant along and never needs the section, nor
 * does it have to interrupt anybody. */
static void take_turns(Explorer &e, unsigned turns, unsigned before)
{
   for (unsigned t = 0; t < 2; t++) thread(e, [=] {
      for (unsigned i = t; i < turns; i += 2) {
         while (world->turn.load(std::memory_order_acquire) != i) ddi_lock_poll(0);
         if (!i) for (unsigned k = 0; k < before; k++) world->round(0);
         world->lock.grant_to_this_thread();
         auto *by = world->lock.enter();
         World::check(by != &world->lock.bySection, "the turn is not enough");
         World::check(world->lock.held() && world->lock.outermost(by));
         world->data.change();
         world->lock.leave(by);
         world->round(1);
         world->turn.store(i + 1, std::memory_order_release);
      }
   });
}

struct Scenario { const char *name; unsigned preemptions, stale; void (*setup)(Explorer &); };
static const Scenario scenarios[] = {
   {"a second thread at any time", 3, 2, [](Explorer &e) {
      thread(e, [] { for (unsigned i = 0; i < 6; i++) world->round(i == 3); });
      thread(e, [] { world->round(0); });
   }},
   {"a second thread while there is more to do", 3, 1, [](Explorer &e) {
      thread(e, [] { for (unsigned i = 0; i < 4; i++) world->round(i == 3 ? 2 : 0, i == 3); });
      thread(e, [] { world->round(0); });
   }},
   {"two threads taking turns", 3, 1, [](Explorer &e) {
      for (unsigned t = 0; t < 2; t++) thread(e, [] { for (unsigned i = 0; i < 5; i++) world->round(0); });
   }},
   {"nested entries and grants going back and forth", 2, 2, [](Explorer &e) {
      for (unsigned t = 0; t < 2; t++) thread(e, [t] { for (unsigned i = 0; i < 6; i++) world->round((i + t) & 1); });
   }},
   {"three threads", 2, 1, [](Explorer &e) {
      thread(e, [] { for (unsigned i = 0; i < 4; i++) world->round(0); });
      thread(e, [] { for (unsigned i = 0; i < 3; i++) world->round(0); });
      thread(e, [] { world->round(1); });
   }},
   {"closing while a callback runs", 3, 2, [](Explorer &e) { close_during_callback(e, 3, 0); }},
   {"closing by the thread which has the grant", 3, 1, [](Explorer &e) { close_during_callback(e, 0, 3); }},
   {"a turn which brings the grant", 3, 2, [](Explorer &e) { take_turns(e, 5, 0); }},
   {"a turn which brings a grant that somebody has got", 3, 2, [](Explorer &e) { take_turns(e, 5, 3); }},
};

int main(int argc, char **argv)
{
   const bool quiet = argc > 1; /* a variant which has to fail */
   for (const Scenario &s : scenarios) {
      Explorer e;
      e.maxPreemptions = s.preemptions;
      e.maxStale = s.stale;
      const bool ok = e.explore([&](Explorer &x) { world.reset(new World); s.setup(x); });
      if (!ok) {
         std::printf("%s: %s after %llu executions (%u preemptions, %u old values)\n", s.name, e.failure.c_str(),
                     (unsigned long long)e.executions, e.preemptions, e.stale);
         return 1;
      }
      if (!quiet)
         std::printf("%s: %llu executions, %llu steps\n", s.name, (unsigned long long)e.executions,
                     (unsigned long long)e.steps);
   }
   return 0;
}
