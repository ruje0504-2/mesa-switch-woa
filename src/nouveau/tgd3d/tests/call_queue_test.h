/* SPDX-License-Identifier: MIT
 *
 * What tests of a CallQueue need to have its worker at a certain place without
 * any assumption about how threads are scheduled. */
#pragma once
#include "tgd3d_call_queue.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace tgd3d {

struct CallQueueTest {
   // The application's thread waits for the turn, or is about to.
   static bool wanted(const CallQueue &queue) { return queue.m_wanted.load(); }
   // It sleeps until somebody wakes it, and so does the worker after its first
   // call. Each of them says so while it has the lock, and gives that away only
   // for as long as it sleeps.
   static bool waiting(CallQueue &queue) { return look(queue, queue.m_waiting); }
   static bool asleep(CallQueue &queue) { return look(queue, queue.m_asleep); }
   // Where the next call goes, if it does not need more room than that.
   static uint8_t *next(const CallQueue &queue) { return queue.m_next; }
   static uint32_t room(const CallQueue &queue) { return queue.m_room; }

   template<typename Ready> static void wait_until(Ready &&ready)
   {
      using Clock = std::chrono::steady_clock;
      for (const auto start = Clock::now(); !ready(); std::this_thread::yield()) {
         if (Clock::now() - start < std::chrono::seconds(60)) continue;
         std::fprintf(stderr, "a thread of the call queue does not come\n");
         std::abort();
      }
   }

private:
   static bool look(CallQueue &queue, const std::atomic<bool> &sleeps)
   {
      AcquireSRWLockExclusive(&queue.m_lock);
      const bool value = sleeps.load();
      ReleaseSRWLockExclusive(&queue.m_lock);
      return value;
   }
};

} // namespace tgd3d
