/* SPDX-License-Identifier: MIT
 *
 * Counts the bytes which the driver's memcpy calls move into and out of mapped
 * GPU memory. Linked with -Wl,--wrap=memcpy and only into the programs which
 * count, so that it costs the others nothing. Copies of a small constant size
 * are done inline by the compiler and do not show here.
 */
#include "host_support.h"

extern "C" void *__real_memcpy(void *dst, const void *src, size_t bytes);
extern "C" void *__wrap_memcpy(void *dst, const void *src, size_t bytes);

extern "C" void *__wrap_memcpy(void *dst, const void *src, size_t bytes)
{
   if (host::mapped_gpu_memory(dst)) host::memory_counters.written += bytes;
   if (host::mapped_gpu_memory(src)) host::memory_counters.read += bytes;
   return __real_memcpy(dst, src, bytes);
}

namespace host {
bool MemoryCounters::enabled() const { return true; }
}
