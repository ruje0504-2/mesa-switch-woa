/* SPDX-License-Identifier: MIT
 * The worker loop and the platform requests it makes between packets, against
 * a slow or hung provider and against a stop, reset, shutdown or suspend.
 * test_worker_platform_stall.py compiles the whole windows/worker.c and
 * windows/dvfs.c, the submit, preempt and service functions sliced from
 * windows/work_queue.c and platform/t214_clock.c into this file.
 *
 * Time is virtual and everything runs on one thread. A wait, a platform
 * request or a register delay advances the clock, and scripted DDI calls that
 * became due run at that point as another processor would. A call can also be
 * injected before or after every lock, event, clock read and request of the
 * worker, one run per position. Results do not depend on the host.
 *
 * Substituted: the NT dispatcher, threads and registry, Dxgkrnl, the engine
 * and channel functions of context.c and submit_worker.c, the completion
 * interrupt with its ISR and DPC, GPU registers, the PMIC and the provider
 * behind platform_io.c. Packet, request, timer and interrupt times are inputs
 * of the scenarios, not measurements. Not a Windows kernel, GPU, PMIC or
 * device test.
 *
 * TG_EXPECT_BASELINE selects the expectations for a revision before the fix,
 * so the defects are shown, not assumed. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "t214_clock.h"
#include "pmic.h"
#include "submission.h"

#ifndef TG_EXPECT_BASELINE
#define TG_EXPECT_BASELINE 0
#endif

typedef int32_t NTSTATUS,LONG,INT32;typedef uint32_t ULONG,UINT,UINT32;typedef uint64_t UINT64,ULONGLONG;
typedef int64_t LONGLONG;typedef uint16_t USHORT;typedef uint8_t UCHAR,UINT8;typedef uintptr_t ULONG_PTR;
typedef int BOOLEAN,KIRQL,KWAIT_REASON,KPROCESSOR_MODE,WAIT_TYPE,EVENT_TYPE,KPRIORITY,KSPIN_LOCK;
typedef void VOID,*PVOID,*HANDLE,*PFILE_OBJECT,*PDEVICE_OBJECT,*PCLIENT_ID;
typedef HANDLE *PHANDLE;typedef size_t SIZE_T;typedef wchar_t WCHAR;typedef WCHAR *PWSTR;typedef const WCHAR *PCWSTR;
typedef void *PEXT_CALLBACK,*PEXT_SET_PARAMETERS,*PEXT_CANCEL_PARAMETERS,*PEXT_DELETE_PARAMETERS;
typedef struct { int unused; } EX_RUNDOWN_REF,TG_GPU_RESOURCES,TG_GPU_ROOT_TABLE,KWAIT_BLOCK,*PKWAIT_BLOCK;
typedef struct { LONGLONG QuadPart; } LARGE_INTEGER,*PLARGE_INTEGER;
typedef struct { int kind,signaled,manual,depth,owner;LONGLONG due; } OBJECT,KMUTEX,KEVENT,*PKMUTEX,*PKEVENT,*PRKEVENT,*PEX_TIMER;
typedef struct { ULONG Attributes; } OBJECT_ATTRIBUTES,*POBJECT_ATTRIBUTES;
typedef struct { USHORT Length,MaximumLength;PWSTR Buffer; } UNICODE_STRING;
typedef struct { ULONG TitleIndex,Type,DataLength;UCHAR Data[1]; } KEY_VALUE_PARTIAL_INFORMATION;
typedef struct _LIST_ENTRY { struct _LIST_ENTRY *Flink,*Blink; } LIST_ENTRY;
typedef void (*PKSTART_ROUTINE)(void *);
#define TRUE 1
#define FALSE 0
#define _IRQL_requires_max_(x)
#define _IRQL_requires_(x)
#define Executive 0
#define KernelMode 0
#define WaitAny 0
#define THREAD_WAIT_OBJECTS 3
#define NotificationEvent 0
#define SynchronizationEvent 1
#define IO_NO_INCREMENT 0
#define SYNCHRONIZE 1
#define OBJ_KERNEL_HANDLE 2
#define OBJ_CASE_INSENSITIVE 4
#define KEY_QUERY_VALUE 1
#define KeyValuePartialInformation 2
#define REG_DWORD 4
#define EX_TIMER_HIGH_RESOLUTION 1
#define POOL_FLAG_NON_PAGED 64
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_WAIT_0 ((NTSTATUS)0)
#define STATUS_ABANDONED_WAIT_0 ((NTSTATUS)0x80)
#define STATUS_TIMEOUT ((NTSTATUS)0x102)
#define STATUS_PENDING ((NTSTATUS)0x103)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xc0000010)
#define STATUS_NO_MEMORY ((NTSTATUS)0xc0000017)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xc0000022)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xc0000034)
#define STATUS_REVISION_MISMATCH ((NTSTATUS)0xc0000059)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xc000009c)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xc00000b5)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bb)
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120)
#define STATUS_INVALID_ADDRESS ((NTSTATUS)0xc0000141)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define STATUS_DEVICE_PROTOCOL_ERROR ((NTSTATUS)0xc0000186)
#define STATUS_RETRY ((NTSTATUS)0xc000022d)
#define NT_SUCCESS(x) ((NTSTATUS)(x)>=0)
#define PAGED_CODE() ((void)0)
#define TYPE_ALIGNMENT(t) _Alignof(t)
#define CONTAINING_RECORD(a,t,f) ((t *)((char *)(a)-offsetof(t,f)))
#define InitializeObjectAttributes(a,b,c,d,e) ((void)(b),(a)->Attributes=(c))
#define RtlZeroMemory(p,n) memset(p,0,n)
#define RtlCopyMemory(d,s,n) memcpy(d,s,n)

/* ---- Virtual time, scripted calls and injection ---- */
#define US(n) ((LONGLONG)(n)*10)
#define MS(n) US((LONGLONG)(n)*1000)
#define NEVER INT64_MAX
#define START MS(1000000)
typedef void (*CALL)(LONGLONG);
static LONGLONG now;
static int actor;      /* 0: the worker, 1: another processor, or a DDI before the worker runs */
static int spin_depth;
static BOOLEAN driving; /* the worker thread is being executed */
static struct { LONGLONG at,arg;CALL call; } script[512];
static unsigned scripted;
static CALL inject;
static unsigned points,inject_at;
static LONGLONG inject_from,inject_until;

static void at(LONGLONG when,CALL call,LONGLONG arg)
{
    unsigned i=scripted++;
    assert(scripted<=sizeof(script)/sizeof(script[0]) && when>=now);
    for(;i && script[i-1].at>when;--i)script[i]=script[i-1];
    script[i].at=when;script[i].call=call;script[i].arg=arg;
}
static void elsewhere(CALL call,LONGLONG arg)
{
    assert(!actor && !spin_depth);
    actor=1;call(arg);assert(!spin_depth);actor=0;
}
static void advance(LONGLONG until)
{
    assert(until>=now && !spin_depth);
    while(driving && !actor && scripted && script[0].at<=until) {
        CALL call=script[0].call;LONGLONG arg=script[0].arg;
        if(script[0].at>now)now=script[0].at;
        memmove(script,script+1,--scripted*sizeof(script[0]));
        elsewhere(call,arg);
    }
    if(until>now)now=until;
}
static LONGLONG later(LONGLONG a,LONGLONG b){return a>b?a:b;}
/* One position at which another processor can get in. */
static void point(void)
{
    if(!inject || !driving || actor || spin_depth || now<inject_from || now>=inject_until)return;
    if(++points==inject_at)elsewhere(inject,0);
}

