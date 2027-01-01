/* SPDX-License-Identifier: MIT
 *
 * The kernel side of NVK's Windows backend, for tests.
 *
 * kmt_model.c implements nvkmd/windows/kmt_native.h without D3DKMT and is
 * linked into a test build of the driver in place of that bridge.  Submitted
 * commands go to the test through stream_shim.h, one call per submission.
 */
#ifndef NVK_KMT_MODEL_H
#define NVK_KMT_MODEL_H

#include <stdbool.h>
#include <stdint.h>

struct wsi_win32_runtime;

#ifdef __cplusplus
extern "C" {
#endif

/* Every count is one transition into the kernel, except for the bytes. */
struct nvk_kmt_counts {
   uint64_t submissions;
   uint64_t indirect;       /* submissions with arguments the GPU fetches */
   uint64_t command_bytes;
   uint64_t mapped_bytes;   /* of these, handed over in memory the GPU has mapped */
   uint64_t gpu_waits, gpu_signals;
   uint64_t cpu_waits, cpu_signals;
   uint64_t locks;          /* D3DKMTLock2 and D3DKMTUnlock2 */
   uint64_t allocations;
   uint64_t cached;         /* of these, asking for memory the CPU maps through its cache */
   uint64_t invalidations;  /* D3DKMTInvalidateCache */
};

enum nvk_kmt_call {
   NVK_KMT_SUBMIT,
   NVK_KMT_GPU_WAIT,
   NVK_KMT_GPU_SIGNAL,
   NVK_KMT_CPU_WAIT,
   NVK_KMT_ALLOCATE,
   NVK_KMT_RESERVE,
   NVK_KMT_MAP,
   NVK_KMT_LOCK,
   NVK_KMT_INVALIDATE,
   NVK_KMT_CREATE_CONTEXT,
   NVK_KMT_CREATE_FENCE,
   NVK_KMT_CALLS,
};

struct nvk_kmt_counts nvk_kmt_get_counts(void);
/* Fail one call of this kind, after this many more which succeed. */
void nvk_kmt_fail(enum nvk_kmt_call call, uint32_t after, int32_t status);
/* Whether that call has come. */
bool nvk_kmt_failed(enum nvk_kmt_call call);
/* Like a slow GPU: each context may keep this many operations pending until
 * somebody waits for a fence. */
void nvk_kmt_set_backlog(uint32_t operations);
/* From now on, each submission takes the GPU this long.  It runs one after
 * another, and commands go to the test when they are done.  0 is no time at
 * all, as at the start. */
void nvk_kmt_set_duration(uint32_t microseconds);
/* The GPU hangs, and the kernel gives up the device: nothing that is pending
 * runs any more, all fences reach their last value and no call for the GPU
 * works.  This ends with the next device. */
void nvk_kmt_remove_device(void);
/* Does this pointer lie in memory which the driver shares with the GPU? */
bool nvk_kmt_is_gpu_memory(const void *cpu);
/* What becomes of memory which the CPU is to map through its cache */
enum nvk_kmt_cache {
   /* At first the cache holds dirty lines from clearing the memory.  Later it
    * keeps what the memory held at the last invalidation of a range. */
   NVK_KMT_CACHE_WORKS,
   /* Nothing gets stale, as if the system had mapped it in another way. */
   NVK_KMT_CACHE_COHERENT,
   /* Only the first GPU fill leaves stale data in the CPU cache. */
   NVK_KMT_CACHE_ONE_PROOF,
   /* Invalidating succeeds and does nothing. */
   NVK_KMT_CACHE_STALE,
   /* Invalidating succeeds and leaves out one line in the middle. */
   NVK_KMT_CACHE_STALE_LINE,
   /* The system has no such function. */
   NVK_KMT_CACHE_ABSENT,
   /* The KMD does not know this kind of memory. */
   NVK_KMT_CACHE_REFUSED,
};
void nvk_kmt_set_cache(enum nvk_kmt_cache cache);
/* Where the GPU writes what the CPU reads here, once it has invalidated its
 * cache.  The same address, unless there is a cache in between. */
void *nvk_kmt_gpu_view(void *cpu);
/* Allocations, address ranges, contexts and fences which exist now. */
uint32_t nvk_kmt_live_objects(void);
/* Contexts and fences as tgd3d supplies them from the D3D runtime. */
const struct wsi_win32_runtime *nvk_kmt_runtime(void);
/* Memory of the runtime's device, which tgd3d has allocated and mapped for the
 * GPU without the driver.  False if there is not enough. */
struct nvk_kmt_foreign {
   uint64_t address, size;
   void *cpu;
   uint32_t allocation;
};
bool nvk_kmt_create_foreign(uint64_t size, struct nvk_kmt_foreign *memory);
void nvk_kmt_destroy_foreign(struct nvk_kmt_foreign *memory);

#ifdef __cplusplus
}
#endif
#endif
