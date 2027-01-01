/* SPDX-License-Identifier: MIT
 *
 * The user-mode driver callbacks of WDDM 2 which the tgd3d sources and their
 * contract tests use, for host builds. Member names and documented values are
 * the public ones, the rest is left out. See host_windows.h for what these
 * files are not.
 */
#ifndef TGD3D_HOST_D3DUMDDI_H
#define TGD3D_HOST_D3DUMDDI_H

#include "host_windows.h"

using D3DKMT_HANDLE = UINT;
using D3DGPU_VIRTUAL_ADDRESS = UINT64;
using D3DGPU_SIZE_T = UINT64;

#define D3DDDIERR_OUTOFVIDEOMEMORY HOST_HRESULT(0x8876017Cu)
#define D3DDDIERR_WASSTILLDRAWING HOST_HRESULT(0x8876021Cu)
#define D3DDDIERR_DEVICEREMOVED HOST_HRESULT(0x88760870u)
#define D3DDDIERR_INCOMPATIBLEPRIVATEFORMAT HOST_HRESULT(0x88760877u)

enum D3DDDIFORMAT : int {
   D3DDDIFMT_UNKNOWN = 0, D3DDDIFMT_A8R8G8B8 = 21, D3DDDIFMT_X8R8G8B8 = 22, D3DDDIFMT_R5G6B5 = 23, D3DDDIFMT_X1R5G5B5 = 24,
   D3DDDIFMT_A1R5G5B5 = 25, D3DDDIFMT_A4R4G4B4 = 26, D3DDDIFMT_A8 = 28, D3DDDIFMT_X4R4G4B4 = 30,
   D3DDDIFMT_A2B10G10R10 = 31, D3DDDIFMT_A8B8G8R8 = 32, D3DDDIFMT_X8B8G8R8 = 33, D3DDDIFMT_G16R16 = 34,
   D3DDDIFMT_A2R10G10B10 = 35, D3DDDIFMT_A16B16G16R16 = 36, D3DDDIFMT_L8 = 50, D3DDDIFMT_A8L8 = 51,
   D3DDDIFMT_V8U8 = 60, D3DDDIFMT_Q8W8V8U8 = 63, D3DDDIFMT_V16U16 = 64, D3DDDIFMT_L16 = 81,
   D3DDDIFMT_D16_LOCKABLE = 70, D3DDDIFMT_D32 = 71, D3DDDIFMT_D24S8 = 75, D3DDDIFMT_D24X8 = 77, D3DDDIFMT_D16 = 80,
   D3DDDIFMT_D32F_LOCKABLE = 82, D3DDDIFMT_VERTEXDATA = 100, D3DDDIFMT_INDEX16 = 101, D3DDDIFMT_INDEX32 = 102,
   D3DDDIFMT_Q16W16V16U16 = 110, D3DDDIFMT_R16F = 111, D3DDDIFMT_G16R16F = 112, D3DDDIFMT_A16B16G16R16F = 113,
   D3DDDIFMT_R32F = 114, D3DDDIFMT_G32R32F = 115, D3DDDIFMT_A32B32G32R32F = 116,
   D3DDDIFMT_DXT1 = 0x31545844, D3DDDIFMT_DXT2 = 0x32545844, D3DDDIFMT_DXT3 = 0x33545844,
   D3DDDIFMT_DXT4 = 0x34545844, D3DDDIFMT_DXT5 = 0x35545844,
};
enum D3DDDI_ROTATION : int { D3DDDI_ROTATION_IDENTITY = 1, D3DDDI_ROTATION_90, D3DDDI_ROTATION_180, D3DDDI_ROTATION_270 };