/* ---- NT substitutes ---- */
static LARGE_INTEGER KeQueryPerformanceCounter(PLARGE_INTEGER frequency)
{
    point();if(frequency)frequency->QuadPart=10000000;
    return (LARGE_INTEGER){now};
}
static KIRQL acquire(KSPIN_LOCK *lock){point();assert(!*lock);*lock=1;++spin_depth;return 0;}
#define KeAcquireSpinLock(lock,irql) (*(irql)=acquire(lock))
static void KeReleaseSpinLock(KSPIN_LOCK *lock,KIRQL old)
{assert(!old && *lock && spin_depth);*lock=0;--spin_depth;point();}
#define KeInitializeSpinLock(lock) (*(lock)=0)
static LONG InterlockedExchange(volatile LONG *p,LONG value){point();LONG old=*p;*p=value;point();return old;}
static LONG InterlockedCompareExchange(volatile LONG *p,LONG value,LONG compare)
{point();LONG old=*p;if(old==compare)*p=value;return old;}
static BOOLEAN IsListEmpty(const LIST_ENTRY *h){return h->Flink==h;}
static void InitializeListHead(LIST_ENTRY *h){h->Flink=h->Blink=h;}
static void InsertHeadList(LIST_ENTRY *h,LIST_ENTRY *e){e->Flink=h->Flink;e->Blink=h;h->Flink->Blink=e;h->Flink=e;}
static void InsertTailList(LIST_ENTRY *h,LIST_ENTRY *e){e->Flink=h;e->Blink=h->Blink;h->Blink->Flink=e;h->Blink=e;}
static BOOLEAN RemoveEntryList(LIST_ENTRY *e){e->Blink->Flink=e->Flink;e->Flink->Blink=e->Blink;return e->Flink==e->Blink;}
static LIST_ENTRY *RemoveHeadList(LIST_ENTRY *h){LIST_ENTRY *e=h->Flink;(void)RemoveEntryList(e);return e;}
static void KeInitializeEvent(PKEVENT e,EVENT_TYPE type,BOOLEAN state)
{*e=(OBJECT){.kind=1,.manual=type==NotificationEvent,.signaled=state};}
static void KeInitializeMutex(PKMUTEX m,ULONG level){assert(!level);*m=(OBJECT){.kind=2};}
static LONG KeSetEvent(PKEVENT e,KPRIORITY priority,BOOLEAN wait)
{assert(e->kind==1 && !priority && !wait);point();LONG old=e->signaled;e->signaled=1;point();return old;}
static void KeClearEvent(PKEVENT e){point();e->signaled=0;point();}
static LONG KeReadStateEvent(PKEVENT e){point();return e->signaled;}
static LONG KeReleaseMutex(PKMUTEX m,BOOLEAN wait)
{assert(!wait && m->kind==2 && m->depth && m->owner==actor);--m->depth;point();return 0;}
static int take(OBJECT *o)
{
    if(o->kind==1){if(!o->signaled)return 0;if(!o->manual)o->signaled=0;return 1;}
    if(o->kind==3){if(!o->signaled || now<o->due)return 0;o->signaled=0;return 1;}
    assert(o->kind==2);
    if(o->depth && o->owner!=actor)return 0;
    o->owner=actor;++o->depth;return 1;
}
static NTSTATUS KeWaitForMultipleObjects(ULONG n,PVOID *objects,WAIT_TYPE type,KWAIT_REASON reason,
    KPROCESSOR_MODE mode,BOOLEAN alertable,PLARGE_INTEGER timeout,PKWAIT_BLOCK blocks)
{
    static LONGLONG last;static unsigned repeated;
    assert(n && n<=4 && type==WaitAny && !reason && !mode && !alertable && !spin_depth);
    assert((blocks!=NULL)==(n>THREAD_WAIT_OBJECTS));
    LONGLONG end=timeout?now-timeout->QuadPart:NEVER;
    repeated=now==last?repeated+1:0;last=now;
    assert(repeated<400); /* a loop that makes no progress in time */
    point();
    for(;;) {
        LONGLONG next=end;
        for(ULONG i=0;i<n;++i) {
            OBJECT *o=objects[i];
            if(take(o))return STATUS_WAIT_0+(NTSTATUS)i;
            if(o->kind==3 && o->signaled && o->due<next)next=o->due;
        }
        if(now>=end)return STATUS_TIMEOUT;
        assert(!actor); /* a scripted DDI never has to block */
        if(scripted && script[0].at<next)next=script[0].at>now?script[0].at:now; /* due during attach: now */
        assert(next!=NEVER);
        advance(next);
    }
}
static NTSTATUS KeWaitForSingleObject(PVOID object,KWAIT_REASON reason,KPROCESSOR_MODE mode,BOOLEAN alertable,
    PLARGE_INTEGER timeout)
{return KeWaitForMultipleObjects(1,&object,WaitAny,reason,mode,alertable,timeout,NULL);}
static OBJECT poll_timer;
static LONGLONG (*timer_lateness)(void); /* none if NULL */
static PEX_TIMER ExAllocateTimer(PEXT_CALLBACK callback,PVOID context,ULONG flags)
{assert(!callback && !context && flags==EX_TIMER_HIGH_RESOLUTION);poll_timer=(OBJECT){.kind=3};return &poll_timer;}
static BOOLEAN ExSetTimer(PEX_TIMER t,LONGLONG due,LONGLONG period,PEXT_SET_PARAMETERS p)
{
    assert(t==&poll_timer && due<0 && !period && !p);
    t->due=now-due+(timer_lateness?timer_lateness():0);t->signaled=1;return FALSE;
}
static BOOLEAN ExCancelTimer(PEX_TIMER t,PEXT_CANCEL_PARAMETERS p){assert(t==&poll_timer && !p);t->signaled=0;return TRUE;}
static BOOLEAN ExDeleteTimer(PEX_TIMER t,BOOLEAN cancel,BOOLEAN wait,PEXT_DELETE_PARAMETERS p)
{assert(t==&poll_timer && cancel && wait && !p);t->kind=0;return FALSE;}
static PVOID ExAllocatePool2(int flags,SIZE_T bytes,ULONG tag){(void)tag;assert(flags==POOL_FLAG_NON_PAGED);return calloc(1,bytes);}
static void ExFreePoolWithTag(PVOID p,ULONG tag){(void)tag;free(p);}
static void ExInitializeRundownProtection(EX_RUNDOWN_REF *r){(void)r;}

static struct { PKSTART_ROUTINE routine;PVOID context;BOOLEAN exited;NTSTATUS status;LONGLONG exited_at,join_until; } thread;
static NTSTATUS PsCreateSystemThread(PHANDLE out,ULONG access,POBJECT_ATTRIBUTES attributes,HANDLE process,
    PCLIENT_ID client,PKSTART_ROUTINE routine,PVOID context)
{
    assert(access==SYNCHRONIZE && attributes->Attributes==OBJ_KERNEL_HANDLE && !process && !client);
    thread.routine=routine;thread.context=context;*out=&thread;return STATUS_SUCCESS;
}
#define LOW_REALTIME_PRIORITY 16
static PVOID KeGetCurrentThread(void){return &thread;}
static KPRIORITY KeSetPriorityThread(PVOID t,KPRIORITY priority)
{assert(t==&thread && priority==LOW_REALTIME_PRIORITY);return 8;}
static NTSTATUS PsTerminateSystemThread(NTSTATUS status)
{assert(!actor && !spin_depth);thread.exited=TRUE;thread.status=status;thread.exited_at=now;return STATUS_SUCCESS;}
/* The caller cannot block this thread: a join before the exit returns its
 * timeout at once, and the scenario compares the exit with that deadline. */
static NTSTATUS ZwWaitForSingleObject(HANDLE h,BOOLEAN alertable,PLARGE_INTEGER timeout)
{
    assert(h==&thread && !alertable && timeout && timeout->QuadPart<0);
    if(thread.exited)return STATUS_SUCCESS;
    thread.join_until=now-timeout->QuadPart;return STATUS_TIMEOUT;
}
static NTSTATUS ZwClose(HANDLE h){assert(h);return STATUS_SUCCESS;}
static ULONG registry_events;
static NTSTATUS ZwOpenKey(PHANDLE key,ULONG access,POBJECT_ATTRIBUTES attributes)
{assert(access==KEY_QUERY_VALUE && attributes->Attributes);*key=&registry_events;return STATUS_SUCCESS;}
static NTSTATUS ZwQueryValueKey(HANDLE key,UNICODE_STRING *name,int class,PVOID info,ULONG bytes,ULONG *used)
{
    KEY_VALUE_PARTIAL_INFORMATION *value=info;
    assert(key==&registry_events && class==KeyValuePartialInformation);
    if(wcscmp(name->Buffer,L"GpuPlatformEvents"))return STATUS_OBJECT_NAME_NOT_FOUND;
    assert(bytes>=offsetof(KEY_VALUE_PARTIAL_INFORMATION,Data)+sizeof(ULONG));
    value->Type=REG_DWORD;value->DataLength=sizeof(ULONG);memcpy(value->Data,&registry_events,sizeof(ULONG));
    *used=sizeof(*value);return STATUS_SUCCESS;
}

