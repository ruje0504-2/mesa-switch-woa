/* SPDX-License-Identifier: MIT */
#pragma once
#include "tgd3d.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#if (defined(__i386__) || defined(__x86_64__)) && !defined(__arm64ec__)
#include <emmintrin.h>
#endif

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace tgd3d {

/* Calls into a driver which the application's thread only writes down and
 * another one, the worker, makes in the same order.
 *
 * No more than one of them is inside the driver at a time, the one which has
 * the turn:
 *
 *    Ours     the application's thread, which begins with it
 *    Offered  nobody, but the worker takes it when there is something to do
 *    Worker   the worker, until all calls are made or it is asked to stop
 *
 * What has to be done at once begins with finish(): the application's thread
 * takes the turn back, for which it waits no longer than for the one call the
 * worker is making, and makes the others itself. So it never waits for a
 * thread that has yet to wake up, and it goes on without one. The worker gets
 * its next offer after some more calls.
 *
 * They are written into a ring as one record each. Positions in it only grow,
 * until finish() has nothing left to do and begins the ring anew: a program
 * which keeps up needs little of the memory and finds it in its cache.
 *
 * The runtime may come back to the driver, on the same thread, before a call
 * has returned. Nothing of that is written down, it is made at once:
 *
 *  - From the inside of a call which finish() makes, record() returns null and
 *    a further finish() does nothing: the calls behind that one come later.
 *  - From the inside of `announce`, record() returns null, and finish() makes
 *    all calls written down before, as it always does.
 *  - From the inside of a call which the worker makes, the worker goes to the
 *    driver, since it has the turn. Only on_worker(), wanted() and give_up()
 *    are for it.
 *
 * If one of the first two happens while record() makes room, that returns null,
 * too: what its caller took for granted may have changed. Of the calls which
 * the owner makes without the queue, after finish(), nothing is known here: he
 * has to see himself to what comes from the inside of those. */
class CallQueue {
public:
   /* Makes the call whose arguments were written down. */
   using Make = void (*)(void *context, void *arguments);
   /* What the queue asks of its owner. */
   struct Hooks {
      /* From the application's thread, before calls begin (true) or cease to
       * come from the worker. A failure to begin keeps them here. */
      HRESULT (*announce)(void *context, bool worker);
      /* From the thread which makes the next calls. */
      void (*enter)(void *context);
      /* Neither of the two threads uses the queue or its context any more. */
      void (*last)(void *context);
   };

   /* Sizes in bytes of calls and their arguments. Tests change them. */
   uint32_t batchBytes = 512; /* between two looks at the worker, and more after many calls */
   uint32_t wakeBytes = 4096; /* worth waking the worker, or creating it */
   uint32_t spinMicroseconds = 30; /* that a thread waits without sleeping */
   uint32_t restartBytes = 1u << 30; /* for a new ring, long before positions overflow */

   enum : uint32_t { RING_BYTES = 1u << 20, MOST_ARGUMENTS = RING_BYTES / 8 };

   CallQueue(void *context, const Hooks &hooks) : m_context(context), m_hooks(hooks) {}
   ~CallQueue()
   {
      if (m_ring)
         VirtualFree(m_ring, 0, MEM_RELEASE);
   }
   CallQueue(const CallQueue &) = delete;
   CallQueue &operator=(const CallQueue &) = delete;

   /* The rest is for the application's thread. Several of them take turns
    * outside of this class.
    *
    * Room for the arguments of a call, to be filled before anything else
    * happens here. Null: finish(), and make the call. */
   void *record(Make make, uint32_t bytes)
   {
      if (void *const arguments = record_quickly(make, bytes))
         return arguments;
      return make_room(bytes) ? record_quickly(make, bytes) : nullptr;
   }
   /* The same if nothing else has to be done for it, which is nearly always. */
   void *record_quickly(Make make, uint32_t bytes)
   {
      const uint32_t whole = whole_record(bytes);
      // A runtime callback can invalidate the tracked bindings while
      // there is still space in the current batch. Do not reuse it then.
      if (__builtin_expect(whole > m_room || bytes > MOST_ARGUMENTS ||
                           m_given_up.load(std::memory_order_relaxed), false))
         return nullptr;
      Record *const at = reinterpret_cast<Record *>(m_next);
      m_next += whole;
      m_room -= whole;
      at->make = make;
      at->bytes = whole;
      return at + 1;
   }

   /* After this the thread may call the driver itself: it has the turn, and
    * all calls written down before are made. Does nothing for a call which
    * comes from the inside of one of those. */
   void finish()
   {
      if (m_shared || position())
         finish_slow();
   }

   /* Whether nothing waits which the driver has not seen. */
   bool idle() const { return made(here()); }

   /* Where all arguments are. Null without memory. */
   const void *memory() { return m_ring || allocate() ? m_ring : nullptr; }

   /* Has the worker make all calls without waiting for more of them. False if
    * they stay here. */
   bool push()
   {
      if (!position())
         return true;
      if (!m_shared)
         return hand_over();
      publish(position(), 1);
      return true;
   }

   /* To find out later whether the calls written down so far are made: the
    * number of the ring, and the bytes in it. */
   uint64_t here() const { return uint64_t(m_rings) << 32 | position(); }
   bool made(uint64_t here) const
   {
      if (here >> 32 != m_rings)
         return true;
      const uint32_t done = m_done.load(std::memory_order_acquire);
      fence();
      return int32_t(done - uint32_t(here)) >= 0;
   }

   /* Whether calls are written down at all. */
   bool open() const { return m_open && !m_given_up.load(std::memory_order_relaxed); }
   void open(bool value)
   {
      m_open = value;
      room(position(), 0);
   }

   /* From either thread. Stop accepting new records, including the
    * unused part of the current batch. Already written records drain. */
   void give_up() { m_given_up.store(true, std::memory_order_relaxed); }
   /* For whoever makes the calls which are left. */
   bool given_up() const { return m_given_up.load(std::memory_order_relaxed); }

   /* Is it the worker who asks? It may, from the inside of a call. */
   bool on_worker() const { return m_worker.load(std::memory_order_relaxed) == NtCurrentTeb(); }

   /* For the worker, there: whether the application's thread waits for the
    * turn. If so, that does nothing else before the worker's call is over, and
    * what it has done until then can be seen. */
   bool wanted() const
   {
      if (!m_wanted.load(std::memory_order_acquire))
         return false;
      fence();
      return true;
   }

   struct Counters {
      uint32_t offers = 0;  /* of the turn */
      uint32_t waits = 0;   /* for the turn, because the worker was making a call */
      uint32_t sleeps = 0;  /* of those, the long ones */
      uint32_t wakes = 0;   /* of the worker */
      uint64_t written = 0; /* bytes of all calls */
      uint64_t made = 0;    /* of those which this thread made after all */
   };
   const Counters &counters() const { return m_counters; }

   /* The end, after finish(). */
   void close()
   {
      open(false);
      if (m_worker_started) {
         lock();
         m_quit.store(true);
         unlock();
         WakeConditionVariable(&m_work);
      }
      leave();
   }

private:
   friend struct CallQueueTest;
   struct alignas(2 * sizeof(void *)) Record {
      Make make;
      uint32_t bytes; /* with this and the arguments */
   };
   enum Turn : uint32_t { Ours, Offered, Worker };

   static constexpr uint32_t whole_record(uint32_t bytes)
   {
      return (bytes + 2 * sizeof(Record) - 1) & ~uint32_t(sizeof(Record) - 1);
   }
   static void nothing(void *, void *) {}

   /* A program for x86 may run translated for another processor. Windows then
    * promises the order in which an x86 processor does things only for locked
    * instructions and fences, but not for plain loads and stores: "multi-core
    * settings" of the x86 emulation. All stores which the other thread waits
    * for are locked instructions; this keeps loads behind those before them. */
   static void fence()
   {
#if (defined(__i386__) || defined(__x86_64__)) && !defined(__arm64ec__)
      _mm_mfence();
#endif
   }

   /* Of the application's thread alone. */
   uint8_t *m_next = nullptr;
   uint32_t m_room = 0; /* for records behind m_next */
   uint32_t m_stop = 0; /* the position where that ends */
   uint32_t m_rings = 1;
   bool m_open = true, m_shared = false /* the turn is not Ours */, m_worker_started = false;
   /* This thread is making the calls after all, or in `announce`. */
   bool m_making = false, m_telling = false;
   bool m_visited = false; /* and somebody came from there with another call */
   uint32_t m_told = 0; /* up to where the worker may go */
   Counters m_counters;
   /* For both, and nearly never changed. */
   [[maybe_unused]] char m_apart0[64];
   uint8_t *m_ring = nullptr;
   void *const m_context;
   const Hooks m_hooks;
   int64_t m_ticks = 0; /* of spinning */
   std::atomic<void *> m_worker{nullptr};
   std::atomic<bool> m_given_up{false};
   /* Written by the application's thread for the worker, */
   [[maybe_unused]] char m_apart1[64];
   std::atomic<uint32_t> m_published{0};
   std::atomic<bool> m_wanted{false}; /* the turn */
   std::atomic<bool> m_waiting{false}; /* asleep until it is returned */
   std::atomic<bool> m_quit{false};
   /* the other way round, */
   [[maybe_unused]] char m_apart2[64];
   std::atomic<uint32_t> m_done{0};
   std::atomic<bool> m_asleep{true};
   /* and by both. */
   [[maybe_unused]] char m_apart3[64];
   std::atomic<uint32_t> m_turn{Ours};
   LONG m_users = 1;
   SRWLOCK m_lock = SRWLOCK_INIT;
   CONDITION_VARIABLE m_work = CONDITION_VARIABLE_INIT, m_returned = CONDITION_VARIABLE_INIT;
   [[maybe_unused]] char m_apart4[64];

   uint32_t position() const { return m_stop - m_room; }

   void room(uint32_t from, uint32_t bytes)
   {
      m_next = m_ring + (from & (RING_BYTES - 1));
      m_room = bytes;
      m_stop = from + bytes;
   }

   /* The worker may have been ended inside by ExitProcess(). */
   void lock()
   {
      if (TryAcquireSRWLockExclusive(&m_lock))
         return;
      end_process_if_exiting();
      AcquireSRWLockExclusive(&m_lock);
   }
   void unlock() { ReleaseSRWLockExclusive(&m_lock); }

   template<typename Ready> bool spin(Ready &&ready)
   {
      LARGE_INTEGER now;
      QueryPerformanceCounter(&now);
      const int64_t end = now.QuadPart + m_ticks;
      do {
         for (unsigned i = 0; i < 16; ++i) {
            if (ready())
               return true;
            YieldProcessor();
         }
         QueryPerformanceCounter(&now);
      } while (now.QuadPart < end);
      return false;
   }

   uint32_t make(uint32_t at)
   {
      Record *const call = reinterpret_cast<Record *>(m_ring + (at & (RING_BYTES - 1)));
      const uint32_t bytes = call->bytes;
      call->make(m_context, call + 1);
      return bytes;
   }

   /* Whether calls may be written down at this time. */
   bool may_write()
   {
      if (__builtin_expect(m_given_up.load(std::memory_order_relaxed), false))
         open(false);
      return m_open && !m_making && !m_telling;
   }

   __attribute__((noinline)) bool make_room(uint32_t bytes)
   {
      if (!may_write() || bytes > MOST_ARGUMENTS || (!m_ring && !allocate()))
         return false;
      const uint32_t whole = whole_record(bytes);
      m_visited = false;
      if (__builtin_expect(position() >= restartBytes, false))
         finish_slow();
      if (m_shared)
         publish(position(), wakeBytes);
      else if (position() >= (m_asleep.load(std::memory_order_relaxed) ? wakeBytes : batchBytes))
         hand_over();
      while (may_write() && !m_visited) {
         const uint32_t at = position(), done = m_done.load(std::memory_order_acquire);
         fence();
         const uint32_t free = RING_BYTES - (at - done), tail = RING_BYTES - (at & (RING_BYTES - 1));
         if (whole <= std::min(free, tail)) {
            /* A look costs about as much as recording a draw. What the
             * worker does not know of yet is left for finish(). */
            const uint32_t batch = std::clamp(at / 16, batchBytes, 8 * batchBytes);
            room(at, std::min({free, tail, std::max(batch, whole)}));
            return true;
         }
         if (whole > tail && tail <= free) {
            Record *const rest = reinterpret_cast<Record *>(m_ring + (at & (RING_BYTES - 1)));
            rest->make = nothing;
            rest->bytes = tail;
            room(at + tail, 0);
         } else {
            finish_slow(); /* the worker is that far behind */
         }
      }
      return false;
   }

   bool allocate()
   {
      m_ring = static_cast<uint8_t *>(VirtualAlloc(nullptr, RING_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
      LARGE_INTEGER frequency{};
      QueryPerformanceFrequency(&frequency);
      m_ticks = frequency.QuadPart * spinMicroseconds / 1000000;
      if (!m_ring)
         m_open = false;
      room(0, 0);
      return m_ring != nullptr;
   }

   /* Lets the worker see the calls up to there. One which sleeps is woken if
    * they are as many as that. */
   void publish(uint32_t at, uint32_t worth)
   {
      if (at != m_told) {
         m_told = at;
         m_published.store(at);
         fence();
      }
      if (m_asleep.load() && at - m_done.load(std::memory_order_relaxed) >= worth)
         wake();
   }

   __attribute__((noinline)) bool hand_over()
   {
      if (!may_write())
         return false;
      if ((!m_worker_started && !start()) || FAILED(tell(true))) {
         open(false);
         return false;
      }
      ++m_counters.offers;
      m_shared = true;
      m_told = position(); /* only now: all of them may have been made in there */
      m_published.store(m_told, std::memory_order_relaxed);
      m_turn.store(Offered);
      fence();
      if (m_asleep.load())
         wake();
      return true;
   }

   HRESULT tell(bool worker)
   {
      room(position(), 0);
      m_telling = true;
      const HRESULT hr = m_hooks.announce(m_context, worker);
      m_telling = false;
      return hr;
   }

   void wake()
   {
      ++m_counters.wakes;
      lock(); /* it is not just about to fall asleep */
      m_asleep.store(false, std::memory_order_relaxed);
      unlock();
      WakeConditionVariable(&m_work);
   }

   __attribute__((noinline)) void finish_slow()
   {
      m_visited = m_visited || m_making || m_telling;
      if (m_making)
         return;
      const bool shared = m_shared;
      if (shared) {
         m_wanted.store(true);
         fence();
         if (!take_turn())
            wait_for_turn();
         m_wanted.store(false, std::memory_order_relaxed);
         m_shared = false;
      }
      m_hooks.enter(m_context);
      if (shared)
         tell(false);
      const uint32_t end = position();
      uint32_t at = m_done.load(std::memory_order_relaxed);
      m_counters.written += end;
      m_counters.made += end - at;
      room(end, 0);
      m_making = true;
      while (at != end)
         at += make(at);
      m_making = false;
      ++m_rings;
      m_done.store(0, std::memory_order_relaxed);
      m_published.store(0, std::memory_order_relaxed);
      room(0, 0);
   }

   bool take_turn()
   {
      uint32_t turn = Offered;
      return m_turn.load() == Offered && m_turn.compare_exchange_strong(turn, Ours);
   }

   __attribute__((noinline)) void wait_for_turn()
   {
      ++m_counters.waits;
      if (spin([this] { return take_turn(); }))
         return;
      ++m_counters.sleeps;
      lock();
      for (;;) {
         m_waiting.store(true);
         fence();
         if (take_turn())
            break;
         if (!SleepConditionVariableSRW(&m_returned, &m_lock, 100, 0))
            end_process_if_exiting();
      }
      m_waiting.store(false, std::memory_order_relaxed);
      unlock();
   }

   /* The worker keeps this object and the module until it has left them. Its
    * stack is that of a thread which compiles shaders. */
   bool start()
   {
      HMODULE module;
      if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&__ImageBase), &module))
         return false;
      InterlockedIncrement(&m_users);
      const HANDLE thread = CreateThread(nullptr, 2u * 1024 * 1024, work, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
      if (!thread) {
         InterlockedDecrement(&m_users);
         FreeLibrary(module);
         return false;
      }
      /* It must not have to wait for others when this one does not. */
      SetThreadPriority(thread, GetThreadPriority(GetCurrentThread()));
      CloseHandle(thread);
      m_worker_started = true;
      return true;
   }

   void leave()
   {
      if (InterlockedDecrement(&m_users) == 0)
         m_hooks.last(m_context);
   }

   static DWORD WINAPI work(void *self)
   {
      static_cast<CallQueue *>(self)->work();
      FreeLibraryAndExitThread(reinterpret_cast<HMODULE>(&__ImageBase), 0);
      return 0;
   }

   void work()
   {
      m_worker.store(NtCurrentTeb(), std::memory_order_relaxed);
      const auto due = [this] {
         return m_quit.load() || (m_turn.load() == Offered && !m_wanted.load() && m_published.load() != m_done.load(std::memory_order_relaxed));
      };
      for (;;) {
         if (!spin(due))
            sleep_until(due);
         if (m_quit.load())
            break;
         uint32_t turn = Offered;
         if (!m_turn.compare_exchange_strong(turn, Worker))
            continue;
         m_hooks.enter(m_context);
         make_calls();
         m_turn.store(Offered);
         fence();
         if (m_waiting.load()) {
            AcquireSRWLockExclusive(&m_lock); /* it is not just about to fall asleep */
            ReleaseSRWLockExclusive(&m_lock);
            WakeConditionVariable(&m_returned);
         }
      }
      leave();
   }

   template<typename Due> void sleep_until(Due &&due)
   {
      AcquireSRWLockExclusive(&m_lock);
      for (;;) {
         m_asleep.store(true);
         fence();
         if (due())
            break;
         SleepConditionVariableSRW(&m_work, &m_lock, INFINITE, 0);
      }
      m_asleep.store(false, std::memory_order_relaxed);
      ReleaseSRWLockExclusive(&m_lock);
   }

   void make_calls()
   {
      uint32_t at = m_done.load(std::memory_order_relaxed);
      for (;;) {
         const uint32_t end = m_published.load(std::memory_order_acquire);
         fence();
         if (at == end)
            return;
         for (uint32_t told = at; at != end; ) {
            if (m_wanted.load(std::memory_order_relaxed)) {
               m_done.store(at);
               return;
            }
            at += make(at);
            if (at - told >= 4096)
               m_done.store(told = at);
         }
         m_done.store(at);
      }
   }
};

} // namespace tgd3d
