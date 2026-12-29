/* SPDX-License-Identifier: MIT */
#ifndef TEGRA_GPU_PRIVATE_MEMORY_H
#define TEGRA_GPU_PRIVATE_MEMORY_H

#include <ntddk.h>
#include <dispmprt.h>

typedef struct _TG_GPU_PRIVATE_MEMORY {
    HANDLE Handle;
    PVOID CpuAddress;
    PHYSICAL_ADDRESS SystemPhysicalAddress;
    SIZE_T Bytes;
} TG_GPU_PRIVATE_MEMORY;

/* WDDM 2.4 allocation callbacks track private GPU-visible memory and its
 * OS IOMMU mapping lifetime. The T214 bus-address mapping still belongs to
 * the platform backend: SystemPhysicalAddress is not a GPU-VA or a license
 * to bypass Tegra's SMMU. The CPU mapping is uncached; the GPU PTE cache
 * policy is configured separately.
 * The caller supplies inclusive physical allocation bounds. Zero-initialize
 * Memory before its first allocation.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS TgGpuAllocatePrivateMemory(const DXGKRNL_INTERFACE *Dxgk,
    SIZE_T Bytes, UINT64 LowestAddress, UINT64 HighestAddress,
    TG_GPU_PRIVATE_MEMORY *Memory);

/* The same for memory which the CPU fills for the GPU: commands, contexts and
 * page tables. Its mapping is write-combined, thus uncached as well, but the
 * CPU may gather stores and fetch a whole line for loads, where noncached
 * memory can mean a bus access for each of them. If that is switched off or
 * refused, the memory is noncached as from the function above.
 * The stores may become visible late and in any order. Everything must be
 * complete before the GPU is told to look: TgGpuDataSyncBarrier(), which every
 * register write implies.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS TgGpuAllocateCommandMemory(const DXGKRNL_INTERFACE *Dxgk,
    SIZE_T Bytes, UINT64 LowestAddress, UINT64 HighestAddress,
    TG_GPU_PRIVATE_MEMORY *Memory);
/* For the allocations to come. Allowed until something else is said. */
void TgGpuAllowWriteCombinedMemory(BOOLEAN Allowed);
/* What became of them since then: 0 none has been asked for as write-combined,
 * 1 all are, 2 at least one is noncached because the system refused. */
ULONG TgGpuWriteCombinedMemoryRoute(void);

/* The adapter must retire all GPU references and remove GPU mappings first.
 * On a failed free, preserve the handle so cleanup can be retried.
 */
_IRQL_requires_(PASSIVE_LEVEL)
NTSTATUS TgGpuFreePrivateMemory(const DXGKRNL_INTERFACE *Dxgk,
                                TG_GPU_PRIVATE_MEMORY *Memory);

#endif