/* ---- Records. Queue, worker, DVFS and platform records are the real ones ---- */
#define TEGRA_GPU_CONTEXT_H
#define TEGRA_GPU_PAGING_BUFFER_H
#define TG_GPU_COMMAND_SNAPSHOT_H
#define TG_GPU_WINDOWS_HARDWARE_H
#define TEGRA_GPU_WINDOWS_RESOURCES_H
struct tg_gpu_command_info { bool has_qmd; };
typedef struct {
    UINT Bytes;BOOLEAN HasIndirect;
    struct { UINT64 address;UINT bytes,suffix_offset; } Indirect;
    struct tg_gpu_command_info Info;UINT Words[1];
} TG_GPU_COMMAND_SNAPSHOT;
typedef struct { UINT ContextId; } TG_GPU_CONTEXT;
typedef struct _TG_GPU_CONTEXT_WORK TG_GPU_CONTEXT_WORK;
typedef struct {
    KSPIN_LOCK Lock;
    BOOLEAN UserdBar1Ready,Stopping,RecoveryPending,Resetting,PagingOnly;
    TG_GPU_CONTEXT_WORK *Active,*Notification;
    PVOID QueueOwner,Tables;
    struct { PVOID Handle,CpuAddress;UINT Bytes; } Commands;
    struct { BOOLEAN referenced; } Channel;
    UINT LastCompletedFence,EngineQueryFence;
    UINT64 SnapshotUploads,SnapshotBytes;
    volatile LONG DiagWorkerStage;
    BOOLEAN RouteOpen; /* the completion route of fault_isr.h */
    KEVENT CompletionSignal;
} TG_GPU_CONTEXT_ENGINE;
#define TgGpuCompletionSignal(e) ((e)->RouteOpen?&(e)->CompletionSignal:NULL)
#include TG_WORK_RECORD_FRAGMENT
typedef struct {
    PVOID pDmaBufferPrivateData;HANDLE hContext;UINT64 DmaBufferVirtualAddress;
    UINT DmaBufferPrivateDataSize,DmaBufferUmdPrivateDataSize,DmaBufferSize,SubmissionFenceId,NodeOrdinal,EngineOrdinal;
    union { UINT Value;struct { UINT Paging:1,Present:1,Reserved:4,NullRendering:1,ContextSwitch:1; }; } Flags;
} DXGKARG_SUBMITCOMMANDVIRTUAL;
typedef struct { UINT PreemptionFenceId,NodeOrdinal,EngineOrdinal;struct { UINT Value; } Flags; } DXGKARG_PREEMPTCOMMAND;
typedef struct { ULONG Version; } TG_GPU_CONTEXT_EVENT;
#define C_ASSERT(x) _Static_assert(x,#x)
#include TG_EVENT_FRAGMENT
#include "dvfs.h"
struct tg_gpu_status { uint32_t target_khz,measured_khz,rail_uv,clock_result; };
typedef struct _TG_GPU_HARDWARE {
    TG_GPU_CONTEXT_ENGINE *Engine;
    struct tg_gpu_power_io Io;struct tg_gpu_power Power;struct tg_gpu_clock Clock;struct tg_gpu_status Status;
    TG_GPU_DVFS Dvfs;
    BOOLEAN Ready;
} TG_GPU_HARDWARE;
#include "platform_io.h"
#include "worker.h"
static TG_GPU_PLATFORM platform;
static TG_GPU_HARDWARE hardware;
static TG_GPU_WORK_QUEUE queue;
static TG_GPU_CONTEXT_ENGINE engine;
static TG_GPU_WORKER worker;

/* ---- GPU registers (subset of tests/test_clock.c) ---- */
static uint32_t registers[0x140000/4];
static uint32_t read_reg(void *context,uint32_t address)
{
    (void)context;
    if(address==0x7000f930)return 1659u;
    if(address==0x7000fb04)return 0u;
    if(address>=0x7000fb88 && address<=0x7000fb90)return (3u>>((address-0x7000fb88)/4))&1u;
    assert(address>=0x57000000 && address<0x57140000);
    return registers[(address-0x57000000)/4];
}
static void write_reg(void *context,uint32_t address,uint32_t value)
{
    (void)context;
    assert(address>=0x57000000 && address<0x57140000);
    /* No PLL step may overlap a packet. */
    if(address==0x57137000 || address==0x57137100)assert(!engine.Channel.referenced);
    registers[(address-0x57000000)/4]=value;
    if(address==0x57137000 && (value&1)) {
        registers[0x137014/4]|=1u<<31;registers[0x137018/4]|=20u<<24;
    }
    if(address==0x57134124 && value==0x00110320) {
        const uint32_t coeff=registers[0x137004/4];
        const uint32_t m=coeff&0xff,n=(coeff>>8)&0xff,p=(coeff>>16)&0x3f;
        assert(m==1 && p);
        registers[0x134128/4]=38400u*n/m/p/2u/48u;
    }
}
static void delay(void *context,uint32_t us){(void)context;advance(now+US(us));}

/* ---- Provider ----
 * Every request is synchronous. A hung provider answers none: each costs the
 * caller platform_io.c's one-second IRP budget and returns a timeout. */
static struct {
    ULONG policy,temp,emc_khz,vote,telemetry_ms;
    BOOLEAN legacy;                 /* no event ABI */
    LONGLONG latency,hang_from,hang_until;
    UCHAR rail;
    ULONG ack,failed,seq,reasons,reported_status;
    struct tg_gpu_platform_event in,out;
    int wait;                       /* 0 idle, 1 in flight, 2 completed */
    NTSTATUS wait_status;
} provider;
static struct { LONGLONG started,done;ULONG reg;BOOLEAN closed; } requests[4096];
static unsigned requested,after_close,under_gate,slow_on,close_on,bind_close_on,binds;
static LONGLONG closed_at;
static BOOLEAN suspended;
static void stop(LONGLONG);

static BOOLEAN hung(LONGLONG t){return t>=provider.hang_from && t<provider.hang_until;}
static NTSTATUS request(struct tg_gpu_pmic_request *op)
{
    const LONGLONG started=now;
    NTSTATUS status=STATUS_SUCCESS;
    assert((!actor || !driving) && !spin_depth && requested<sizeof(requests)/sizeof(requests[0]));
    point();
    const BOOLEAN closed=driving && !hardware.Dvfs.Configured;
    const unsigned index=requested++;
    requests[index].started=started;requests[index].reg=op->reg;requests[index].closed=closed;
    if(closed)++after_close;
    if(queue.DispatchGate.depth && queue.DispatchGate.owner==actor)++under_gate;
    const LONGLONG cost=hung(started)?MS(1000):slow_on && requested==slow_on?MS(600):provider.latency;
    if(close_on && requested==close_on)at(now+cost/2,stop,0);
    advance(started+cost);
    if(hung(started))status=STATUS_IO_TIMEOUT;
    else if(op->address==0x33) {
        assert(op->reg==0x06 || op->reg==0x23);
        if(op->write)provider.rail=(UCHAR)op->value;
        else op->value=op->reg==0x23?provider.rail:0x41;
    } else switch(op->reg) {
    case TG_GPU_PMIC_QUERY_DVFS_POLICY:op->value=provider.policy;break;
    case TG_GPU_PMIC_QUERY_TEMP:op->value=provider.temp;break;
    case TG_GPU_PMIC_QUERY_EMC_KHZ:op->value=provider.emc_khz;break;
    case TG_GPU_PMIC_QUERY_EMC_VOTE:op->value=provider.vote;break;
    case TG_GPU_PMIC_REPORT_EMC_ACK:
        /* Refused for a replaced vote. The rail must cover an accepted one. */
        if(op->value!=provider.vote){status=STATUS_DEVICE_NOT_READY;break;}
        assert(provider.rail>=TG_GPU_EMC_VOTE_CODE(op->value));
        provider.ack=op->value;break;
    case TG_GPU_PMIC_REPORT_EMC_FAILURE:provider.failed=op->value;break;
    case TG_GPU_PMIC_REPORT_GPU_STATUS:provider.reported_status=op->value;break;
    case TG_GPU_PMIC_REPORT_ABI:case TG_GPU_PMIC_REPORT_EMC_ABI:
    case TG_GPU_PMIC_REPORT_GPU_KHZ:case TG_GPU_PMIC_REPORT_GPU_UV:break;
    default:assert(!"unexpected request");
    }
    requests[index].done=now;
    point();
    return status;
}
static bool read_pmic(void *context,uint8_t address,uint8_t reg,uint8_t *value)
{
    struct tg_gpu_pmic_request op={address,reg,0,0};(void)context;
    if(!NT_SUCCESS(request(&op)))return false;
    *value=(uint8_t)op.value;return true;
}
static bool write_pmic(void *context,uint8_t address,uint8_t reg,uint8_t value)
{struct tg_gpu_pmic_request op={address,reg,1,value};(void)context;return NT_SUCCESS(request(&op));}

