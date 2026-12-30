/* SPDX-License-Identifier: MIT
 *
 * Locks of vertex and index buffers which do not wait for earlier calls.
 *
 * For an application which has the whole screen the Direct3D 9 runtime can call
 * the driver from a thread of its own, so that the application's thread only
 * puts the calls into a queue. It does so with drivers that have LockAsync,
 * UnlockAsync and Rename. The application's thread calls the first two itself,
 * while the runtime's thread may be in any other function, on work from long
 * before:
 *
 *  - D3DLOCK_DISCARD gets another store. Draws which are still in the queue find
 *    the one before, since the new one only takes its place with the call of
 *    Rename, which the runtime puts into the queue behind them.
 *  - D3DLOCK_NOOVERWRITE gets the store which a draw would find if it were put
 *    into the queue now. The application promises to write nothing there that
 *    an earlier draw reads.
 *
 * Any other lock has to wait until the queue is empty. LockAsync refuses it,
 * whereupon the runtime empties the queue and calls Lock.
 *
 * A buffer which is locked already is another matter. A driver must not refuse
 * a further lock then ("Handling Multiple Locks" in the WDK documentation), and
 * all of them have the same memory: Microsoft's own driver for this interface
 * (D3D9On12) ignores the flags of such a lock, goes by those of the first one
 * and returns no cookie. So if an application uses it to overwrite what a draw
 * in the queue has yet to read, no driver can help that draw. It gets no chance
 * to refuse, does not know the queue and is not told when the draw is through.
 * Lock() has none of these problems. The first time that this could happen we
 * stop to grant locks to this application, see AsyncLocks::stopped.
 */
#pragma once
#include "tgd3d_legacy9_buffer.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace tgd3d {
void ddi_lock_poll(unsigned polls);
}

namespace tgd3d::legacy9 {

struct Surface;

/* Between the two threads. Never held for long, and whoever holds it takes no
 * other lock of the driver. The lock of the device may be held already. */
class AsyncMutex {
public:
   void lock() noexcept
   {
      for (unsigned polls = 0; m_taken.exchange(true, std::memory_order_acquire); ++polls)
         ddi_lock_poll(polls);
   }
   void unlock() noexcept { m_taken.store(false, std::memory_order_release); }

private:
   std::atomic<bool> m_taken{false};
};

struct AsyncScope {
   AsyncMutex &mutex;
   explicit AsyncScope(AsyncMutex &between) : mutex(between) { mutex.lock(); }
   ~AsyncScope() { mutex.unlock(); }
   AsyncScope(const AsyncScope &) = delete;
   AsyncScope &operator=(const AsyncScope &) = delete;
};

/* A store of a buffer. Its address is the cookie by which Rename finds it. */
struct BufferStore {
   std::unique_ptr<uint8_t[]> bytes;
   BufferStore *next = nullptr;

   static void discard(BufferStore *list) noexcept
   {
      while (list) delete std::exchange(list, list->next);
   }
};

/* What a buffer has of it. This, everything in AsyncLocks, exchanging the store
 * which draws use and linking surfaces needs AsyncLocks::mutex. */
struct AsyncBuffer {
   BufferStore *waiting = nullptr, *newest = nullptr; /* the first and the last one which wait for Rename */
   BufferStore *spare = nullptr;                      /* for the next D3DLOCK_DISCARD */
   /* How many locks are held and what they cover together. They are locks of
    * the newest store: of the one which draws use if none is waiting. */
   uint32_t locks = 0, first = 0, end = 0;
   bool unpromised = false; /* one of them may change what draws before it read */
   bool claimed = false;    /* a draw is reading all of the store which draws use */
   /* What the application may have written into the store which draws use, since
    * one looked there. AsyncLocks::noted leads to the buffers with such notes
    * and to no others. */
   ByteRanges written;
   bool overwrites = false; /* some of that with a lock which was unpromised */
   bool noted = false;
   Surface *nextNoted = nullptr;

   AsyncBuffer() = default;
   AsyncBuffer(const AsyncBuffer &) = delete;
   AsyncBuffer &operator=(const AsyncBuffer &) = delete;
   ~AsyncBuffer()
   {
      BufferStore::discard(waiting);
      BufferStore::discard(spare);
   }
};

struct AsyncLocks {
   /* How far an application may get ahead with D3DLOCK_DISCARD before it has to
    * wait like one without the queue, and what is kept to save allocations: as
    * much, so that nobody who gets that far allocates anew all the time. */
   static constexpr size_t most_waiting = size_t(32) << 20, most_spare = most_waiting;

   AsyncMutex mutex;
   std::atomic<Surface *> noted{nullptr};
   size_t waiting = 0, spare = 0;                  /* bytes of all buffers */
   uint32_t granted = 0, renamed = 0, refused = 0; /* how often */
   /* An application has locked a buffer once more, without the promise to keep
    * what draws read and while the queue may have such draws. From then on the
    * device grants no first lock any more, so that the queue is always empty
    * when that application writes. */
   bool stopped = false;
   bool called() const { return granted | refused; } /* the runtime uses LockAsync */
};

}
