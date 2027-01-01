/* SPDX-License-Identifier: MIT */
#ifndef NVK_STREAM_SHIM_H
#define NVK_STREAM_SHIM_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nvk_stream_push {
   uint64_t va;
   uint32_t bytes;
   bool no_prefetch;          /* data the driver tells the GPU to fetch late */
   const uint32_t *words;     /* NULL when the address is not bound */
};

typedef void (*nvk_stream_exec_fn)(void *data, uint32_t channel,
                                   const struct nvk_stream_push *pushes, uint32_t count);

/* Exported by libnvk_stream_shim.so, which must be preloaded. */
void nvk_stream_set_exec(nvk_stream_exec_fn exec, void *data);
void *nvk_stream_map(uint64_t va, uint64_t bytes);
bool nvk_stream_mapped(uint64_t va, uint64_t end);
/* Memory which somebody else than the driver has given an address.  Without
 * one for the CPU there is nothing there any more. */
void nvk_stream_bind(uint64_t va, uint64_t bytes, void *cpu);
uint32_t nvk_stream_failures(void);

#ifdef __cplusplus
}
#endif
#endif
