/* SPDX-License-Identifier: MIT */
#ifndef TG_ARM_IPC_H
#define TG_ARM_IPC_H
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "tgd3d_gm20b_shader.h"

/* No global names, addresses, files, or game-state cross this boundary. Each
 * client owns a separate worker and at most one outstanding request. */
/* A worker predating the D3D base-vertex adjustment cannot supply
 * SV_VertexID programs for this version. */
#define TG_IPC_VERSION 0x55020002u
#define TG_IPC_MAX 256u
enum { TG_IPC_STOP = 1, TG_IPC_NOOP, TG_IPC_COMPILE };
struct tg_mail {
   uint32_t version, sequence, operation, count;
   uint32_t vertex, code, done, abi;
   uint64_t ticks;
   uint32_t tokens[TG_IPC_MAX];
   struct tgd3d_gm20b_program result;
};
#ifdef __cplusplus
#define TG_ABI_ASSERT static_assert
#else
#define TG_ABI_ASSERT _Static_assert
#endif
TG_ABI_ASSERT(sizeof(struct tgd3d_gm20b_program) == 4272, "program ABI");
TG_ABI_ASSERT(offsetof(struct tg_mail, result) == 1064 && sizeof(struct tg_mail) == 5336, "mailbox ABI");

#undef TG_ABI_ASSERT
static inline uint64_t tg_ticks(void)
{
   LARGE_INTEGER t;
   QueryPerformanceCounter(&t);
   return t.QuadPart;
}
#endif
