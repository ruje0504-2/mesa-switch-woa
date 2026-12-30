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
   // The worker waits for somebody who wakes it, or is about to.
   static bool asleep(const CallQueue &queue) { return queue.m_asleep.load(); }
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
};

} // namespace tgd3d
