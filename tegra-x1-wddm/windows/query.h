/* SPDX-License-Identifier: MIT */
#ifndef TEGRA_GPU_QUERY_H
#define TEGRA_GPU_QUERY_H
#include "context.h"

/* Both entry points use the same GM20B memory and execution capabilities. */
DXGKDDI_QUERYADAPTERINFO TgGpuDdiQueryAdapterInfo;
DXGKDDI_QUERYADAPTERINFO TgGpuDdiQueryDisplayAdapterInfo;
void TgGpuReadSchedulingPolicy(void);
/* At StartDevice, before a possible gate failure, then after successful
 * command allocation but before the hardware can use it. */
typedef VOID TG_GPU_RECORD_STATUS(PCWSTR Name,NTSTATUS Value);
void TgGpuBeginCommandMemory(TG_GPU_RECORD_STATUS *Record);
void TgGpuRecordCommandMemory(const TG_GPU_PRIVATE_MEMORY *Memory,TG_GPU_RECORD_STATUS *Record);
/* Whether the start should try the completion route of fault_isr.h. */
BOOLEAN TgGpuCompletionInterruptPolicy(void);
/* Whether staging surfaces, which the OS reads after a windowed blit, ask for
 * cacheable backing. */
BOOLEAN TgGpuCachedStagingPolicy(void);
/* Whether the thread may sleep while the video decoder works for it. */
BOOLEAN TgGpuDecoderRestPolicy(void);
void TgGpuRegisterQueryDdi(DRIVER_INITIALIZATION_DATA *);
#endif
