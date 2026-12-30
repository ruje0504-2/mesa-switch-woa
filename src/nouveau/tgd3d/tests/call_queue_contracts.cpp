/* SPDX-License-Identifier: MIT
 *
 * CallQueue by itself: every call is made once, in order and with its
 * arguments, and never by two threads at a time, whoever makes it and however
 * far the worker is behind. No check depends on how the threads are scheduled:
 * where a worker has to be at a certain place, the call it makes waits there. */
#include "call_queue_test.h"

#include <algorithm>
#include <climits>
#include <cstring>
#include <functional>
#include <mutex>
#include <vector>

#ifdef __linux__
namespace host {
extern bool refuse_memory;
extern std::atomic<int> driver_threads, thread_handles, module_references, thread_budget;
}
#endif

using namespace tgd3d;

namespace {

std::atomic<uint64_t> checks;
#define CHECK(x) do { checks.fetch_add(1, std::memory_order_relaxed); if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

struct Random {
   uint32_t seed;
   uint32_t operator()(uint32_t limit)
   {
      seed = seed * 1664525u + 1013904223u;
      return uint32_t(uint64_t(seed) * limit >> 32);
   }
};

template<typename Ready> void wait_until(Ready &&ready) { CallQueueTest::wait_until(ready); }

/* A driver which only looks at who calls it and with what. */
struct Owner {
   CallQueue calls{this, {announce, enter, last}};
   // All of this belongs to the thread which has the turn.
   bool announced = false;
   void *turn = nullptr;
   uint32_t made = 0, byWorker = 0;
   uint32_t innerMade = 0; // From the inside of others.
   std::vector<uint32_t> stamps = std::vector<uint32_t>(1u << 16);
   std::function<void()> special[4]; // What some calls do, set before there is one.
   std::atomic<bool> inside{false};
   // And this to the application's threads.
   uint32_t recorded = 0;
   uint32_t visits = 0; // Whenever a call came before another one, or an announcement, had returned.
   HRESULT answer = S_OK;
   bool telling = false;
   std::function<void()> beginning, returning; // What the runtime does when it hears of the worker.
   std::vector<BYTE> direct;

   std::atomic<uint32_t> ends{0};

   Owner()
   {
      special[2] = [this] { if (calls.on_worker()) wait_until([this] { return CallQueueTest::wanted(calls); }); };
   }
   ~Owner()
   {
      finish();
      calls.close();
      wait_until([this] { return ends.load() != 0; });
      CHECK(ends.load() == 1 && !announced);
      const auto &counters = calls.counters();
      CHECK(counters.made <= counters.written && counters.sleeps <= counters.waits && counters.waits <= counters.offers);
   }

   static HRESULT announce(void *context, bool worker)
   {
      auto &o = *static_cast<Owner *>(context);
      CHECK(!o.calls.on_worker() && !o.inside.load() && !o.telling && o.announced != worker);
      o.telling = true;
      o.announced = false;
      if (const auto &other = worker ? o.beginning : o.returning) other();
      o.telling = false;
      if (worker && FAILED(o.answer)) return o.answer;
      o.announced = worker;
      return S_OK;
   }
   static void enter(void *context) { static_cast<Owner *>(context)->turn = NtCurrentTeb(); }
   static void last(void *context) { static_cast<Owner *>(context)->ends.fetch_add(1); }

   struct Arguments { uint32_t serial, special, bytes; };
   static BYTE pattern(uint32_t serial, uint32_t i) { return BYTE(serial * 31 + i * 7 + (i >> 8)); }
   static void call(void *context, void *arguments)
   {
      auto &o = *static_cast<Owner *>(context);
      CHECK(!o.inside.exchange(true));
      CHECK(o.turn == NtCurrentTeb() && o.calls.on_worker() == o.announced);
      CHECK(reinterpret_cast<uintptr_t>(arguments) % (2 * sizeof(void *)) == 0);
      Arguments args;
      std::memcpy(&args, arguments, sizeof(args));
      CHECK(args.serial == o.made);
      const BYTE *data = static_cast<const BYTE *>(arguments) + sizeof(args);
      uint32_t wrong = 0;
      for (uint32_t i = 0; i < args.bytes; ++i) wrong += data[i] != pattern(args.serial, i);
      CHECK(!wrong);
      o.stamps[args.serial % o.stamps.size()] = args.serial + 1;
      ++o.made;
      o.byWorker += o.announced;
      if (args.special) o.special[args.special]();
      CHECK(o.inside.exchange(false));
   }
   static void fill(void *at, uint32_t serial, uint32_t special, uint32_t bytes)
   {
      const Arguments args{serial, special, bytes};
      std::memcpy(at, &args, sizeof(args));
      for (uint32_t i = 0; i < bytes; ++i) static_cast<BYTE *>(at)[sizeof(args) + i] = pattern(serial, i);
   }

