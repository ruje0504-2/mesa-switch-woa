/* SPDX-License-Identifier: MIT
 *
 * FlushProcessWriteBuffers() for the host tests which compile DeviceDdiMutex.
 */
#pragma once
#include <atomic>
#include <cstdlib>
#ifdef __linux__
#include <linux/membarrier.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

inline void FlushProcessWriteBuffers()
{
#ifdef __linux__
   static const bool ready = !syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0);
   if (!ready || syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0))
      std::abort();
#else
   /* Nothing the tests look at depends on it. The one of the lock itself,
    * test-device-ddi-lock.py, has its own and needs Linux. */
   std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}
