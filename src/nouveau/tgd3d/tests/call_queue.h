/* SPDX-License-Identifier: MIT
 *
 * The queue which the Direct3D 9 runtime puts between an application and a
 * driver that has LockAsync, UnlockAsync and Rename. What a test calls gets to
 * the driver in the same order but later: when the test wants it or, as the
 * runtime does it, from another thread.
 */
#pragma once
#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

class CallQueue {
public:
   enum Kind { None, Later, Thread };
   explicit CallQueue(Kind kind) : m_kind(kind)
   {
      if (kind == Thread) m_thread = std::thread([this] { work(); });
   }
   ~CallQueue()
   {
      if (!m_thread.joinable()) return;
      {
         std::lock_guard<std::mutex> lock(m_mutex);
         m_end = true;
      }
      m_changed.notify_all();
      m_thread.join();
   }
   CallQueue(const CallQueue &) = delete;
   CallQueue &operator=(const CallQueue &) = delete;

   void call(std::function<void()> ddi)
   {
      if (m_kind == None) {
         ddi();
         return;
      }
      {
         std::lock_guard<std::mutex> lock(m_mutex);
         m_calls.push_back(std::move(ddi));
         m_longest = std::max(m_longest, m_calls.size());
      }
      m_changed.notify_all();
   }

   /* Makes the next call, unless a thread does that. */
   bool step()
   {
      if (m_kind != Later || m_calls.empty()) return false;
      const auto ddi = std::move(m_calls.front());
      m_calls.pop_front();
      ddi();
      return true;
   }

   /* As the runtime does it before a call which returns something. */
   void finish()
   {
      while (step()) {}
      if (m_kind != Thread) return;
      std::unique_lock<std::mutex> lock(m_mutex);
      m_changed.wait(lock, [&] { return m_calls.empty() && !m_busy; });
   }

   Kind kind() const { return m_kind; }
   size_t longest() const { return m_longest; } /* for the thread which calls */

private:
   void work()
   {
      std::unique_lock<std::mutex> lock(m_mutex);
      for (;;) {
         m_changed.wait(lock, [&] { return m_end || !m_calls.empty(); });
         if (m_calls.empty()) return;
         {
            const auto ddi = std::move(m_calls.front());
            m_calls.pop_front();
            m_busy = true;
            lock.unlock();
            ddi();
         }
         lock.lock();
         m_busy = false;
         if (m_calls.empty()) m_changed.notify_all();
      }
   }

   const Kind m_kind;
   std::deque<std::function<void()>> m_calls;
   size_t m_longest = 0;
   bool m_busy = false, m_end = false;
   std::mutex m_mutex;
   std::condition_variable m_changed;
   std::thread m_thread;
};