/* Allocations */
struct D3DDDI_OPENALLOCATIONINFO { D3DKMT_HANDLE hAllocation; const void *pPrivateDriverData; UINT PrivateDriverDataSize; };
struct D3DDDI_OPENALLOCATIONINFO2 {
   D3DKMT_HANDLE hAllocation; const void *pPrivateDriverData; UINT PrivateDriverDataSize; D3DGPU_VIRTUAL_ADDRESS GpuVirtualAddress;
};
struct D3DDDI_ALLOCATIONINFO2 {
   D3DKMT_HANDLE hAllocation; HANDLE hSection; void *pPrivateDriverData; UINT PrivateDriverDataSize; UINT VidPnSourceId;
   struct { UINT Primary : 1, Stereo : 1, OverridePriority : 1, Reserved : 29; } Flags;
   D3DGPU_VIRTUAL_ADDRESS GpuVirtualAddress; UINT Priority;
};
struct D3DDDICB_ALLOCATE {
   const void *pPrivateDriverData; UINT PrivateDriverDataSize; HANDLE hResource; D3DKMT_HANDLE hKMResource;
   UINT NumAllocations; D3DDDI_ALLOCATIONINFO2 *pAllocationInfo2;
};
struct D3DDDICB_DEALLOCATE { HANDLE hResource; UINT NumAllocations; const D3DKMT_HANDLE *HandleList; };
struct D3DDDICB_DEALLOCATE2 {
   HANDLE hResource; UINT NumAllocations; const D3DKMT_HANDLE *HandleList;
   union { struct { UINT AssumeNotInUse : 1, SynchronousDestroy : 1, Reserved : 30; }; UINT Value; } Flags;
};
struct D3DDDICB_SETPRIORITY { HANDLE hResource; UINT NumAllocations; const D3DKMT_HANDLE *HandleList; const UINT *pPriorities; };
enum D3DDDI_RESIDENCYSTATUS : int {
   D3DDDI_RESIDENCYSTATUS_RESIDENTINGPUMEMORY = 1, D3DDDI_RESIDENCYSTATUS_RESIDENTINSHAREDMEMORY, D3DDDI_RESIDENCYSTATUS_NOTRESIDENT,
};
struct D3DDDICB_QUERYRESIDENCY {
   HANDLE hResource; UINT NumAllocations; const D3DKMT_HANDLE *HandleList; D3DDDI_RESIDENCYSTATUS *pResidencyStatus;
};

/* Residency and mapping */
enum D3DDDI_PAGINGQUEUE_PRIORITY : int {
   D3DDDI_PAGINGQUEUE_PRIORITY_BELOW_NORMAL = -1, D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL = 0, D3DDDI_PAGINGQUEUE_PRIORITY_ABOVE_NORMAL = 1,
};
struct D3DDDICB_CREATEPAGINGQUEUE {
   D3DDDI_PAGINGQUEUE_PRIORITY Priority; D3DKMT_HANDLE hPagingQueue, hSyncObject; void *FenceValueCPUVirtualAddress;
   UINT PhysicalAdapterIndex;
};
struct D3DDDI_DESTROYPAGINGQUEUE { D3DKMT_HANDLE hPagingQueue; };
struct D3DDDI_MAKERESIDENT {
   D3DKMT_HANDLE hPagingQueue; UINT NumAllocations; const D3DKMT_HANDLE *AllocationList; const UINT *PriorityList;
   union { struct { UINT CantTrimFurther : 1, MustSucceed : 1, Reserved : 30; }; UINT Value; } Flags;
   UINT64 PagingFenceValue, NumBytesToTrim;
};
struct D3DDDICB_EVICT {
   UINT NumAllocations; const D3DKMT_HANDLE *AllocationList;
   union { struct { UINT EvictOnlyIfNecessary : 1, NotWrittenTo : 1, Reserved : 30; }; UINT Value; } Flags;
   UINT64 NumBytesToTrim;
};
enum D3DDDIGPUVIRTUALADDRESS_RESERVATION_TYPE : int { D3DDDIGPUVIRTUALADDRESS_RESERVE_NO_ACCESS };
struct D3DDDI_RESERVEGPUVIRTUALADDRESS {
   union { D3DKMT_HANDLE hPagingQueue, hAdapter; };
   D3DGPU_VIRTUAL_ADDRESS BaseAddress, MinimumAddress, MaximumAddress; D3DGPU_SIZE_T Size;
   union { D3DDDIGPUVIRTUALADDRESS_RESERVATION_TYPE ReservationType; UINT Reserved0; };
   union { UINT64 DriverProtection, Reserved1; };
   D3DGPU_VIRTUAL_ADDRESS VirtualAddress;
   union { UINT64 PagingFenceValue, Reserved2; };
};
struct D3DDDI_MAPGPUVIRTUALADDRESS {
   D3DKMT_HANDLE hPagingQueue; D3DGPU_VIRTUAL_ADDRESS BaseAddress, MinimumAddress, MaximumAddress;
   D3DKMT_HANDLE hAllocation; D3DGPU_SIZE_T OffsetInPages, SizeInPages;
   union { struct { UINT64 Write : 1, Execute : 1, Zero : 1, NoAccess : 1, SystemUseOnly : 1, Reserved : 59; }; UINT64 Value; } Protection;
   UINT64 DriverProtection; UINT Reserved0; UINT64 Reserved1;
   D3DGPU_VIRTUAL_ADDRESS VirtualAddress; UINT64 PagingFenceValue;
};
struct D3DDDICB_FREEGPUVIRTUALADDRESS { D3DGPU_VIRTUAL_ADDRESS BaseAddress; D3DGPU_SIZE_T Size; };
struct D3DDDICB_LOCK2 { D3DKMT_HANDLE hAllocation; struct { UINT Value; } Flags; void *pData; };
struct D3DDDICB_UNLOCK2 { D3DKMT_HANDLE hAllocation; };
enum D3DDDI_OFFER_PRIORITY : int { D3DDDI_OFFER_PRIORITY_NONE, D3DDDI_OFFER_PRIORITY_LOW, D3DDDI_OFFER_PRIORITY_NORMAL, D3DDDI_OFFER_PRIORITY_HIGH };
struct D3DDDICB_OFFERALLOCATIONS {
   HANDLE *pResources; const D3DKMT_HANDLE *HandleList; UINT NumAllocations; D3DDDI_OFFER_PRIORITY Priority; struct { UINT Value; } Flags;
};
struct D3DDDICB_RECLAIMALLOCATIONS2 {
   D3DKMT_HANDLE PagingQueue; UINT NumAllocations; HANDLE *pResources; const D3DKMT_HANDLE *HandleList; BOOL *pDiscarded;
   UINT64 PagingFenceValue;
};