/* The event half follows the public contract in platform_io.h and pmic.h. */
static void complete_wait(ULONG reasons)
{
    provider.out=(struct tg_gpu_platform_event){.abi=TG_GPU_EVENT_ABI,.size=sizeof(provider.out),
        .epoch=1,.seq=provider.seq,.reasons=reasons,.telemetry_ms=provider.telemetry_ms,
        .flags=TG_GPU_EVT_FLAG_PROVIDER_D0|TG_GPU_EVT_FLAG_TEMP_VALID};
    provider.wait=2;provider.reasons=0;
    if(platform.EventSignal)KeSetEvent(platform.EventSignal,IO_NO_INCREMENT,FALSE);
}
static void answer_wait(LONGLONG unused)
{
    (void)unused;
    if(provider.wait!=1 || hung(now))return;
    const INT32 temp=(INT32)provider.temp;
    if(provider.legacy){provider.wait=2;provider.wait_status=STATUS_INVALID_DEVICE_REQUEST;
        KeSetEvent(platform.EventSignal,IO_NO_INCREMENT,FALSE);return;}
    if(provider.in.epoch!=1 || provider.in.seq!=provider.seq)complete_wait(provider.reasons);
    else if(temp<provider.in.temp_lo_c || temp>provider.in.temp_hi_c)complete_wait(TG_GPU_EVT_THERMAL);
}
static void hang(LONGLONG from,LONGLONG duration)
{provider.hang_from=from;provider.hang_until=from+duration;at(from+duration,answer_wait,0);}
static void publish(LONGLONG reasons){++provider.seq;provider.reasons|=(ULONG)reasons;answer_wait(0);}
static void set_latency(LONGLONG latency){provider.latency=latency;}
BOOLEAN TgGpuPlatformEventBind(TG_GPU_PLATFORM *p,PRKEVENT signal,volatile LONG *configured,ULONG *epoch,
    ULONG *generation,BOOLEAN *ready)
{
    assert(p==&platform && !actor);
    if(bind_close_on && ++binds==bind_close_on)elsewhere(stop,0);
    *epoch=p->BridgeEpoch;*generation=p->ProviderGeneration;
    if(!InterlockedCompareExchange(configured,0,0)){*ready=FALSE;return FALSE;}
    p->EventSignal=signal;p->EvtStopping=FALSE;*ready=TRUE;
    return !p->EventRejected && !p->HandshakeExpired;
}
NTSTATUS TgGpuPlatformEventArm(TG_GPU_PLATFORM *p,const struct tg_gpu_platform_event *in,PRKEVENT signal,
    ULONG epoch,ULONG generation,BOOLEAN reopen)
{
    (void)reopen;point();
    if(p->EvtStopping || p->EventSignal!=signal || p->BridgeEpoch!=epoch || p->ProviderGeneration!=generation)
        return STATUS_RETRY;
    if(p->EventRejected || p->HandshakeExpired)return STATUS_NOT_SUPPORTED;
    if(!provider.wait) {
        provider.in=*in;provider.wait=1;provider.wait_status=STATUS_SUCCESS;answer_wait(0);
    }
    return STATUS_SUCCESS;
}
NTSTATUS TgGpuPlatformEventTake(TG_GPU_PLATFORM *p,PRKEVENT signal,struct tg_gpu_platform_event *out)
{
    assert(p==&platform);KeClearEvent(signal);
    if(provider.wait!=2)return STATUS_PENDING;
    provider.wait=0;
    if(NT_SUCCESS(provider.wait_status))*out=provider.out;
    else if(TgGpuEventProtocolRejected(provider.wait_status))p->EventRejected=TRUE;
    return provider.wait_status;
}
BOOLEAN TgGpuPlatformEventRetire(TG_GPU_PLATFORM *p,ULONG epoch,ULONG generation,enum tg_event_retire why)
{
    BOOLEAN applied=FALSE;
    if(p->BridgeEpoch==epoch && p->ProviderGeneration==generation && !p->EvtStopping) {
        applied=why==TgEventReject || provider.wait==1;
        if(applied)provider.wait=0;
        if(applied && why==TgEventHandshakeTimeout)p->HandshakeExpired=TRUE;
        if(applied && why==TgEventReject)p->EventRejected=TRUE;
    }
    return applied;
}
VOID TgGpuPlatformEventCancel(TG_GPU_PLATFORM *p)
{assert(p==&platform && !hardware.Dvfs.Configured);p->EventSignal=NULL;p->EvtStopping=TRUE;provider.wait=0;}
NTSTATUS TgGpuPlatformTryRequest(TG_GPU_PLATFORM *p,struct tg_gpu_pmic_request *op){assert(p==&platform);return request(op);}
NTSTATUS TgGpuPlatformTryVoteRequest(TG_GPU_PLATFORM *p,struct tg_gpu_pmic_request *op,ULONG *generation)
{
    if(op->reg!=TG_GPU_PMIC_QUERY_EMC_VOTE && *generation!=p->ProviderGeneration)return STATUS_DEVICE_NOT_READY;
    NTSTATUS status=request(op);
    if(NT_SUCCESS(status) && op->reg==TG_GPU_PMIC_QUERY_EMC_VOTE)*generation=p->ProviderGeneration;
    return status;
}
NTSTATUS TgGpuPlatformTryEventRequest(TG_GPU_PLATFORM *p,struct tg_gpu_pmic_request *op,ULONG epoch,ULONG *generation)
{
    if(p->EvtStopping || p->BridgeEpoch!=epoch)return STATUS_DEVICE_NOT_READY;
    return generation?TgGpuPlatformTryVoteRequest(p,op,generation):request(op);
}

/* ---- Dxgkrnl and the engine ----
 * A packet runs for its DmaBytes, in 100 ns. Dxgkrnl keeps one preemption
 * request outstanding per node and submits what it dropped again. */
#define PACKETS 4000u
static struct { LONGLONG submitted,started,completed;UINT duration,polls;unsigned cancelled;BOOLEAN dropped;TG_GPU_QUEUE_ENTRY entry; } packets[PACKETS];
static struct { LONGLONG queued,answered;UINT behind,last;unsigned answers; } markers[PACKETS];
static UINT packet_count,marker_count,last_completed;
static LONGLONG gpu_done;
static BOOLEAN refused,start_routed;
static TG_GPU_CONTEXT context={.ContextId=1};
static CALL next_packet; /* called at a completion, as Dxgkrnl's scheduler */
/* The packets of an open route end with an interrupt. It arrives latency after
 * the fence, or before it, and every lose-th one not at all. */
static struct { LONGLONG latency;unsigned lose,raised,delivered; } interrupt;
static void completion_interrupt(LONGLONG unused)
{
    (void)unused;
    if(!engine.RouteOpen)return;
    ++interrupt.delivered;KeSetEvent(&engine.CompletionSignal,IO_NO_INCREMENT,FALSE);
}

static void submit(LONGLONG duration)
{
    const UINT fence=++packet_count;assert(fence<PACKETS);
    DXGKARG_SUBMITCOMMANDVIRTUAL a={.pDmaBufferPrivateData=&packets[fence].entry,.hContext=&context,
        .DmaBufferPrivateDataSize=sizeof(packets[fence].entry),.DmaBufferSize=(UINT)duration,.SubmissionFenceId=fence};
    packets[fence].submitted=now;packets[fence].duration=(UINT)duration;
    if(!NT_SUCCESS(TgGpuQueueSubmit(&queue,&a))){--packet_count;refused=TRUE;}
}
static void preempt(LONGLONG unused)
{
    (void)unused;
    if(marker_count && !markers[marker_count].answers)return;
    const UINT id=++marker_count;assert(id<PACKETS);
    DXGKARG_PREEMPTCOMMAND a={.PreemptionFenceId=id};
    TG_GPU_QUEUE_ENTRY *entry=TgGpuReservePreempt(&queue);assert(entry);
    markers[id].queued=now;markers[id].last=packet_count;
    markers[id].behind=engine.Active?engine.Active->SubmissionFence:0;
    if(!NT_SUCCESS(TgGpuQueuePreempt(&queue,&a,entry))) {
        TgGpuReturnUnusedPreempt(&queue,entry);--marker_count;refused=TRUE;
    }
}
/* The orders in which adapter.c, reset_backend.c and adapter_reset.c close
 * the queue and then its worker. */
static void close_worker(LONGLONG unused)
{
    (void)unused;closed_at=now;
    assert(TgGpuStopWorkerEx(&worker,NULL)==STATUS_DEVICE_BUSY && worker.Thread==&thread);
}
static void stop(LONGLONG unused)
{
    KIRQL irql;(void)unused;
    KeAcquireSpinLock(&engine.Lock,&irql);engine.Stopping=TRUE;KeReleaseSpinLock(&engine.Lock,irql);
    TgGpuPauseWorkQueue(&queue);close_worker(0);
}
static void pause_for(BOOLEAN timeout)
{
    KIRQL irql,engine_irql;
    KeAcquireSpinLock(&queue.Lock,&irql);queue.Paused=TRUE;
    KeAcquireSpinLock(&engine.Lock,&engine_irql);engine.Resetting=TRUE;engine.RecoveryPending|=timeout;
    KeReleaseSpinLock(&engine.Lock,engine_irql);KeReleaseSpinLock(&queue.Lock,irql);
}
static void reset(LONGLONG unused)
{
    (void)unused;pause_for(TRUE);
    InterlockedExchange(&hardware.Dvfs.Configured,0);KeSetEvent(&queue.Stop,IO_NO_INCREMENT,FALSE);close_worker(0);
}
/* Terminal shutdown also stops the dock and NVDEC between the two. */
static void shut_down(LONGLONG unused){(void)unused;pause_for(FALSE);at(now+MS(200),close_worker,0);}
/* So does suspend, which pauses only an idle queue and marks nothing else.
 * If the dock stays busy it unpauses and the adapter goes on. */