   // As every function of a driver's table does it. Whoever asks for room hears
   // of all visits.
   bool record(uint32_t bytes, uint32_t what = 0)
   {
      const uint32_t before = visits;
      void *const at = calls.record(call, uint32_t(sizeof(Arguments)) + bytes);
      CHECK(!at || visits == before);
      if (at) fill(at, recorded++, what, bytes);
      return at;
   }
   void finish()
   {
      calls.finish();
      enter(this);
      CHECK(made == recorded && calls.idle() && !announced);
   }
   // False if it was made at once, and without what it would do.
   bool make(uint32_t bytes, uint32_t what = 0)
   {
      if (record(bytes, what)) return true;
      finish();
      direct.resize(sizeof(Arguments) + bytes + 16);
      void *at = reinterpret_cast<void *>((reinterpret_cast<uintptr_t>(direct.data()) + 15) & ~uintptr_t(15));
      fill(at, recorded++, 0, bytes);
      call(this, at);
      return false;
   }

   static void inner_call(void *context, void *arguments)
   {
      auto &o = *static_cast<Owner *>(context);
      uint32_t serial;
      std::memcpy(&serial, arguments, sizeof(serial));
      CHECK(o.inside.load() && o.turn == NtCurrentTeb() && serial == o.innerMade);
      ++o.innerMade;
   }
   // From the inside of a call: whatever becomes of it, it is made by now, and
   // once.
   void make_inside(uint32_t bytes)
   {
      uint32_t serial = innerMade;
      if (calls.on_worker()) {
         inner_call(this, &serial);
         return;
      }
      ++visits;
      const uint32_t before = made;
      if (void *const at = calls.record(inner_call, bytes)) {
         std::memcpy(at, &serial, sizeof(serial));
      } else {
         calls.finish();
         inner_call(this, &serial);
      }
      CHECK(innerMade == serial + 1 && made == before);
   }
   // Out of an announcement. All which were written down come before it.
   void make_between(uint32_t bytes)
   {
      ++visits;
      CHECK(telling && !announced);
      CHECK(!make(bytes));
   }
   // A call at which the worker stays until the application wants the turn: it
   // makes none of those behind it.
   void hold()
   {
      CHECK(record(0, 2));
      CHECK(calls.push());
      wait_until([this] { return inside.load(); });
   }
   // That the worker has come so far, without asking for the turn.
   void wait_for_worker()
   {
      CHECK(calls.push());
      const auto here = calls.here();
      wait_until([&] { return calls.made(here); });
      CHECK(calls.idle());
   }
   // Calls of up to so many bytes, and the worker is never far behind.
   void keep_up(Random &random, uint32_t calls, uint32_t most)
   {
      for (uint32_t i = 0; i < calls; ++i) {
         CHECK(record(random(most)));
         if (i % 50 == 49) wait_for_worker();
      }
      wait_for_worker();
   }
};

struct Sizes { uint32_t batch, wake, spin, restart; };
constexpr Sizes sizes[] = {
   {512, 4096, 30, 1u << 30}, {1, 1, 0, 1u << 30}, {64, 256, 30, 20000}, {1, 4096, 300, 3000}, {4096, 1, 0, 300000}, {512, 512, 5, 1},
};
void apply(CallQueue &calls, const Sizes &size)
{
   calls.batchBytes = size.batch;
   calls.wakeBytes = size.wake;
   calls.spinMicroseconds = size.spin;
   calls.restartBytes = size.restart;
}

// Whatever an application does, and one or two threads of it which take turns.
void random_calls()
{
   uint64_t written = 0, late = 0;
   uint32_t offers = 0, refused = 0, interrupted = 0;
   for (uint32_t seed = 1; seed <= 48; ++seed) {
      Owner o;
      apply(o.calls, sizes[seed % std::size(sizes)]);
      struct Place { uint64_t at; uint32_t before; };
      std::vector<Place> places;
      Random random{seed * 7919};
      std::mutex turn;
      o.special[1] = [] { std::this_thread::sleep_for(std::chrono::microseconds(300)); };
      o.special[3] = [&, at = 0u]() mutable { for (uint32_t i = ++at % 3; i < 3; ++i) o.make_inside(4 + at * 37 % 1000); };
      if (seed % 3 == 0) o.beginning = o.returning = [&, at = 0u]() mutable { for (uint32_t i = ++at % 3; i; --i) o.make_between(at * 53 % 1000); };
      const auto some = [&](uint32_t steps) {
         const std::lock_guard<std::mutex> lock(turn);
         for (; steps; --steps) {
            const uint32_t what = random(1000);
            if (what < 940) {
               const uint32_t kind = random(1000);
               const uint32_t bytes = kind < 900 ? random(120) : kind < 990 ? random(4096) : kind < 999 ? random(CallQueue::MOST_ARGUMENTS) :
                                      CallQueue::MOST_ARGUMENTS + random(100);
               const uint32_t before = o.recorded, visits = o.visits;
               if (!o.record(bytes)) {
                  ++(o.visits != visits ? interrupted : refused);
                  CHECK(o.visits != visits || bytes + sizeof(Owner::Arguments) > CallQueue::MOST_ARGUMENTS);
                  o.make(bytes);
               }
               CHECK(o.visits != visits || o.recorded == before + 1);
            } else if (what < 960) {
               o.finish();
            } else if (what < 970) {
               CHECK(o.calls.push());
            } else if (what < 985) {
               places.push_back({o.calls.here(), o.recorded});
            } else if (what < 990 && places.size()) {
               // Without the turn: what the last of those calls has left is
               // there if it is said to be made.
               const Place &place = places[random(uint32_t(places.size()))];
               if (place.before && o.recorded - place.before < o.stamps.size() / 2 && o.calls.made(place.at))
                  CHECK(o.stamps[(place.before - 1) % o.stamps.size()] == place.before);
               const bool all = o.calls.idle();
               CHECK(!all || o.calls.made(place.at));
            } else if (what < 991) {
               o.make(0, 1);
            } else if (what < 992) {
               std::this_thread::yield();
            } else if (what < 995) {
               o.make(random(100), 3);
            }
         }
      };
      if (seed % 4) {
         some(20000);
      } else {
         std::thread threads[2];
         for (auto &thread : threads) thread = std::thread([&] { for (uint32_t i = 0; i < 400; ++i) some(25); });
         for (auto &thread : threads) thread.join();
      }
      o.finish();
      written += o.calls.counters().written;
      late += o.calls.counters().made;
      offers += o.calls.counters().offers;
   }
   CHECK(written > 20u * CallQueue::RING_BYTES && offers > 1000 && refused && interrupted > 100);
   std::printf("call queue: %llu KB of calls, %llu KB of them made by the thread which wrote them, the worker had the turn %u times\n",
      (unsigned long long)(written / 1024), (unsigned long long)(late / 1024), offers);
}

// The ring runs full while the worker is busy with one call.
void held_worker()
{
   for (const Sizes &size : sizes) {
      Owner o;
      apply(o.calls, size);
      o.make(10);
      o.wait_for_worker();
      CHECK(o.byWorker == 1);
      o.hold();
      const auto held = o.calls.here();
      // Three times as much as fits into it.
      uint32_t bytes = 0;
      Random random{size.batch};
      for (uint32_t i = 0; bytes < 3 * CallQueue::RING_BYTES; ++i) {
         const uint32_t next = i % 8 ? random(3000) : random(60000);
         CHECK(o.record(next));
         bytes += next;
         if (bytes < CallQueue::RING_BYTES / 2 && size.restart > bytes + CallQueue::RING_BYTES) CHECK(!o.calls.made(held));
      }
      o.finish();
      // And of small ones, some of which come right up to the end of the ring
      // or, from its beginning, to what is still to be made.
      for (uint32_t round = 0; round < 3; ++round) {
         o.keep_up(random, 1000 + random(9000), 100);
         o.hold();
         for (uint32_t end = o.recorded + 14000 + random(9000); o.recorded < end; ) CHECK(o.record(random(100)));
         o.finish();
      }
      // Held once more, with little behind it: that is for this thread.
      const uint32_t worker = o.byWorker, recorded = o.recorded;
      apply(o.calls, sizes[0]);
      o.hold();
      for (uint32_t i = 0; i < 20; ++i) CHECK(o.record(i));
      o.finish();
      CHECK(o.byWorker == worker + 1 && o.made == recorded + 21);
   }
}

// Round and round in one ring.
void keeping_up()
{
   Random random{1};
   for (const uint32_t most : {1u, 30u, 100u, 3000u}) {
      Owner o;
      const auto here = o.calls.here();
      o.keep_up(random, 5 * CallQueue::RING_BYTES / (20 + most / 2), most); // No call takes less than 20 bytes and its own.
      CHECK(o.calls.here() >> 32 == here >> 32 && uint32_t(o.calls.here()) > 4 * CallQueue::RING_BYTES);
      CHECK(o.byWorker == o.recorded);
   }
}

// The worker is busy just before the end of the ring, which is full up to
// there: a call that fits neither before that place nor behind it must not go
// to the beginning, where others are waiting.
void full_to_the_end()
{
   constexpr uint32_t unit = 2 * sizeof(void *), head = unit + sizeof(Owner::Arguments), least = (head + unit - 1) / unit * unit;
   for (uint32_t behind = least; behind <= least + 4 * unit; behind += unit) // From that place on,
      for (uint32_t before = 0; before <= 3 * unit; before += unit) {        // and free before it.
         Owner o;
         const auto up_to = [&](uint32_t end) {
            for (uint32_t left; (left = end - uint32_t(o.calls.here())) != 0; ) CHECK(o.record((left > 40000 ? 20000 / unit * unit : left) - head));
         };
         up_to(CallQueue::RING_BYTES - behind);
         o.wait_for_worker();
         o.hold();
         up_to(2 * CallQueue::RING_BYTES - behind - before);
         CHECK(!CallQueueTest::wanted(o.calls) && o.inside.load());
         CHECK(o.record(behind + before));
         o.finish();
         CHECK(o.byWorker > 40 && o.byWorker < o.made);
      }
}

void largest_calls()
{
   Owner o;
   constexpr uint32_t head = sizeof(Owner::Arguments), most = CallQueue::MOST_ARGUMENTS - head;
   for (uint32_t i = 0; i < 40; ++i) {
      CHECK(o.record(most) && o.record(0) && o.record(most - 1 - i));
      if (i == 20) o.wait_for_worker();
      for (const uint32_t bytes : {most + 1, most + 17, CallQueue::RING_BYTES - head, UINT32_MAX - head, UINT32_MAX - 15 - head, UINT32_MAX - 31 - head})
         CHECK(!o.calls.record(Owner::call, bytes + head) && !o.calls.record_quickly(Owner::call, bytes + head));
   }
   o.finish();
   CHECK(o.made == 120);
}

// Calls from the inside of others which this thread makes, because it is asked
// to finish or because it needs room for a further one. There may be room for
// them or none, and so many before them that the worker would get the turn.
void calls_inside()
{
   for (const Sizes &size : sizes) {
      for (const uint32_t bytes : {4u, 200u, 5000u, uint32_t(CallQueue::MOST_ARGUMENTS)}) {
         Owner o;
         apply(o.calls, size);
         o.special[1] = [&] {
            CHECK(o.calls.on_worker() || !o.calls.push());
            o.make_inside(bytes);
            o.make_inside(4);
         };
         uint32_t written = 0;
         for (uint32_t round = 1; round <= 10; ++round) {
            if (round % 2) o.hold();
            for (uint32_t i = 0; i < 5; ++i) written += o.make(i * round, 1);
            o.finish();
            CHECK(written >= round && o.innerMade == 2 * written);
         }
         for (uint32_t round = 0; round < 3; ++round) {
            o.hold();
            const uint32_t visits = o.visits;
            for (uint32_t i = 0; o.record(20000, i % 3 == 1); ++i) {
               CHECK(i < CallQueue::RING_BYTES / 20000);
               written += i % 3 == 1;
            }
            // Nothing waits, and the next one has its place again.
            CHECK(o.visits != visits && o.calls.idle() && o.calls.open() && o.innerMade == 2 * written);
            CHECK(o.record(20000));
            o.finish();
         }
      }
      // One of them says that there shall be no more of it.
      for (const bool give_up : {false, true}) {
         Owner o;
         apply(o.calls, size);
         o.special[1] = [&] {
            CHECK(!o.calls.on_worker());
            if (give_up) o.calls.give_up();
            else o.calls.open(false);
         };
         o.hold();
         CHECK(o.record(0, 1));
         for (uint32_t i = 0; o.record(20000); ++i) CHECK(i < CallQueue::RING_BYTES / 20000);
         CHECK(!o.calls.open() && !CallQueueTest::room(o.calls) && o.calls.idle());
         for (uint32_t i = 0; i < 20; ++i) CHECK(!o.make(i));
         CHECK(o.byWorker == 1 && o.calls.counters().offers == 1);
      }
   }
}

// The runtime comes back with other calls when it hears that the worker begins
// or that it is through.
void calls_out_of_announcements()
{
   for (const Sizes &size : sizes) {
      for (const uint32_t bytes : {0u, 200u, 5000u, uint32_t(CallQueue::MOST_ARGUMENTS - sizeof(Owner::Arguments))}) {
         Owner o;
         apply(o.calls, size);
         const auto others = [&] {
            CHECK(!o.calls.push() || o.calls.idle());
            o.make_between(0);
            o.make_between(bytes);
            o.make_between(0);
            CHECK(o.calls.push() && o.calls.idle());
         };
         for (uint32_t round = 0; round < 6; ++round) {
            // It is asked to begin, and nothing is left for the worker.
            o.beginning = others;
            CHECK(o.record(round));
            const uint32_t offers = o.calls.counters().offers;
            CHECK(o.calls.push() && o.calls.idle() && o.announced && o.calls.counters().offers == offers + 1);
            CHECK(o.record(bytes));
            if (round % 2) o.returning = others;
            o.finish();
            // There are enough of them, and the next one comes too late.
            apply(o.calls, {1, 1, size.spin, 1u << 30});
            CHECK(o.record(round) && !o.record(bytes) && o.announced && o.calls.idle());
            o.finish();
            apply(o.calls, size);
            // The ring is full.
            o.beginning = nullptr;
            o.hold();
            o.returning = others;
            for (uint32_t i = 0; o.record(20000); ++i) CHECK(i < CallQueue::RING_BYTES / 20000);
            CHECK(!o.announced && o.calls.idle() && o.calls.open());
            o.returning = nullptr;
         }
         // The others come, but the worker may not.
         o.beginning = others;
         o.answer = E_FAIL;
         CHECK(o.record(1) && !o.calls.push() && !o.calls.open() && o.calls.idle());
         CHECK(!o.make(2));
         o.beginning = nullptr;
      }
   }
}

// The worker has a call to make which takes long. It hears of the next ones
// although nobody asks for the turn or waits for anything.
void further_calls()
{
   Owner o;
   std::atomic<bool> through{false};
   o.special[1] = [&] { wait_until([&] { return through.load(); }); };
   CHECK(o.record(0, 1) && o.calls.push());
   wait_until([&] { return o.inside.load(); });
   uint64_t here = 0;
   for (uint32_t i = 0; i < 200; ++i) {
      CHECK(o.record(100));
      if (i == 99) here = o.calls.here();
   }
   CHECK(!o.calls.made(here));
   through = true;
   wait_until([&] { return o.calls.made(here); });
   o.finish();
   CHECK(o.byWorker > 100 && o.calls.counters().offers == 1);
}

// The worker sleeps when there is nothing to do, whoever may take the turn.
void nothing_to_do()
{
   Owner o;
   for (uint32_t i = 0; i < 9; ++i) {
      o.make(i);
      o.wait_for_worker();
      if (i % 3 == 1) o.finish();
      wait_until([&] { return CallQueueTest::asleep(o.calls); });
      if (i % 3 == 2) o.finish();
   }
   CHECK(o.byWorker == 9 && o.calls.counters().wakes <= 9); // It may also wake up by itself.
}

// It takes some calls to wake the worker, and fewer for one which is awake.
void what_is_worth_it()
{
   Owner o;
   o.calls.spinMicroseconds = 1000000000;
   while (uint32_t(o.calls.here()) < 3500) CHECK(o.record(20));
   CHECK(!o.calls.counters().offers);
   while (uint32_t(o.calls.here()) < 4096 + 512) CHECK(o.record(20));
   CHECK(o.calls.counters().offers == 1 && o.calls.counters().wakes <= 1);
   o.wait_for_worker();
   o.finish();
   while (uint32_t(o.calls.here()) < 400) CHECK(o.record(20));
   CHECK(o.calls.counters().offers == 1);
   while (uint32_t(o.calls.here()) < 2 * 512 + 48) CHECK(o.record(20));
   CHECK(o.calls.counters().offers == 2);

   Owner other; // Its worker sleeps while the turn is on offer.
   other.make(0);
   other.wait_for_worker();
   wait_until([&] { return CallQueueTest::asleep(other.calls); });
   const uint32_t wakes = other.calls.counters().wakes;
   while (uint32_t(other.calls.here()) < 3500) CHECK(other.record(20));
   CHECK(other.calls.counters().wakes == wakes);
   const auto here = other.calls.here();
   while (uint32_t(other.calls.here()) < 3 * 4096) CHECK(other.record(20));
   wait_until([&] { return other.calls.made(here); });
   CHECK(other.calls.counters().offers == 1);
}

// Whoever waits for the turn hears of its return, and does not find it by
// looking again after a while. One of many times has to be quick enough.
void turn_comes_back()
{
   using Clock = std::chrono::steady_clock;
   Owner o;
   o.calls.spinMicroseconds = 0;
   o.special[1] = [&] { wait_until([&] { return CallQueueTest::waiting(o.calls); }); };
   auto least = Clock::duration::max();
   for (uint32_t i = 0; i < 40 && least > std::chrono::milliseconds(50); ++i) {
      CHECK(o.record(0, 1) && o.calls.push());
      wait_until([&] { return o.inside.load(); });
      const auto start = Clock::now();
      o.finish();
      least = std::min(least, Clock::now() - start);
      CHECK(o.calls.counters().sleeps == i + 1);
   }
   CHECK(least <= std::chrono::milliseconds(50));
}

// It would be of little use if the worker waited for others when the thread
// which works for the same picture does not.
void same_priority()
{
   const HANDLE self = GetCurrentThread();
   const int usual = GetThreadPriority(self);
   CHECK(SetThreadPriority(self, THREAD_PRIORITY_ABOVE_NORMAL));
   {
      Owner o;
      int priority = usual;
      o.special[1] = [&] { priority = GetThreadPriority(GetCurrentThread()); };
      CHECK(o.record(0, 1));
      o.wait_for_worker();
      o.finish();
      CHECK(o.byWorker == 1 && priority == THREAD_PRIORITY_ABOVE_NORMAL);
   }
   CHECK(SetThreadPriority(self, usual));
}

// Whoever cannot or will not have a worker calls the driver himself.
void without_worker()
{
   {
      Owner o; // Nothing at all.
      CHECK(o.calls.idle() && o.calls.push() && !o.announced && !o.calls.counters().offers);
   }
   {
      Owner o; // Not enough to wake anybody.
      for (uint32_t i = 0; i < 20; ++i) CHECK(o.record(i));
      CHECK(!o.calls.made(o.calls.here()));
      o.finish();
      const auto &counters = o.calls.counters();
      CHECK(!o.byWorker && !counters.offers && counters.written && counters.made == counters.written);
   }
   {
      Owner o; // The owner wants no more of it while some calls wait.
      for (uint32_t i = 0; i < 20; ++i) CHECK(o.record(i));
      o.calls.open(false);
      CHECK(!o.calls.push() && !o.announced && !o.record(0) && !o.calls.open());
      for (uint32_t i = 0; i < 20; ++i) o.make(i);
      CHECK(!o.byWorker && !o.calls.counters().offers && o.made == 40);
   }
   {
      Owner o; // Somebody gives up while some calls wait.
      for (uint32_t i = 0; i < 20; ++i) CHECK(o.record(i));
      o.calls.give_up();
      CHECK(!o.calls.push() && !o.announced && !o.calls.counters().offers && !o.calls.open());
      for (uint32_t i = 0; i < 20; ++i) CHECK(!o.make(i));
      CHECK(!o.byWorker && o.made == 40);
   }
   {
      Owner o; // The runtime refuses. From then on nothing is written down.
      o.answer = E_FAIL;
      uint32_t written = 0;
      while (o.record(100)) CHECK(o.calls.open() && ++written < 1000);
      CHECK(written && !o.calls.open() && !o.calls.push());
      for (uint32_t i = 0; i < 100; ++i) o.make(i);
      o.finish();
      CHECK(!o.byWorker && o.made == written + 100);
   }
   {
      Owner o; // It refuses later on.
      o.make(1);
      o.wait_for_worker();
      o.finish();
      o.answer = E_FAIL;
      o.make(2);
      CHECK(!o.calls.push() && !o.calls.open());
      o.make(3);
      CHECK(o.made == 3 && o.byWorker == 1);
   }
   for (const bool worker : {false, true}) {
      Owner o; // A call comes from where none should.
      o.special[1] = [&] { o.calls.give_up(); };
      CHECK(o.record(0, 1));
      if (worker) o.wait_for_worker();
      else o.finish();
      CHECK(!o.calls.open());
      uint32_t written = 0;
      while (o.record(100)) CHECK(++written < 1000);
      CHECK(!o.calls.open() && !o.calls.record(Owner::call, 0));
      for (uint32_t i = 0; i < 100; ++i) o.make(i);
      CHECK(o.byWorker >= worker && o.made == 101 + written);
   }
#ifdef __linux__
   {
      Owner o; // There is no memory, and nobody asks for it again and again.
      host::refuse_memory = true;
      CHECK(!o.record(0) && !o.calls.open());
      host::refuse_memory = false;
      for (uint32_t i = 0; i < 20; ++i) CHECK(!o.record(i));
      for (uint32_t i = 0; i < 20; ++i) o.make(i);
   }
   wait_until([] { return !host::driver_threads; });
   {
      Owner o; // There is no thread, and nothing of it stays behind.
      const int modules = host::module_references;
      host::thread_budget = 0;
      uint32_t written = 0;
      while (o.record(100)) CHECK(++written < 1000);
      host::thread_budget = INT_MAX;
      CHECK(written && !o.calls.open() && !o.announced && !o.calls.push() && host::module_references == modules);
      for (uint32_t i = 0; i < 20; ++i) o.make(i);
   }
#endif
}

// A new ring before positions overflow. All of the old one counts as made.
void restarts()
{
   Owner o;
   o.calls.restartBytes = 10000;
   CHECK(o.record(10));
   const auto first = o.calls.here();
   uint32_t rings = 0;
   for (uint32_t i = 0, ring = first >> 32; i < 5000; ++i) {
      CHECK(o.record(100));
      const auto here = o.calls.here();
      CHECK(uint32_t(here) < 10000 + 8 * 512 + 200);
      rings += here >> 32 != ring;
      ring = here >> 32;
      if (ring != first >> 32) CHECK(o.calls.made(first) && o.stamps[0] == 1);
   }
   CHECK(rings >= 5000 * 100 / (10000 + 8 * 512 + 200));
}

// The end comes while the worker sleeps, looks for calls or has never been
// there; the destructor of `Owner` checks that it comes once.
void ends()
{
   for (uint32_t i = 0; i < 60; ++i) {
      Owner o;
      o.calls.spinMicroseconds = i % 3 * 100;
      for (uint32_t j = 0; j < i % 4; ++j) o.make(j);
      if (i % 4 && i % 5) o.wait_for_worker();
      if (i % 2) std::this_thread::sleep_for(std::chrono::microseconds(i * 20));
   }
#ifdef __linux__
   wait_until([] { return !host::driver_threads; });
   CHECK(!host::thread_handles);
#endif
}

} // namespace

void call_queue_contracts()
{
   largest_calls();
   held_worker();
   keeping_up();
   full_to_the_end();
   further_calls();
   nothing_to_do();
   what_is_worth_it();
   calls_inside();
   calls_out_of_announcements();
   turn_comes_back();
   same_priority();
   without_worker();
   restarts();
   ends();
   random_calls();
   std::printf("PASS: a queue makes every call once, in order and with its arguments, with one thread at a time in the driver (%llu checks)\n",
      (unsigned long long)checks.load());
}