/* Synchronization */
enum D3DDDI_SYNCHRONIZATIONOBJECT_TYPE : int { D3DDDI_MONITORED_FENCE = 5 };
#define D3DDDI_SYNC_OBJECT_ALL_ACCESS 0x1f0003u
struct D3DDDI_SYNCHRONIZATIONOBJECTINFO2 {
   D3DDDI_SYNCHRONIZATIONOBJECT_TYPE Type;
   struct { UINT Shared : 1, NtSecuritySharing : 1, Reserved : 30; } Flags;
   struct { UINT64 InitialFenceValue; void *FenceValueCPUVirtualAddress; UINT64 FenceValueGPUVirtualAddress; UINT EngineAffinity; } MonitoredFence;
};
struct D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 { HANDLE hContext; D3DDDI_SYNCHRONIZATIONOBJECTINFO2 Info; D3DKMT_HANDLE hSyncObject; };
struct D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT { D3DKMT_HANDLE hSyncObject; };
struct D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU {
   HANDLE hContext; UINT ObjectCount; const D3DKMT_HANDLE *ObjectHandleArray; const UINT64 *MonitoredFenceValueArray;
};
struct D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU {
   HANDLE hContext; UINT ObjectCount; const D3DKMT_HANDLE *ObjectHandleArray; const UINT64 *MonitoredFenceValueArray;
};
struct D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU {
   UINT ObjectCount; const D3DKMT_HANDLE *ObjectHandleArray; const UINT64 *FenceValueArray; HANDLE hAsyncEvent; struct { UINT Value; } Flags;
};
struct D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU {
   UINT ObjectCount; const D3DKMT_HANDLE *ObjectHandleArray; const UINT64 *FenceValueArray; struct { UINT Value; } Flags;
};

/* Contexts and command submission */
#define D3DDDI_MAX_BROADCAST_CONTEXT 64
#define D3DDDI_MAX_WRITTEN_PRIMARIES 16
struct D3DDDICB_CREATECONTEXTVIRTUAL {
   UINT NodeOrdinal, EngineAffinity; struct { UINT Value; } Flags; void *pPrivateDriverData; UINT PrivateDriverDataSize; HANDLE hContext;
};
struct D3DDDICB_DESTROYCONTEXT { HANDLE hContext; };
struct D3DDDICB_SUBMITCOMMAND {
   D3DGPU_VIRTUAL_ADDRESS Commands; UINT CommandLength; struct { UINT Value; } Flags;
   UINT BroadcastContextCount; HANDLE BroadcastContext[D3DDDI_MAX_BROADCAST_CONTEXT];
   void *pPrivateDriverData; UINT PrivateDriverDataSize;
   UINT NumPrimaries; D3DKMT_HANDLE WrittenPrimaries[D3DDDI_MAX_WRITTEN_PRIMARIES];
   UINT NumHistoryBuffers; D3DKMT_HANDLE *HistoryBufferArray; UINT RenderCBSequence, Reserved;
};

/* Display */
struct D3DDDICB_SETDISPLAYMODE { D3DKMT_HANDLE hPrimaryAllocation; UINT PrivateDriverFormatAttribute; };
struct D3DDDICB_SETDISPLAYPRIVATEDRIVERFORMAT { UINT VidPnSourceId, PrivateDriverFormatAttribute; };
struct D3DDDICB_QUERYADAPTERINFO { void *pPrivateDriverData; UINT PrivateDriverDataSize; };

struct D3DDDICB_PRESENT {
   D3DKMT_HANDLE hSrcAllocation, hDstAllocation; HANDLE hContext;
   UINT BroadcastContextCount; HANDLE BroadcastContext[D3DDDI_MAX_BROADCAST_CONTEXT];
};