static void abandon_suspend(LONGLONG unused)
{
    KIRQL irql;(void)unused;
    KeAcquireSpinLock(&queue.Lock,&irql);
    if(!engine.RecoveryPending && NT_SUCCESS(queue.Failure))queue.Paused=FALSE;
    KeReleaseSpinLock(&queue.Lock,irql);
}
static void suspend(LONGLONG unused)
{
    KIRQL irql;LARGE_INTEGER none={0};(void)unused;
    if(KeWaitForSingleObject(&queue.DispatchGate,Executive,KernelMode,FALSE,&none)!=STATUS_SUCCESS)return;
    KeAcquireSpinLock(&queue.Lock,&irql);
    if(!queue.Servicing && !queue.Current.Engine && IsListEmpty(&queue.Pending) && !engine.Active &&
       !engine.Notification && !engine.Channel.referenced)queue.Paused=TRUE;
    KeReleaseSpinLock(&queue.Lock,irql);
    (void)KeReleaseMutex(&queue.DispatchGate,FALSE);
    if(queue.Paused){suspended=TRUE;at(now+MS(300),abandon_suspend,0);}
}
static NTSTATUS TgGpuCaptureContextWork(TG_GPU_CONTEXT_ENGINE *e,const DXGKARG_SUBMITCOMMANDVIRTUAL *a,
    const struct tg_gpu_command_info *info,TG_GPU_CONTEXT_WORK *w)
{
    assert(!info);
    *w=(TG_GPU_CONTEXT_WORK){.Engine=e,.Context=&context,.SubmissionFence=a->SubmissionFenceId,
        .CompletionFence=a->SubmissionFenceId,.DmaBytes=a->DmaBufferSize};
    return STATUS_SUCCESS;
}
static NTSTATUS TgGpuCancelCapturedWork(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_WORK *w)
{assert(e==&engine && w->Context==&context && !packets[w->SubmissionFence].started);++packets[w->SubmissionFence].cancelled;return STATUS_SUCCESS;}
static NTSTATUS TgGpuActivateContextWork(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_WORK *w,const struct tg_gpu_command_info *info)
{(void)info;assert(!e->Active && !e->Notification && !e->Channel.referenced);e->Active=w;w->Expected=1;e->Channel.referenced=TRUE;return STATUS_SUCCESS;}
static BOOLEAN notify; /* the prepared packet asks for the interrupt */
static NTSTATUS TgGpuPrepareContextWork(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_WORK *w){notify=e->RouteOpen;w->Prepared=TRUE;return STATUS_SUCCESS;}
static NTSTATUS TgGpuSubmitContextWork(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_WORK *w,const struct tg_gpu_power_io *io,
    const struct tg_gpu_power *power)
{
    (void)io;(void)power;assert(e->Active==w && !packets[w->SubmissionFence].started && !packets[w->SubmissionFence].cancelled);
    if(e->RouteOpen)KeClearEvent(&e->CompletionSignal);
    packets[w->SubmissionFence].started=now;gpu_done=now+w->DmaBytes;w->Attempted=w->Submitted=TRUE;
    if(notify && (!interrupt.lose || ++interrupt.raised%interrupt.lose))
        at(later(gpu_done+interrupt.latency,now),completion_interrupt,0);
    return STATUS_SUCCESS;
}
static NTSTATUS TgGpuObserveContextWork(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_WORK *w,const struct tg_gpu_power_io *io,
    const struct tg_gpu_power *power)
{(void)e;(void)io;(void)power;++w->TracePolls;if(now<gpu_done)return STATUS_PENDING;w->GpuCompleted=TRUE;return STATUS_SUCCESS;}
static NTSTATUS TgGpuQuiesceContextWork(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_WORK *w,const struct tg_gpu_power_io *io,
    const struct tg_gpu_power *power)
{(void)io;(void)power;w->Retired=TRUE;e->Channel.referenced=FALSE;return STATUS_SUCCESS;}
static NTSTATUS TgGpuArmSoftwareCompletion(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_WORK *w)
{assert(w->Preemption && !e->Active && !e->Notification && !e->Channel.referenced);return STATUS_SUCCESS;}
static NTSTATUS TgGpuSignalContextWork(TG_GPU_CONTEXT_ENGINE *e,TG_GPU_CONTEXT_WORK *w,const struct tg_gpu_command_info *info)
{
    const UINT fence=w->SubmissionFence;(void)info;
    assert(!actor && !spin_depth && !w->Notified);point();
    if(w->Preemption) {
        /* Everything admitted before the marker completed or was dropped once. */
        for(UINT i=1;i<=markers[fence].last;++i) {
            assert((packets[i].completed!=0)+packets[i].cancelled==1);
            if(packets[i].cancelled && !packets[i].dropped) {
                packets[i].dropped=TRUE;at(now+US(100),submit,packets[i].duration);
            }
        }
        ++markers[fence].answers;markers[fence].answered=now;
    } else {
        assert(packets[fence].started && !packets[fence].completed && !packets[fence].cancelled && fence>last_completed);
        packets[fence].completed=now;last_completed=fence;w->Context=NULL;e->Active=NULL;e->LastCompletedFence=fence;
        packets[fence].polls=w->TracePolls;
        if(next_packet)at(now+US(40),next_packet,0);
    }
    w->Notified=TRUE;point();return STATUS_SUCCESS;
}
#define check_command_mappings(w,snapshot) ((void)(w),(void)(snapshot),false)
#define tg_gpu_stage_submission_payload(...) false
#define TgGpuDataSyncBarrier() ((void)0)
#define TgGpuFreeCommandSnapshot(s) assert(!(s))
#define TgGpuTraceContextEnabled() FALSE
#define TgGpuTraceContext(e) ((void)(e))
#define TgGpuIsGdiContext(e,c) ((void)(e),(void)(c),FALSE)
#define TgGpuCaptureSoftwareWork(e,a,w) ((void)(e),(void)(a),(void)(w),STATUS_NOT_SUPPORTED)
#define TgGpuCapturePagingContext(e,c,w,x) ((void)(e),(void)(c),(void)(w),(void)(x),STATUS_NOT_SUPPORTED)
#define TgGpuValidatePagingBuffer(t,p,n,r) ((void)(t),(void)(p),(void)(n),*(r)=FALSE,STATUS_NOT_SUPPORTED)
#define TgGpuExecutePagingWork(...) STATUS_NOT_SUPPORTED
VOID TgGpuTraceExecutionState(TG_GPU_CONTEXT_ENGINE *e,enum tg_gpu_execution_source source,NTSTATUS status,UINT fence,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *a){(void)e;(void)source;(void)status;(void)fence;(void)a;}
static unsigned recoveries;static NTSTATUS recovery_status;
static NTSTATUS TgGpuRequestEngineRecoveryAt(TG_GPU_CONTEXT_ENGINE *e,NTSTATUS status,int source,const DXGKARG_SUBMITCOMMANDVIRTUAL *a)
{
    assert(e==&engine && source==TgGpuRecoveryWorker && !a && !spin_depth);
    /* recovery.c: no notification during a stop or a reset. */
    if(e->Stopping || e->Resetting)return STATUS_DEVICE_NOT_READY;
    queue.Paused=e->RecoveryPending=TRUE;++recoveries;recovery_status=status;return STATUS_SUCCESS;
}
static void TgGpuStartFaultWork(TG_GPU_CONTEXT_ENGINE *e){assert(e==&engine);}

/* ---- Event 13 ---- */
static BOOLEAN timing_on;
static TG_GPU_SUBMISSION_TIMING loops[4096];
static unsigned loop_count;
ULONGLONG TgGpuTimingClock(VOID){return (ULONGLONG)now;}
TG_GPU_SUBMISSION_TIMING *TgGpuBeginTiming(TG_GPU_SUBMISSION_TIMING *sample,enum tg_gpu_timing_kind kind)
{
    if(!timing_on)return NULL;
    memset(sample,0,sizeof(*sample));sample->Kind=kind;sample->Ticks[0]=(ULONGLONG)now;return sample;
}
VOID TgGpuEndTiming(TG_GPU_SUBMISSION_TIMING *sample,NTSTATUS status)
{
    if(!sample)return;
    sample->Status=status;sample->Ticks[11]=(ULONGLONG)now;
    if(sample->Kind>TgGpuTimingWorker && loop_count<sizeof(loops)/sizeof(loops[0]))loops[loop_count++]=*sample;
}

#include TG_QUEUE_FRAGMENT
#include TG_DVFS_SOURCE
#define run worker_run
#include TG_WORKER_SOURCE
#undef run

