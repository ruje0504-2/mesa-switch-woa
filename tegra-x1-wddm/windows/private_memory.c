/* SPDX-License-Identifier: MIT */
#include "private_memory.h"
#include "../core/gm20b_mmu.h"

static volatile LONG write_combined_allowed = TRUE, write_combined_route;

void
TgGpuAllowWriteCombinedMemory(BOOLEAN Allowed)
{
    InterlockedExchange(&write_combined_allowed, Allowed != FALSE);
    InterlockedExchange(&write_combined_route, 0);
}

ULONG
TgGpuWriteCombinedMemoryRoute(void)
{
    return (ULONG)ReadNoFence(&write_combined_route);
}

static NTSTATUS
allocate(const DXGKRNL_INTERFACE *Dxgk, SIZE_T Bytes,
    UINT64 LowestAddress, UINT64 HighestAddress, DXGK_MEMORY_CACHING_TYPE Type,
    TG_GPU_PRIVATE_MEMORY *Memory)
{
    DXGKARGCB_ALLOCATECONTIGUOUSMEMORY args = {0};
    NTSTATUS status;
    PAGED_CODE();
    if (!Dxgk || !Bytes || (Bytes & (PAGE_SIZE - 1)) || !Memory ||
        LowestAddress > HighestAddress || HighestAddress >= TG_GPU_VA_LIMIT ||
        Bytes - 1 > HighestAddress - LowestAddress)
        return STATUS_INVALID_PARAMETER;
    if (Memory->Handle)
        return STATUS_INVALID_DEVICE_STATE;
    if (Dxgk->Version < DXGKDDI_INTERFACE_VERSION_WDDM2_4 ||
        !Dxgk->DxgkCbAllocateContiguousMemory || !Dxgk->DxgkCbFreeContiguousMemory)
        return STATUS_NOT_SUPPORTED;

    args.NumberOfBytes = Bytes;
    args.LowestAcceptableAddress.QuadPart = (LONGLONG)LowestAddress;
    args.HighestAcceptableAddress.QuadPart = (LONGLONG)HighestAddress;
    args.CacheType = Type;
    status = Dxgk->DxgkCbAllocateContiguousMemory(Dxgk->DeviceHandle, &args);
    if (!NT_SUCCESS(status))
        return status;
    Memory->Handle = args.hMemoryHandle;
    Memory->CpuAddress = args.pMemory;
    Memory->SystemPhysicalAddress = MmGetPhysicalAddress(args.pMemory);
    Memory->Bytes = Bytes;
    RtlZeroMemory(Memory->CpuAddress, Bytes);
    KeMemoryBarrier();
    return STATUS_SUCCESS;
}

NTSTATUS
TgGpuAllocatePrivateMemory(const DXGKRNL_INTERFACE *Dxgk,
    SIZE_T Bytes, UINT64 LowestAddress, UINT64 HighestAddress,
    TG_GPU_PRIVATE_MEMORY *Memory)
{
    return allocate(Dxgk, Bytes, LowestAddress, HighestAddress,
                    DXGK_MEMORY_CACHING_TYPE_NON_CACHED, Memory);
}

NTSTATUS
TgGpuAllocateCommandMemory(const DXGKRNL_INTERFACE *Dxgk,
    SIZE_T Bytes, UINT64 LowestAddress, UINT64 HighestAddress,
    TG_GPU_PRIVATE_MEMORY *Memory)
{
    const BOOLEAN wanted = ReadNoFence(&write_combined_allowed) != FALSE;
    NTSTATUS status;
    if (wanted) {
        status = allocate(Dxgk, Bytes, LowestAddress, HighestAddress,
            DXGK_MEMORY_CACHING_TYPE_WRITE_COMBINED, Memory);
        if (NT_SUCCESS(status)) {
            InterlockedCompareExchange(&write_combined_route, 1, 0);
            return status;
        }
        /* No status is documented for a type which is not to be had. Whatever
         * it is, the driver must work where it did without. */
    }
    status = TgGpuAllocatePrivateMemory(Dxgk, Bytes, LowestAddress, HighestAddress, Memory);
    if (wanted && NT_SUCCESS(status))
        InterlockedExchange(&write_combined_route, 2);
    return status;
}

NTSTATUS
TgGpuFreePrivateMemory(const DXGKRNL_INTERFACE *Dxgk, TG_GPU_PRIVATE_MEMORY *Memory)
{
    DXGKARGCB_FREECONTIGUOUSMEMORY args;
    NTSTATUS status;
    PAGED_CODE();
    if (!Dxgk || !Memory) return STATUS_INVALID_PARAMETER;
    if (!Memory->Handle)
        return STATUS_SUCCESS;
    if (!Dxgk->DxgkCbFreeContiguousMemory) return STATUS_NOT_SUPPORTED;
    args.hMemoryHandle = Memory->Handle;
    status = Dxgk->DxgkCbFreeContiguousMemory(Dxgk->DeviceHandle, &args);
    if (NT_SUCCESS(status))
        RtlZeroMemory(Memory, sizeof(*Memory));
    return status;
}