struct D3DDDI_DEVICECALLBACKS {
#define HOST_CALLBACK(name, args) HRESULT (APIENTRY *name)(HANDLE, args *);
   HOST_CALLBACK(pfnPresentCb, D3DDDICB_PRESENT)
   HOST_CALLBACK(pfnRenderCb, struct D3DDDICB_RENDER)
   HOST_CALLBACK(pfnAllocateCb, D3DDDICB_ALLOCATE)
   HOST_CALLBACK(pfnDeallocateCb, const D3DDDICB_DEALLOCATE)
   HOST_CALLBACK(pfnDeallocate2Cb, const D3DDDICB_DEALLOCATE2)
   HOST_CALLBACK(pfnSetPriorityCb, D3DDDICB_SETPRIORITY)
   HOST_CALLBACK(pfnQueryResidencyCb, const D3DDDICB_QUERYRESIDENCY)
   HOST_CALLBACK(pfnSetDisplayModeCb, D3DDDICB_SETDISPLAYMODE)
   HOST_CALLBACK(pfnSetDisplayPrivateDriverFormatCb, const D3DDDICB_SETDISPLAYPRIVATEDRIVERFORMAT)
   HOST_CALLBACK(pfnCreateContextVirtualCb, D3DDDICB_CREATECONTEXTVIRTUAL)
   HOST_CALLBACK(pfnDestroyContextCb, const D3DDDICB_DESTROYCONTEXT)
   HOST_CALLBACK(pfnSubmitCommandCb, const D3DDDICB_SUBMITCOMMAND)
   HOST_CALLBACK(pfnCreateSynchronizationObject2Cb, D3DDDICB_CREATESYNCHRONIZATIONOBJECT2)
   HOST_CALLBACK(pfnDestroySynchronizationObjectCb, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT)
   HOST_CALLBACK(pfnWaitForSynchronizationObjectFromCpuCb, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU)
   HOST_CALLBACK(pfnSignalSynchronizationObjectFromCpuCb, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMCPU)
   HOST_CALLBACK(pfnWaitForSynchronizationObjectFromGpuCb, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU)
   HOST_CALLBACK(pfnSignalSynchronizationObjectFromGpuCb, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU)
   HOST_CALLBACK(pfnCreatePagingQueueCb, D3DDDICB_CREATEPAGINGQUEUE)
   HOST_CALLBACK(pfnDestroyPagingQueueCb, const D3DDDI_DESTROYPAGINGQUEUE)
   HOST_CALLBACK(pfnMakeResidentCb, D3DDDI_MAKERESIDENT)
   HOST_CALLBACK(pfnEvictCb, D3DDDICB_EVICT)
   HOST_CALLBACK(pfnReserveGpuVirtualAddressCb, D3DDDI_RESERVEGPUVIRTUALADDRESS)
   HOST_CALLBACK(pfnMapGpuVirtualAddressCb, D3DDDI_MAPGPUVIRTUALADDRESS)
   HOST_CALLBACK(pfnFreeGpuVirtualAddressCb, const D3DDDICB_FREEGPUVIRTUALADDRESS)
   HOST_CALLBACK(pfnLock2Cb, D3DDDICB_LOCK2)
   HOST_CALLBACK(pfnUnlock2Cb, const D3DDDICB_UNLOCK2)
   HOST_CALLBACK(pfnOfferAllocationsCb, const D3DDDICB_OFFERALLOCATIONS)
   HOST_CALLBACK(pfnReclaimAllocations2Cb, D3DDDICB_RECLAIMALLOCATIONS2)
   HRESULT (APIENTRY CALLBACK *pfnSetAsyncCallbacksCb)(HANDLE, BOOL);
   HOST_CALLBACK(pfnGetResourcePresentPrivateDriverDataCb, void) /* A newer runtime's tail, which the driver must not read. */
#undef HOST_CALLBACK
};
using PFND3DDDI_ALLOCATECB = decltype(D3DDDI_DEVICECALLBACKS::pfnAllocateCb);
using PFND3DDDI_RECLAIMALLOCATIONS2CB = decltype(D3DDDI_DEVICECALLBACKS::pfnReclaimAllocations2Cb);
using PFND3DDDI_SETASYNCCALLBACKSCB = decltype(D3DDDI_DEVICECALLBACKS::pfnSetAsyncCallbacksCb);
struct D3DDDI_ADAPTERCALLBACKS { HRESULT (APIENTRY *pfnQueryAdapterInfoCb)(HANDLE, const D3DDDICB_QUERYADAPTERINFO *); };
struct D3DDDIARG_CREATEDEVICE;

#endif