/* ---- Scenario support ---- */
#define FLOOR(sequence,uv) (((ULONG)(sequence)<<8)|(((uv)-250000u)/5000u))
#define LADDER(sequence) TG_GPU_DVFS_POLICY_PACK(1,153600u,768000u,sequence)
static const struct tg_gpu_power_io host_io={NULL,read_reg,write_reg,read_pmic,write_pmic,delay,NULL};
enum mode { Events, Rejecting, Polling }; /* event ABI; provider without it; switched off in the registry */
static void begin(enum mode mode)
{
    assert(!worker.Thread && !driving);
    memset(registers,0,sizeof(registers));
    registers[0]=0x12e000b1;registers[0x137000/4]=2;registers[0x20798/4]=0x105;registers[0x20160/4]=0x00220000;
    memset(&platform,0,sizeof(platform));memset(&hardware,0,sizeof(hardware));memset(&queue,0,sizeof(queue));
    memset(&worker,0,sizeof(worker));memset(&engine,0,sizeof(engine));memset(&thread,0,sizeof(thread));
    memset(&provider,0,sizeof(provider));memset(packets,0,sizeof(packets));memset(markers,0,sizeof(markers));
    now=START;actor=0;scripted=0;inject=NULL;points=inject_at=0;inject_from=0;inject_until=NEVER;
    requested=after_close=under_gate=slow_on=close_on=bind_close_on=binds=0;closed_at=0;
    packet_count=marker_count=last_completed=0;gpu_done=0;refused=suspended=FALSE;
    recoveries=0;recovery_status=STATUS_SUCCESS;timing_on=FALSE;loop_count=0;
    next_packet=NULL;timer_lateness=NULL;memset(&interrupt,0,sizeof(interrupt));interrupt.latency=US(10);
    engine.RouteOpen=start_routed;KeInitializeEvent(&engine.CompletionSignal,SynchronizationEvent,FALSE);
    provider.policy=LADDER(1);provider.temp=45;provider.emc_khz=1600000u;provider.vote=FLOOR(1,590000u);
    provider.rail=110;provider.seq=1;provider.hang_from=NEVER;provider.legacy=mode==Rejecting;
    registry_events=mode!=Polling;platform.BridgeEpoch=platform.ProviderGeneration=1;
    hardware.Engine=&engine;hardware.Io=host_io;hardware.Ready=TRUE;
    hardware.Power=(struct tg_gpu_power){.owned=true,.ready=true,.pmic_address=0x33};
    assert(tg_gpu_clock_start(&hardware.Io,&hardware.Power,TG_GPU_LOW_POWER_KHZ,&hardware.Clock)==TG_GPU_CLOCK_OK);
    engine.Commands.Handle=&engine;engine.UserdBar1Ready=TRUE;
    assert(TgGpuInitializeWorkQueue(&queue,&engine)==STATUS_SUCCESS);
    assert(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);
    provider.latency=MS(1);requested=0;
}
static void attach(void)
{
    actor=1;TgGpuDvfsAttach(&hardware,&platform,&queue);actor=0;
    assert(hardware.Dvfs.Configured && !queue.DispatchGate.depth && !recoveries);
    under_gate=0; /* its own legacy pull is one */
}
/* Run the worker until the scripted stop, then join it again. */
static void drive(void)
{
    driving=TRUE;thread.routine(thread.context);driving=FALSE;
    assert(thread.exited && !spin_depth && !queue.DispatchGate.depth);
    actor=1;assert(TgGpuStopWorkerEx(&worker,NULL)==STATUS_SUCCESS && !worker.Thread);actor=0;
    free(queue.PreemptStorage);queue.PreemptStorage=NULL;
}
static double ms(LONGLONG t){return (double)t/10000.0;}
/* From the moment a marker could be answered: queued, and its packet retired. */
static LONGLONG marker_latency(UINT id)
{
    assert(markers[id].answers==1);
    return markers[id].answered-later(markers[id].queued,markers[id].behind?packets[markers[id].behind].completed:0);
}
/* Longest time a packet or a marker spent queued while nothing was running. */
static LONGLONG worst_wait(void)
{
    LONGLONG worst=0,free_at=0;
    for(UINT i=1;i<=packet_count;++i)if(packets[i].started) {
        worst=later(worst,packets[i].started-later(packets[i].submitted,free_at));
        free_at=packets[i].completed;
    }
    for(UINT i=1;i<=marker_count;++i)if(markers[i].answers)worst=later(worst,marker_latency(i));
    return worst;
}
/* Exactly one outcome for every packet and marker admitted before a stop. */
static void check_accounts(void)
{
    for(UINT i=1;i<=packet_count;++i)
        assert((packets[i].started!=0)+packets[i].cancelled==1 && (packets[i].completed!=0)+packets[i].dropped==1);
    for(UINT i=1;i<=marker_count;++i)assert(markers[i].answers==1);
    assert(IsListEmpty(&queue.Pending) && !queue.Preemptions && !refused && !under_gate);
}
/* The provider's last policy is in force and its vote is answered. */
static void check_settled(void)
{
    assert(!recoveries && thread.status==STATUS_SUCCESS && hardware.Clock.running && NT_SUCCESS(queue.Failure));
    assert(hardware.Dvfs.PolicySeq==TG_GPU_DVFS_POLICY_SEQ(provider.policy));
    assert(provider.ack==provider.vote || provider.failed==provider.vote);
    assert(hardware.Clock.rail_uv==250000u+5000u*provider.rail && hardware.Clock.pll_uv==hardware.Clock.rail_uv);
}

static const char *routed(void){return start_routed?" (completion interrupt)":"";}

/* ---- Scenarios ---- */
static void raise_floor(LONGLONG uv)
{
    provider.vote=FLOOR((provider.vote>>8)+1u,(ULONG)uv);
    provider.policy=LADDER(TG_GPU_DVFS_POLICY_SEQ(provider.policy)+1u);
    publish(TG_GPU_EVT_POLICY|TG_GPU_EVT_EMC_VOTE);
}

/* A preemption marker is queued while a packet runs, and platform state is
 * waiting for the idle boundary after that packet. Nothing in the answer needs
 * the provider, and Dxgkrnl schedules nothing on the node before it. */
static void marker_before_platform_work(void)
{
    begin(Events);attach();
    at(START+MS(500),submit,MS(60));
    at(START+MS(530),set_latency,MS(60));
    at(START+MS(531),raise_floor,630000);
    at(START+MS(532),preempt,0);
    at(START+MS(533),submit,MS(1));
    at(START+MS(4000),stop,0);
    timing_on=TRUE;drive();
    const LONGLONG latency=marker_latency(1);
    printf("marker-before-platform-work%s: answered %.3f ms after its packet retired\n",routed(),ms(latency));
    check_accounts();check_settled();assert(provider.ack==provider.vote);
    assert(markers[1].behind==1);
#if TG_EXPECT_BASELINE
    assert(latency>=MS(400)); /* the pull, the rail change and the reports */
#else
    /* The packet admitted after the marker still gets its DVFS step first. */
    assert(!latency && packets[2].started>=markers[1].answered+MS(400));
    /* The loop records tell the phases apart: this pass went to the marker
     * without a DVFS step, others spent their time in one. */
    unsigned marker=0;LONGLONG step=0;
    for(unsigned i=0;i<loop_count;++i) {
        const TG_GPU_SUBMISSION_TIMING *l=&loops[i];
        assert(l->Kind==TgGpuTimingLoop && l->Ticks[0]<=l->Ticks[1] && l->Ticks[1]<=l->Ticks[2] && l->Ticks[2]<=l->Ticks[11]);
        if(l->Flags&TgGpuTimingLoopMarker){++marker;assert(!l->Ticks[3] && l->Ticks[11]==(ULONGLONG)markers[1].answered);}
        if(l->Ticks[3])step=later(step,(LONGLONG)(l->Ticks[3]-l->Ticks[2]));
    }
    assert(marker==1 && step>=MS(400));
#endif
}

/* Stop, suspend and reset close DVFS and then join the worker within one
 * second. Close in the middle of every request in turn. */
static void slow_down(enum mode mode,LONGLONG latency)
{
    begin(mode);attach();
    at(START+MS(700),set_latency,latency);
    at(START+MS(700),raise_floor,630000);
}
static void close_during_requests(enum mode mode,const char *name)
{
    unsigned runs=0,worst=0,late=0;LONGLONG longest=0;
    for(LONGLONG latency=MS(150);latency<=MS(250);latency+=MS(100)) {
        unsigned first=0;
        slow_down(mode,latency);at(START+MS(5000),stop,0);drive();
        while(requests[first].started<START+MS(700))++first;
        const unsigned total=requested;assert(total>=first+4);
        for(unsigned k=first+1;k<=total;++k,++runs) {
            slow_down(mode,latency);close_on=k;drive();
            const LONGLONG join=thread.exited_at-closed_at;
            worst=after_close>worst?after_close:worst;longest=later(longest,join);late+=join>MS(1000);
            assert(!recoveries && thread.status==STATUS_SUCCESS && !under_gate);
        }
    }
    printf("close-during-requests (%s): %u positions, at most %u later requests, longest join %.0f ms, %u over budget\n",
           name,runs,worst,ms(longest),late);
#if TG_EXPECT_BASELINE
    if(mode!=Events)assert(worst>=5 && late); /* the rest of the pull */
#else
    /* A started rail transaction is completed: its write and readback. */
    assert(worst<=2 && !late);
#endif
}

/* The close lands between a step's entry check and the event bind, which then
 * refuses. That refusal is not a provider without the event ABI. */
static void close_before_bind(void)
{
    unsigned worst=0,late=0,runs=0;
    for(unsigned k=1;k<=8;++k,++runs) {
        slow_down(Events,MS(150));bind_close_on=k;
        drive();
        worst=after_close>worst?after_close:worst;late+=thread.exited_at-closed_at>MS(1000);
        assert(!recoveries && thread.status==STATUS_SUCCESS);
    }
    printf("close-before-bind: %u positions, at most %u later requests, %u joins over budget\n",runs,worst,late);
#if TG_EXPECT_BASELINE
    assert(worst>=4);
#else
    assert(!worst && !late);
#endif
}

/* The provider stops answering at some request of a step while the GPU has
 * work, and answers again ten seconds later. */
static void hung_provider(enum mode mode,const char *name)
{
    LONGLONG worst=0,recovered=0;unsigned resets=0,uncertain=0,runs=0;
    for(unsigned k=0;k<24;++k,++runs) {
        begin(mode);attach();
        for(unsigned i=0;i<230;++i)at(START+MS(400)+i*MS(60),i%4==3?preempt:submit,MS(2));
        at(START+MS(700),raise_floor,630000);
        hang(START+MS(700)+k*US(700),MS(10000));
        at(START+MS(16000),stop,0);
        drive();
        unsigned first=0;
        while(first<requested && requests[first].started<provider.hang_from)++first;
        assert(first<requested);
        /* A write or readback without an answer leaves the rail unknown:
         * recovery is then the specified outcome. */
        const BOOLEAN unknown=requests[first].reg==0x23 && first &&
            (requests[first-1].reg==0x06 || requests[first-1].reg==0x23);
        if(recoveries) {
            ++resets;uncertain+=unknown;
#if !TG_EXPECT_BASELINE
            assert(unknown && recovery_status==STATUS_DEVICE_DATA_ERROR);
#endif
            continue;
        }
        worst=later(worst,worst_wait());
        check_accounts();
        if(requests[first].started<provider.hang_until) {
            unsigned next=first;
            while(requests[next].started<provider.hang_until)assert(++next<requested);
            recovered=later(recovered,requests[next].started-provider.hang_until);
        }
#if !TG_EXPECT_BASELINE
        check_settled();
#endif
    }
    printf("hung-provider (%s): %u positions, longest wait for the worker %.0f ms, %u recoveries (%u with an unknown rail), "
           "first request %.0f ms after the provider returned\n",name,runs,ms(worst),resets,uncertain,ms(recovered));
#if TG_EXPECT_BASELINE
    assert(worst>MS(2000) || resets>uncertain); /* past the default TDR delay */
#else
    assert(worst<=MS(1010) && resets==uncertain && recovered<=MS(3100));
#endif
}

#if !TG_EXPECT_BASELINE
/* One answer takes 600 ms. The GPU then gets its interval, local control goes
 * on without the provider, and what was due is caught up without an event. */
static void script_slow(void)
{
    begin(Events);attach();
    for(unsigned i=0;i<10;++i)at(START+MS(400)+i*MS(20),submit,MS(5));
    at(START+MS(610),raise_floor,630000);
    at(START+MS(7000),stop,0);
}
/* Interrupt the enable read for the higher EMC floor. A queued marker
 * precedes the write, a stop prevents it, and a write already issued
 * must still be read back. The position comes from a complete control. */
static void rail_boundary(void)
{
    script_slow();drive();
    unsigned i=0;
    while(i<requested && (requests[i].started<START+MS(610) || requests[i].reg!=0x06))++i;
    assert(i+2<requested && requests[i+1].reg==0x23 && requests[i+2].reg==0x23);
    LONGLONG read_at=requests[i].started,write_at=requests[i+1].started;
    assert(write_at-read_at==MS(1));
    script_slow();at(read_at+US(500),preempt,0);drive();
    assert(marker_count==1 && markers[1].answered==requests[i].done);
    assert(requests[i+1].reg==0x06 && requests[i+1].started>=markers[1].answered);
    check_accounts();check_settled();assert(provider.ack==provider.vote && !provider.failed);

    script_slow();at(read_at+US(500),stop,0);drive();
    assert(requested==i+1 && !after_close && !recoveries && hardware.Clock.running);
    assert(provider.ack!=provider.vote && !provider.failed);
    script_slow();at(write_at+US(500),stop,0);drive();
    assert(requested==i+3 && after_close==1 && requests[i+2].reg==0x23);
    assert(!recoveries && hardware.Clock.running && hardware.Clock.rail_uv==630000u);
    assert(provider.ack!=provider.vote && !provider.failed);
    /* A failed readback in a closing generation invalidates the clock.
     * A marker alone must never suppress the recovery reads. */
    for(unsigned closing=0;closing<2;++closing) {
        script_slow();hang(write_at+MS(1),MS(100));
        at(write_at+MS(1)+US(500),closing?stop:preempt,0);drive();
        assert(requests[i+2].reg==0x23 && requests[i+2].done-requests[i+2].started==MS(1000));
        if(closing) {
            assert(requested==i+3 && !after_close && !recoveries);
            assert(!hardware.Clock.running && !hardware.Clock.rail_uv);
            assert(thread.status==STATUS_DEVICE_DATA_ERROR && provider.ack!=provider.vote);
        } else {
            assert(requested>=i+5 && requests[i+3].reg==0x06 && requests[i+4].reg==0x23);
            assert(!recoveries && hardware.Clock.running && markers[1].answers==1);
            assert(markers[1].answered>=requests[i+4].done && hardware.Clock.rail_uv==250000u+5000u*provider.rail);
        }
    }
    puts("rail boundary: yield before write, finish readback after write, no premature vote response");
}
static void holdoff(void)
{
    unsigned before=0,runs=0;
    script_slow();drive();
    while(requests[before].started<START+MS(610))++before;
    assert(requested>=before+12);
    for(unsigned k=1;k<=12;++k,++runs) {
        script_slow();slow_on=before+k;drive();
        check_accounts();check_settled();assert(provider.ack==provider.vote);
        assert(worst_wait()<=MS(620));
        const LONGLONG slow=requests[slow_on-1].done;
        unsigned next=slow_on;
        assert(slow-requests[slow_on-1].started==MS(600));
        while(next<requested && requests[next].started<slow+MS(2000) && requests[next].reg==0x23)++next; /* rail tail */
        assert(next<requested && next-slow_on<=2);
        assert(requests[next].started>=slow+MS(2000) && requests[next].started<=slow+MS(2100));
        assert(hardware.Clock.target_khz==153600u && !hardware.Dvfs.PlatformHoldUntilUs); /* idle again */
    }
    printf("holdoff: %u positions, no request for 2 s after a slow one, state caught up after it\n",runs);
}
#endif

/* In the polling mode attach pulls the state itself, on the start or restart
 * path and before it publishes DVFS, a restart with DispatchGate held. After a
 * fallback from the event mode the worker does. Fixed mode polls no more
 * unless this first pull finds the policy bridge. */
static void first_pull(void)
{
    begin(Polling);attach();
    assert(requested==10 && hardware.Dvfs.PolicyBridgeSupported && hardware.Dvfs.TempValid && hardware.Dvfs.AbiReported);
    assert(hardware.Dvfs.EmcVoteWord==provider.vote);
    at(START+MS(3000),stop,0);drive();
    check_accounts();check_settled();assert(provider.ack==provider.vote);

    for(enum mode mode=Rejecting;mode<=Polling;++mode) {
        begin(mode);hang(now,MS(1500));
        const LONGLONG entered=now;attach();
        const LONGLONG held=now-entered;
        at(START+MS(8000),stop,0);drive();
        printf("first-pull (%s): provider hung for 1500 ms, attach held the start path for %.0f ms, policy %s\n",
               mode==Polling?"polling":"polling fallback",ms(held),hardware.Dvfs.PolicyBridgeSupported?"found":"lost");
        assert(!recoveries && thread.status==STATUS_SUCCESS);
#if TG_EXPECT_BASELINE
        assert(mode==Polling?held>=MS(1500):!hardware.Dvfs.PolicyBridgeSupported);
#else
        /* One timeout, and one more pull after the holdoff. */
        assert(held==(mode==Polling?MS(1000):0));check_settled();assert(provider.ack==provider.vote);
#endif
        /* A provider that never answers is not asked for ever. */
        begin(mode);hang(now,MS(60000));attach();
        at(START+MS(20000),stop,0);drive();
        assert(!recoveries && thread.status==STATUS_SUCCESS && requested==(TG_EXPECT_BASELINE?4:2));
    }
}

/* Any processor, any position: a marker or a stop gets in at every lock,
 * event, clock read and request of the worker over an active second. */
static void script_active(void)
{
    begin(Events);attach();
    at(START+MS(500),submit,MS(3));
    at(START+MS(501),raise_floor,630000);
    at(START+MS(510),submit,MS(2));
    at(START+MS(510),submit,MS(1));
    at(START+MS(530),publish,TG_GPU_EVT_POLICY);
    at(START+MS(3000),stop,0);
    inject_from=START+MS(500);inject_until=START+MS(1000);
}
static void every_position(void)
{
    script_active();inject=preempt;drive();
    const unsigned total=points;assert(total>500 && !marker_count);
    check_accounts();check_settled();assert(provider.ack==provider.vote);
    LONGLONG worst=0;
    for(unsigned i=1;i<=total;++i) {
        script_active();inject=preempt;inject_at=i;drive();
        assert(marker_count==1);worst=later(worst,marker_latency(1));
        check_accounts();check_settled();assert(provider.ack==provider.vote);
    }
    printf("every-position%s: %u positions, longest marker wait %.3f ms\n",routed(),total,ms(worst));
#if !TG_EXPECT_BASELINE
    assert(worst<=MS(16)); /* a marker inserted during a step waits for the rest of it */
#endif
    static const struct { CALL call;const char *name; } closers[]={{stop,"stop"},{reset,"reset"},{shut_down,"shutdown"}};
    for(unsigned c=0;c<sizeof(closers)/sizeof(closers[0]);++c) {
        unsigned most=0,failed=0;LONGLONG join=0;
        for(unsigned i=1;i<=total;++i) {
            script_active();--scripted;inject=closers[c].call;inject_at=i;drive();
            most=after_close>most?after_close:most;if(closed_at)join=later(join,thread.exited_at-closed_at);
            assert(!recoveries && !under_gate);
            for(UINT p=1;p<=packet_count;++p)assert((!packets[p].completed || packets[p].started) && !packets[p].cancelled);
            failed+=thread.status!=STATUS_SUCCESS || worker.Failure!=STATUS_SUCCESS || queue.Failure!=STATUS_SUCCESS;
        }
        printf("every-position %s%s: at most %u later requests, longest join %.3f ms, %u recorded as a worker failure\n",
               closers[c].name,routed(),most,ms(join),failed);
#if TG_EXPECT_BASELINE
        assert(failed);
#else
        /* Once the write is admitted, it and its readback can still run. */
        assert(!failed && most<=2 && join<=MS(5));
#endif
    }
}

/* Suspend pauses the idle queue long before it closes the worker. A Wake that
 * finds nothing to do in between, here from SetStablePowerState, is not a
 * device failure and the adapter is still usable if suspend gives up. */
static void set_stable_power(LONGLONG enabled)
{TgGpuDvfsSetStablePower(&hardware.Dvfs,(BOOLEAN)enabled);KeSetEvent(&queue.Wake,IO_NO_INCREMENT,FALSE);}
static void script_suspend(void)
{
    begin(Events);attach();
    at(START+MS(500),submit,MS(3));
    at(START+MS(501),raise_floor,630000);
    at(START+MS(700),set_stable_power,FALSE);
    at(START+MS(900),submit,MS(2));
    at(START+MS(901),preempt,0);
    at(START+MS(3000),stop,0);
    inject_from=START+MS(500);inject_until=START+MS(590);
}
static void suspend_window(void)
{
    script_suspend();inject=suspend;drive();
    const unsigned total=points;unsigned paused=0,failed=0;
    check_accounts();check_settled();
    for(unsigned i=1;i<=total;++i) {
        script_suspend();inject=suspend;inject_at=i;drive();
        paused+=suspended;
        if(recoveries){++failed;assert(suspended && recovery_status==STATUS_DEVICE_NOT_READY);continue;}
        check_accounts();check_settled();assert(last_completed>=2 && marker_count==1 && provider.ack==provider.vote);
    }
    printf("suspend-window%s: %u positions, %u paused the queue, %u of these requested a GPU recovery\n",
           routed(),total,paused,failed);
    assert(paused>50);
#if TG_EXPECT_BASELINE
    assert(failed==paused);
#else
    assert(!failed);
#endif
}

/* Unchanged: a recovery request made elsewhere ends the worker, and its own
 * request repeats the notification should the first one not have gone out. */
static void recovery_elsewhere(LONGLONG unused)
{
    KIRQL irql;(void)unused;
    KeAcquireSpinLock(&queue.Lock,&irql);queue.Paused=engine.RecoveryPending=TRUE;KeReleaseSpinLock(&queue.Lock,irql);
}
static void recovery_ends_worker(void)
{
    begin(Events);attach();
    at(START+MS(500),submit,MS(20));at(START+MS(505),recovery_elsewhere,0);
    drive();
    assert(recoveries==1 && recovery_status==STATUS_DEVICE_NOT_READY && thread.status==STATUS_DEVICE_NOT_READY);
    assert(thread.exited_at<=START+MS(507) && !packets[1].completed && queue.Current.Engine);
    printf("recovery-elsewhere%s: the worker ended %.1f ms after it\n",routed(),ms(thread.exited_at-START-MS(505)));
}

#if !TG_EXPECT_BASELINE
/* Dxgkrnl has one packet at a time on the GPU by default. From the end of a
 * packet until the worker looks at its fence, the GPU has nothing to do. */
#define STREAM 1000u
static uint32_t durations,lateness;
static uint32_t draw_number(uint32_t *state){*state=*state*1664525u+1013904223u;return *state>>8;}
/* "as late as about a millisecond after the specified expiration time but it
 * never expires early" (Microsoft, High-Resolution Timers) */
static LONGLONG system_clock_tick(void){return draw_number(&lateness)%MS(1);}
static void one_more(LONGLONG unused)
{(void)unused;if(packet_count<STREAM)submit(US(50)+draw_number(&durations)%MS(6));}
static struct { LONGLONG mean,longest;double looks; } seen;
static void stream(BOOLEAN route,BOOLEAN late,unsigned lose,LONGLONG latency)
{
    start_routed=route;begin(Events);attach();start_routed=FALSE;
    durations=lateness=1;interrupt.lose=lose;interrupt.latency=latency;
    timer_lateness=late?system_clock_tick:NULL;next_packet=one_more;
    at(START+MS(500),one_more,0);at(START+MS(20000),stop,0);
    drive();check_accounts();assert(packet_count==STREAM && !recoveries);
    LONGLONG sum=0,longest=0;unsigned looks=0;
    for(UINT i=1;i<=packet_count;++i) {
        const LONGLONG delay=packets[i].completed-packets[i].started-packets[i].duration;
        assert(delay>=0);sum+=delay;longest=later(longest,delay);looks+=packets[i].polls;
    }
    seen.mean=sum/STREAM;seen.longest=longest;seen.looks=(double)looks/STREAM;
}
static void completion_delay(void)
{
    static const struct { const char *name;BOOLEAN route;unsigned lose;LONGLONG latency,limit; } cases[]={
        {"polling",FALSE,0,0,MS(1)},
        {"interrupt 10 us after it",TRUE,0,US(10),US(10)},
        {"every fourth interrupt lost",TRUE,4,US(10),MS(1)},
        {"all interrupts lost",TRUE,1,0,MS(1)},
        /* Before the fence can be seen: then the early timer follows. */
        {"interrupt 30 us before it",TRUE,0,-US(30),US(220)},
    };
    LONGLONG polling=0;
    for(BOOLEAN late=0;late<2;++late)for(unsigned c=0;c<sizeof(cases)/sizeof(cases[0]);++c) {
        stream(cases[c].route,late,cases[c].lose,cases[c].latency);
        printf("completion-delay (%s, %s): %u packets of 0.05 to 6.05 ms, end seen after %.3f ms, "
               "at most %.3f ms, %.1f looks each\n",late?"timers up to 1 ms late":"exact timers",
               cases[c].name,STREAM,ms(seen.mean),ms(seen.longest),seen.looks);
        /* Only an end which no interrupt announces depends on the timers. */
        assert(seen.longest<=cases[c].limit+(late && cases[c].limit!=cases[c].latency?MS(1):0));
        if(!c)polling=seen.mean;
        else assert(cases[c].lose==1?seen.mean==polling:seen.mean<polling);
    }
}
/* At any position: a signal without a completion, a route which is closed,
 * and one which is closed with its signal set. */
static void signal_now(LONGLONG unused){(void)unused;if(engine.RouteOpen)KeSetEvent(&engine.CompletionSignal,IO_NO_INCREMENT,FALSE);}
static void close_route(LONGLONG unused){(void)unused;engine.RouteOpen=FALSE;}
static void signal_and_close(LONGLONG unused){signal_now(unused);close_route(0);}
static void route_changes(void)
{
    static const struct { CALL call;const char *name; } changes[]={
        {signal_now,"signal"},{close_route,"close"},{signal_and_close,"signal and close"}};
    start_routed=TRUE;
    for(unsigned c=0;c<sizeof(changes)/sizeof(changes[0]);++c) {
        LONGLONG worst=0;
        script_active();inject=changes[c].call;drive();
        const unsigned total=points;assert(total>500);
        for(unsigned i=0;i<=total;++i) {
            script_active();inject=changes[c].call;inject_at=i;drive();
            check_accounts();check_settled();assert(provider.ack==provider.vote && packet_count==3);
            assert(engine.RouteOpen==(!i || changes[c].call==signal_now));
            for(UINT p=1;p<=packet_count;++p) {
                const LONGLONG delay=packets[p].completed-packets[p].started-packets[p].duration;
                assert(delay>=0 && delay<=(i?MS(1):interrupt.latency));worst=later(worst,delay);
            }
        }
        printf("route-changes (%s): %u positions, packets seen at most %.3f ms after their end\n",
               changes[c].name,total,ms(worst));
    }
    start_routed=FALSE;
}
#endif

int main(void)
{
    setvbuf(stdout,NULL,_IOLBF,0); /* keep the figures of a failed scenario */
    marker_before_platform_work();
    close_during_requests(Events,"events");
    close_during_requests(Rejecting,"polling fallback");
    close_during_requests(Polling,"polling");
    close_before_bind();
    hung_provider(Events,"events");
    hung_provider(Rejecting,"polling fallback");
    hung_provider(Polling,"polling");
#if !TG_EXPECT_BASELINE
    holdoff();
    rail_boundary();
#endif
    first_pull();
    every_position();
    suspend_window();
    recovery_ends_worker();
#if !TG_EXPECT_BASELINE
    completion_delay();
    route_changes();
    /* The scenarios above once more, now with the interrupt. */
    start_routed=TRUE;
    marker_before_platform_work();
    hung_provider(Events,"events, completion interrupt");
    every_position();
    suspend_window();
    recovery_ends_worker();
#endif
    printf("Worker and platform provider in virtual time passed (%s expectations, host substitutes).\n",
           TG_EXPECT_BASELINE?"pre-fix baseline":"fixed");
    return 0;
}
