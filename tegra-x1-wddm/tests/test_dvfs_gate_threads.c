/* SPDX-License-Identifier: MIT
 * Real pthread interleavings around the production DVFS clock step. Compiled
 * by test_dvfs_gate_threads.py from the actual windows/worker.c run loop,
 * windows/dispatch_wait.h, the step_clock/EMC fragments of windows/dvfs.c,
 * TG_GPU_DVFS from windows/dvfs.h and platform/t214_clock.c. The NT
 * dispatcher, PMIC bridge, platform provider and GPU registers are host
 * substitutes. A PMIC transaction can be held pending until the test releases
 * it, as a pending I2C5 IRP is for up to its one-second budget on hardware.
 * Not a Windows kernel, dxgkrnl, GPU, PMIC, timing or device test.
 *
 * TG_EXPECT_BASELINE selects the expectations for a pre-fix revision: the
 * harness then demonstrates the defect instead of its absence. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "t214_clock.h"
#include "pmic.h"

#ifndef TG_EXPECT_BASELINE
#define TG_EXPECT_BASELINE 0
#endif

typedef int32_t NTSTATUS,LONG,INT32;typedef uint32_t ULONG,UINT,UINT32;typedef uint64_t UINT64,ULONGLONG;
typedef int64_t LONGLONG;typedef uint8_t UCHAR,UINT8;
typedef int BOOLEAN,BOOL,KIRQL,KWAIT_REASON,KPROCESSOR_MODE,WAIT_TYPE,EVENT_TYPE,KPRIORITY;
typedef void VOID,*PVOID,*HANDLE;typedef HANDLE *PHANDLE;typedef size_t SIZE_T;
typedef struct { uintptr_t Count; } EX_RUNDOWN_REF;
typedef struct { LONGLONG QuadPart; } LARGE_INTEGER,*PLARGE_INTEGER;
typedef struct { int kind,signaled,manual,depth;pthread_t owner; } OBJECT,KMUTEX,KEVENT,*PKMUTEX,*PKEVENT,*PRKEVENT;
typedef struct { pthread_mutex_t m; int held; } KSPIN_LOCK;
typedef struct { unsigned Attributes; } OBJECT_ATTRIBUTES,*POBJECT_ATTRIBUTES;
typedef void (*PKSTART_ROUTINE)(void *);typedef void *PCLIENT_ID,*PEX_TIMER,*PEXT_CALLBACK,*PEXT_SET_PARAMETERS,*PEXT_CANCEL_PARAMETERS;
typedef void *PEXT_DELETE_PARAMETERS;typedef struct { int unused; } KWAIT_BLOCK,*PKWAIT_BLOCK;
typedef struct _LIST_ENTRY { struct _LIST_ENTRY *Flink,*Blink; } LIST_ENTRY;
#define TRUE 1
#define FALSE 0
#define NTAPI
#define APIENTRY
#define _IRQL_requires_max_(x)
#define _IRQL_requires_(x)
#define PASSIVE_LEVEL 0
#define DISPATCH_LEVEL 2
#define Executive 0
#define KernelMode 0
#define WaitAny 0
#define THREAD_WAIT_OBJECTS 3
#define NotificationEvent 0
#define SynchronizationEvent 1
#define IO_NO_INCREMENT 0
#define SYNCHRONIZE 1
#define OBJ_KERNEL_HANDLE 2
#define EX_TIMER_HIGH_RESOLUTION 1
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_WAIT_0 ((NTSTATUS)0)
#define STATUS_ABANDONED_WAIT_0 ((NTSTATUS)0x80)
#define STATUS_TIMEOUT ((NTSTATUS)0x102)
#define STATUS_PENDING ((NTSTATUS)0x103)
#define STATUS_DEVICE_BUSY ((NTSTATUS)0x80000011)
#define STATUS_UNSUCCESSFUL ((NTSTATUS)0xc0000001)
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xc00000bb)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xc000000d)
#define STATUS_INVALID_DEVICE_REQUEST ((NTSTATUS)0xc0000010)
#define STATUS_DEVICE_DATA_ERROR ((NTSTATUS)0xc000009c)
#define STATUS_DEVICE_NOT_READY ((NTSTATUS)0xc00000a3)
#define STATUS_IO_TIMEOUT ((NTSTATUS)0xc00000b5)
#define STATUS_CANCELLED ((NTSTATUS)0xc0000120)
#define STATUS_INVALID_DEVICE_STATE ((NTSTATUS)0xc0000184)
#define NT_SUCCESS(x) ((NTSTATUS)(x)>=0)
#define PAGED_CODE() ((void)0)
#define InitializeObjectAttributes(a,b,c,d,e) ((a)->Attributes=(c))

/* ---- NT dispatcher substitute (same semantics as test_dispatch_wait_threads.c) ---- */
static pthread_mutex_t dispatcher=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static _Thread_local NTSTATUS thread_exit;
static KMUTEX *tracked_gate;
static unsigned gate_timeouts,gate_acquisitions;
static struct timespec deadline(LONGLONG relative) {
    struct timespec t;assert(relative<=0);clock_gettime(CLOCK_REALTIME,&t);
    t.tv_sec+=(-relative)/10000000;t.tv_nsec+=((-relative)%10000000)*100;
    if(t.tv_nsec>=1000000000){++t.tv_sec;t.tv_nsec-=1000000000;}return t;
}
static int take(OBJECT *o) {
    if(o->kind==1){if(!o->signaled)return 0;if(!o->manual)o->signaled=0;return 1;}
    assert(o->kind==2);
    if(o->depth && !pthread_equal(o->owner,pthread_self()))return 0;
    o->owner=pthread_self();++o->depth;return 1;
}
static NTSTATUS KeWaitForMultipleObjects(ULONG n,PVOID *objects,WAIT_TYPE type,KWAIT_REASON reason,
    KPROCESSOR_MODE mode,BOOLEAN alertable,PLARGE_INTEGER timeout,PKWAIT_BLOCK blocks) {
    (void)reason;(void)mode;assert(n>=1&&n<=3&&type==WaitAny&&!alertable&&!blocks);
    struct timespec end=timeout?deadline(timeout->QuadPart):(struct timespec){0};
    pthread_mutex_lock(&dispatcher);
    for(;;){
        for(ULONG i=0;i<n;++i)if(take(objects[i])){
            if(objects[i]==tracked_gate)++gate_acquisitions;
            pthread_cond_broadcast(&changed);pthread_mutex_unlock(&dispatcher);return STATUS_WAIT_0+i;
        }
        int rc=timeout?pthread_cond_timedwait(&changed,&dispatcher,&end):pthread_cond_wait(&changed,&dispatcher);
        if(rc==ETIMEDOUT){
            for(ULONG i=0;i<n;++i)if(objects[i]==tracked_gate)++gate_timeouts;
            pthread_cond_broadcast(&changed);pthread_mutex_unlock(&dispatcher);return STATUS_TIMEOUT;
        }
        assert(!rc);
    }
}
static NTSTATUS KeWaitForSingleObject(PVOID object,KWAIT_REASON reason,KPROCESSOR_MODE mode,
    BOOLEAN alertable,PLARGE_INTEGER timeout) {
    return KeWaitForMultipleObjects(1,&object,WaitAny,reason,mode,alertable,timeout,NULL);
}
static LONG KeReleaseMutex(PKMUTEX m,BOOLEAN wait) {
    assert(!wait);pthread_mutex_lock(&dispatcher);assert(m->depth&&pthread_equal(m->owner,pthread_self()));
    --m->depth;pthread_cond_broadcast(&changed);pthread_mutex_unlock(&dispatcher);return 0;
}
static void KeInitializeEvent(PKEVENT e,EVENT_TYPE type,BOOLEAN state) {
    *e=(OBJECT){.kind=1,.manual=type==NotificationEvent,.signaled=state};
}
static LONG KeSetEvent(PKEVENT e,KPRIORITY priority,BOOLEAN wait) {
    assert(!priority&&!wait);pthread_mutex_lock(&dispatcher);e->signaled=1;pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&dispatcher);return 0;
}
static void KeClearEvent(PKEVENT e) {
    pthread_mutex_lock(&dispatcher);e->signaled=0;pthread_mutex_unlock(&dispatcher);
}
static LONG KeReadStateEvent(PKEVENT e) {
    pthread_mutex_lock(&dispatcher);int v=e->signaled;pthread_mutex_unlock(&dispatcher);return v;
}
static KIRQL lock_spin(KSPIN_LOCK *lock) {pthread_mutex_lock(&lock->m);assert(!lock->held);lock->held=1;return 0;}
#define KeAcquireSpinLock(lock,irql) (*(irql)=lock_spin(lock))
static void KeReleaseSpinLock(KSPIN_LOCK *lock,KIRQL old) {
    assert(!old&&lock->held);lock->held=0;pthread_mutex_unlock(&lock->m);
}
static LONG InterlockedExchange(volatile LONG *p,LONG value) {
    return __atomic_exchange_n(p,value,__ATOMIC_SEQ_CST);
}
static LONG InterlockedCompareExchange(volatile LONG *p,LONG exchange,LONG compare) {
    __atomic_compare_exchange_n(p,&compare,exchange,0,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);return compare;
}
static BOOLEAN IsListEmpty(const LIST_ENTRY *head){return head->Flink==head;}
static void InitializeListHead(LIST_ENTRY *head){head->Flink=head->Blink=head;}

/* ---- Worker-visible engine/hardware state. Actual queue and worker
 * declarations come from work_queue.h and worker.h below. ---- */
#define TEGRA_GPU_CONTEXT_H
#define TEGRA_GPU_PAGING_BUFFER_H
#define TG_GPU_COMMAND_SNAPSHOT_H
#define TG_GPU_PLATFORM_IO_H
#define TG_GPU_WINDOWS_HARDWARE_H
#define TG_GPU_WINDOWS_DVFS_H
typedef struct _TG_GPU_PLATFORM TG_GPU_PLATFORM;
typedef struct _TG_GPU_CONTEXT_ENGINE {
    KSPIN_LOCK Lock;
    BOOLEAN UserdBar1Ready,Stopping,RecoveryPending,Resetting;
    PVOID Active,Notification;
    struct { BOOLEAN referenced; } Channel;
} TG_GPU_CONTEXT_ENGINE;
typedef struct { TG_GPU_CONTEXT_ENGINE *Engine; } TG_GPU_CONTEXT_WORK;
typedef struct TG_GPU_COMMAND_SNAPSHOT TG_GPU_COMMAND_SNAPSHOT;
typedef struct { int unused; } DXGKARG_SUBMITCOMMANDVIRTUAL,DXGKARG_PREEMPTCOMMAND;
struct tg_gpu_command_info;
enum tg_gpu_execution_source { TestExecution };
enum { TgGpuRecoveryWorker };
#include TG_DVFS_STRUCT_FRAGMENT
struct tg_gpu_status { uint32_t target_khz,measured_khz,rail_uv,clock_result; };
typedef struct _TG_GPU_HARDWARE {
    TG_GPU_CONTEXT_ENGINE *Engine;
    struct tg_gpu_power_io Io;
    struct tg_gpu_power Power;
    struct tg_gpu_clock Clock;
    struct tg_gpu_status Status;
    TG_GPU_DVFS Dvfs;
    BOOLEAN Ready;
} TG_GPU_HARDWARE;
#include "worker.h"

/* ---- Host GPU registers (subset of tests/test_clock.c) ---- */
static uint32_t registers[0x140000/4];
static uint8_t rail_code=110;
static uint32_t pmic_transactions,pmic_under_gate,platform_requests,platform_under_gate,emc_acks;
static int pmic_hold_armed,pmic_held,pmic_release,close_on_pll_select;
static uint32_t pmic_after_select,fail_counter_khz;
static int pll_selected;
static TG_GPU_HARDWARE hardware;
static TG_GPU_WORK_QUEUE queue;
static TG_GPU_CONTEXT_ENGINE engine;
static TG_GPU_WORKER worker;

static int self_holds_gate(void)
{
    pthread_mutex_lock(&dispatcher);
    int held=queue.DispatchGate.depth && pthread_equal(queue.DispatchGate.owner,pthread_self());
    pthread_mutex_unlock(&dispatcher);return held;
}
/* The two rollback registers belong to the PLL programming step. */
static unsigned rollback_reads_outside_gate;
static uint32_t read_reg(void *ctx,uint32_t address)
{
    (void)ctx;
    if ((address == 0x57137004 || address == 0x57137010) && !self_holds_gate())
        ++rollback_reads_outside_gate;
    if(address==0x7000f930)return 1659u;
    if(address==0x7000fb04)return 0u;
    if(address>=0x7000fb88 && address<=0x7000fb90)return (3u>>((address-0x7000fb88)/4))&1u;
    assert(address>=0x57000000 && address<0x57140000);
    return registers[(address-0x57000000)/4];
}
static void write_reg(void *ctx,uint32_t address,uint32_t value)
{
    (void)ctx;
    assert(address>=0x57000000 && address<0x57140000);
    registers[(address-0x57000000)/4]=value;
    if(address==0x57137100 && (value&1u)) {
        pll_selected=1;
        if(close_on_pll_select)(VOID)InterlockedExchange(&hardware.Dvfs.Configured,0);
    }
    if(address==0x57137000 && (value&1)) {
        registers[0x137014/4]|=1u<<31;
        registers[0x137018/4]|=20u<<24;
    }
    if(address==0x57134124 && value==0x00110320) {
        uint32_t coeff=registers[0x137004/4];
        uint32_t m=coeff&0xff,n=(coeff>>8)&0xff,p=(coeff>>16)&0x3f;
        assert(m==1 && p);
        const uint32_t khz=38400u*n/m/p/2u;
        registers[0x134128/4]=khz==fail_counter_khz?100u:khz/48u;
    }
}
static void pmic_transaction(void)
{
    if(self_holds_gate())++pmic_under_gate;
    ++pmic_transactions;
    if(pll_selected)++pmic_after_select;
}
static bool read_pmic(void *ctx,uint8_t address,uint8_t reg,uint8_t *value)
{
    (void)ctx;assert(address==0x33);pmic_transaction();
    *value=reg==0x23?rail_code:0x41;return true;
}
static int close_on_rail_write;
static bool write_pmic(void *ctx,uint8_t address,uint8_t reg,uint8_t value)
{
    (void)ctx;assert(address==0x33 && reg==0x23);pmic_transaction();
    pthread_mutex_lock(&dispatcher);
    if(pmic_hold_armed) {
        /* A pending regulator IRP: the caller is blocked in the platform wait. */
        pmic_hold_armed=0;pmic_held=1;pthread_cond_broadcast(&changed);
        while(!pmic_release)pthread_cond_wait(&changed,&dispatcher);
        pmic_held=0;
    }
    pthread_mutex_unlock(&dispatcher);
    if(close_on_rail_write)(VOID)InterlockedExchange(&hardware.Dvfs.Configured,0);
    rail_code=value;return true;
}
static void delay(void *ctx,uint32_t us){(void)ctx;(void)us;}

/* ---- Platform provider substitutes used by the sliced EMC helpers ---- */
static NTSTATUS platform_request(struct tg_gpu_pmic_request *op)
{
    if(self_holds_gate())++platform_under_gate;
    ++platform_requests;
    if(op->reg==TG_GPU_PMIC_REPORT_EMC_ACK)++emc_acks;
    return STATUS_SUCCESS;
}
static NTSTATUS TgGpuPlatformTryRequest(TG_GPU_PLATFORM *p,struct tg_gpu_pmic_request *op)
{(void)p;return platform_request(op);}
static NTSTATUS TgGpuPlatformTryVoteRequest(TG_GPU_PLATFORM *p,struct tg_gpu_pmic_request *op,ULONG *g)
{(void)p;(void)g;return platform_request(op);}
static NTSTATUS TgGpuPlatformTryEventRequest(TG_GPU_PLATFORM *p,struct tg_gpu_pmic_request *op,ULONG e,ULONG *g)
{(void)p;(void)e;(void)g;return platform_request(op);}
static VOID legacy_report(TG_GPU_DVFS *d,const TG_GPU_HARDWARE *h,ULONGLONG now)
{(void)d;(void)h;(void)now;assert(!"event-driven model has no legacy report");}

static ULONGLONG now_us(void);
#define query_now_us now_us
#include TG_DVFS_CONSTANTS_FRAGMENT
#include TG_DVFS_REQUEST_FRAGMENT
#include TG_DVFS_EMC_FAILURE_FRAGMENT
#include TG_DVFS_EMC_FRAGMENT
#include TG_DVFS_STEP_FRAGMENT

/* ---- TgGpuDvfsStep model: production event-driven status propagation
 * (Configured/Ready guards, a fresh platform budget, then step_clock's status
 * returned unchanged). ---- */
static unsigned dvfs_steps;
static ULONGLONG now_us(void)
{
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
    return (ULONGLONG)t.tv_sec*1000000ull+(ULONGLONG)t.tv_nsec/1000ull;
}
static NTSTATUS TgGpuDvfsStep(TG_GPU_HARDWARE *h,TG_GPU_WORK_QUEUE *q,BOOLEAN woke)
{
    if(!InterlockedCompareExchange(&h->Dvfs.Configured,0,0))return STATUS_SUCCESS;
    if(!q->Engine || !h->Ready)return STATUS_SUCCESS;
    pthread_mutex_lock(&dispatcher);++dvfs_steps;pthread_cond_broadcast(&changed);pthread_mutex_unlock(&dispatcher);
#if !TG_EXPECT_BASELINE
    h->Dvfs.StepPlatformUs=0;
#endif
    return step_clock(h,q,woke,now_us(),FALSE,FALSE);
}
static void TgGpuDvfsArmPlatformEvent(TG_GPU_DVFS *d,PRKEVENT s,BOOLEAN busy){(void)d;(void)s;(void)busy;}
static PLARGE_INTEGER TgGpuDvfsWaitTimeout(const TG_GPU_DVFS *d,LARGE_INTEGER *s){(void)d;s->QuadPart=-10000;return s;}
static void TgGpuDvfsNoteServiceBegin(TG_GPU_DVFS *d){(void)d;}
static void TgGpuDvfsNoteServiceComplete(TG_GPU_DVFS *d){(void)d;}
static void TgGpuPlatformEventCancel(PVOID p){(void)p;}
static unsigned recoveries;static NTSTATUS recovery_reason;
NTSTATUS TgGpuServiceWorkQueue(TG_GPU_WORK_QUEUE *q,const struct tg_gpu_power_io *io,const struct tg_gpu_power *p)
{(void)q;(void)io;(void)p;assert(!"no work is admitted in this harness");return STATUS_UNSUCCESSFUL;}
static NTSTATUS TgGpuRequestEngineRecoveryAt(TG_GPU_CONTEXT_ENGINE *e,NTSTATUS status,int source,
    const DXGKARG_SUBMITCOMMANDVIRTUAL *a)
{
    assert(e==&engine && source==TgGpuRecoveryWorker && !a);
    pthread_mutex_lock(&dispatcher);++recoveries;recovery_reason=status;pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&dispatcher);return STATUS_SUCCESS;
}
static void TgGpuStartFaultWork(TG_GPU_CONTEXT_ENGINE *e){assert(e==&engine);}

typedef struct { pthread_t thread;PKSTART_ROUTINE routine;PVOID argument;int done,joined; } THREAD;
static void *thread_main(void *arg) {
    THREAD *t=arg;thread_exit=STATUS_SUCCESS;t->routine(t->argument);
    assert(thread_exit==worker.Failure);
    pthread_mutex_lock(&dispatcher);t->done=1;pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&dispatcher);return NULL;
}
static NTSTATUS PsCreateSystemThread(PHANDLE out,ULONG access,POBJECT_ATTRIBUTES attr,HANDLE process,
    PCLIENT_ID client,PKSTART_ROUTINE routine,PVOID argument) {
    assert(access==SYNCHRONIZE&&attr->Attributes==OBJ_KERNEL_HANDLE&&!process&&!client);
    THREAD *t=calloc(1,sizeof(*t));assert(t);t->routine=routine;t->argument=argument;
    assert(!pthread_create(&t->thread,NULL,thread_main,t));*out=t;return STATUS_SUCCESS;
}
#define LOW_REALTIME_PRIORITY 16
static PVOID KeGetCurrentThread(void){return &thread_exit;}
static KPRIORITY KeSetPriorityThread(PVOID t,KPRIORITY priority)
{assert(t==&thread_exit&&priority==LOW_REALTIME_PRIORITY);return 8;}
static NTSTATUS PsTerminateSystemThread(NTSTATUS status){thread_exit=status;return STATUS_SUCCESS;}
static NTSTATUS ZwWaitForSingleObject(HANDLE handle,BOOLEAN alertable,PLARGE_INTEGER timeout) {
    THREAD *t=handle;assert(!alertable&&timeout);
    struct timespec end=deadline(timeout->QuadPart);pthread_mutex_lock(&dispatcher);
    while(!t->done){int rc=pthread_cond_timedwait(&changed,&dispatcher,&end);
        if(rc==ETIMEDOUT){pthread_mutex_unlock(&dispatcher);return STATUS_TIMEOUT;}assert(!rc);}
    pthread_mutex_unlock(&dispatcher);if(!t->joined){assert(!pthread_join(t->thread,NULL));t->joined=1;}
    return STATUS_SUCCESS;
}
static NTSTATUS ZwClose(HANDLE handle){THREAD *t=handle;assert(t->joined&&t->done);free(t);return STATUS_SUCCESS;}
static PEX_TIMER ExAllocateTimer(PEXT_CALLBACK a,PVOID b,ULONG c){(void)a;(void)b;(void)c;return NULL;}
static BOOLEAN ExSetTimer(PEX_TIMER a,LONGLONG b,LONGLONG c,PEXT_SET_PARAMETERS d)
{(void)a;(void)b;(void)c;(void)d;abort();}
static BOOLEAN ExCancelTimer(PEX_TIMER a,PEXT_CANCEL_PARAMETERS b){(void)a;(void)b;abort();}
static BOOLEAN ExDeleteTimer(PEX_TIMER a,BOOLEAN b,BOOLEAN c,PEXT_DELETE_PARAMETERS d)
{(void)a;(void)b;(void)c;(void)d;abort();}
/* Event 13 and the completion interrupt are off, as by default. */
typedef struct { ULONG Flags; } TG_GPU_SUBMISSION_TIMING;
enum { TgGpuTimingLoopActive=1,TgGpuTimingLoopMarker=2,TgGpuTimingLoopWake=4,TgGpuTimingLoopSignal=8,
    TgGpuTimingLoopCompletion=16 };
#define TgGpuCompletionSignal(engine) ((void)(engine),(PKEVENT)NULL)
#define TgGpuBeginTiming(sample,kind) ((void)(sample),(TG_GPU_SUBMISSION_TIMING *)NULL)
#define TgGpuMarkTiming(sample,slot) ((void)(sample))
#define TgGpuEndTiming(sample,status) ((void)(sample))
#include TG_WORKER_SOURCE

/* ---- Scenarios ---- */
#define KHZ_LOW 460800u
#define UV_LOW 590000u
#define KHZ_HIGH 768000u
#define UV_HIGH 800000u
static const struct tg_gpu_power_io host_io={NULL,read_reg,write_reg,read_pmic,write_pmic,delay,NULL};

static void setup(uint32_t from_khz,uint32_t from_uv,uint32_t to_khz,uint32_t to_uv)
{
    assert(!worker.Thread);
    memset(registers,0,sizeof(registers));
    registers[0]=0x12e000b1;registers[0x137000/4]=2;registers[0x20798/4]=0x105;registers[0x20160/4]=0x00220000;
    rail_code=110;
    memset(&hardware,0,sizeof(hardware));memset(&queue,0,sizeof(queue));memset(&worker,0,sizeof(worker));
    memset(&engine,0,sizeof(engine));
    pthread_mutex_init(&engine.Lock.m,NULL);pthread_mutex_init(&queue.Lock.m,NULL);
    engine.UserdBar1Ready=TRUE;
    queue.Engine=&engine;queue.DispatchGate.kind=2;InitializeListHead(&queue.Pending);
    KeInitializeEvent(&queue.Stop,NotificationEvent,FALSE);KeInitializeEvent(&queue.Wake,SynchronizationEvent,FALSE);
    tracked_gate=&queue.DispatchGate;
    hardware.Engine=&engine;hardware.Io=host_io;hardware.Ready=TRUE;
    hardware.Power=(struct tg_gpu_power){.owned=true,.ready=true,.pmic_address=0x33};
    assert(tg_gpu_clock_start(&hardware.Io,&hardware.Power,TG_GPU_LOW_POWER_KHZ,&hardware.Clock)==TG_GPU_CLOCK_OK);
    assert(tg_gpu_clock_set_rate(&hardware.Io,&hardware.Power,from_khz,from_uv,&hardware.Clock)==TG_GPU_CLOCK_OK);
    assert(hardware.Clock.target_khz==from_khz && hardware.Clock.rail_uv==from_uv);
    TG_GPU_DVFS *d=&hardware.Dvfs;
    d->Mode=TgGpuDvfsFixed;d->BootKhz=to_khz;d->BootUv=to_uv;
    d->EventDriven=TRUE;d->EvtSeq=1;d->TempValid=TRUE;d->ThermalRange=2;d->EmcKhz=1600000u;
    d->SafeOpp=tg_gpu_clock_hiopt_index(TG_GPU_HIOPT_SAFE_KHZ);d->MaxOpp=TG_GPU_HIOPT_OPP_COUNT-1u;
    /* One EMC vote waits for the acknowledgement that follows a verified rate. */
    d->EmcVoteSupported=TRUE;d->EmcVoteWord=7;d->EmcAckWord=6;d->EmcFloorUv=UV_LOW;
    d->Configured=1;
    pmic_transactions=pmic_under_gate=platform_requests=platform_under_gate=emc_acks=0;
    pmic_hold_armed=pmic_held=pmic_release=close_on_pll_select=pll_selected=0;pmic_after_select=0;
    /* Exclude the boot and initial clock setup above. */
    rollback_reads_outside_gate=0;
    fail_counter_khz=0;
    gate_timeouts=gate_acquisitions=0;recoveries=0;recovery_reason=STATUS_SUCCESS;dvfs_steps=0;
}
static void await(int *flag)
{
    struct timespec end=deadline(-50000000LL);pthread_mutex_lock(&dispatcher);
    while(!*flag)assert(pthread_cond_timedwait(&changed,&dispatcher,&end)==0);
    pthread_mutex_unlock(&dispatcher);
}
static void await_count(unsigned *counter,unsigned n)
{
    struct timespec end=deadline(-50000000LL);pthread_mutex_lock(&dispatcher);
    while(*counter<n)assert(pthread_cond_timedwait(&changed,&dispatcher,&end)==0);
    pthread_mutex_unlock(&dispatcher);
}
static __attribute__((unused)) int worker_done(void)
{
    pthread_mutex_lock(&dispatcher);int done=((THREAD *)worker.Thread)->done;pthread_mutex_unlock(&dispatcher);
    return done;
}
static void await_transition(uint32_t khz,uint32_t uv)
{
    for(int i=0;i<5000;++i) {
        pthread_mutex_lock(&dispatcher);
        int ok=__atomic_load_n(&hardware.Status.target_khz,__ATOMIC_SEQ_CST)==khz &&
               __atomic_load_n(&hardware.Status.rail_uv,__ATOMIC_SEQ_CST)==uv;
        pthread_mutex_unlock(&dispatcher);
        if(ok)return;
        struct timespec pause={0,1000000};nanosleep(&pause,NULL);
    }
    assert(!"transition did not complete");
}
static double elapsed_ms(struct timespec a,struct timespec b)
{
    return (double)(b.tv_sec-a.tv_sec)*1000.0+(double)(b.tv_nsec-a.tv_nsec)/1e6;
}
static void release_pmic(void)
{
    pthread_mutex_lock(&dispatcher);pmic_release=1;pthread_cond_broadcast(&changed);pthread_mutex_unlock(&dispatcher);
}

/* H6: the worker is inside a pending regulator write for a V-up/F-up step.
 * Submission (submit_ddi.c), NVDEC stop (nvdec_adapter.c) and the reset
 * backend (reset_backend.c) each wait for DispatchGate with TgGpuWaitForGate
 * and the production one-second budget. */
static void scenario_pmic_holds_gate(void)
{
    struct timespec t0,t1;NTSTATUS submit,reset;
    setup(KHZ_LOW,UV_LOW,KHZ_HIGH,UV_HIGH);
    pmic_hold_armed=1;
    assert(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);
    await(&pmic_held);
    clock_gettime(CLOCK_MONOTONIC,&t0);
    submit=TgGpuWaitForGate(&queue.DispatchGate,&queue.Stop);
    if(submit==STATUS_SUCCESS)(VOID)KeReleaseMutex(&queue.DispatchGate,FALSE);
    reset=TgGpuWaitForGate(&queue.DispatchGate,NULL);
    if(reset==STATUS_SUCCESS)(VOID)KeReleaseMutex(&queue.DispatchGate,FALSE);
    clock_gettime(CLOCK_MONOTONIC,&t1);
    printf("pmic-holds-gate: submit=0x%08x reset=0x%08x waited=%.0fms pmic_under_gate=%u\n",
           (unsigned)submit,(unsigned)reset,elapsed_ms(t0,t1),pmic_under_gate);
    release_pmic();
    await_transition(KHZ_HIGH,UV_HIGH);
    assert(TgGpuStopWorkerEx(&worker,NULL)==STATUS_SUCCESS);
    assert(hardware.Clock.running && hardware.Clock.target_khz==KHZ_HIGH &&
           hardware.Clock.measured_khz==KHZ_HIGH && hardware.Clock.rail_uv==UV_HIGH);
    assert(rail_code==(UV_HIGH-250000u)/5000u && hardware.Dvfs.Transitions==1 && emc_acks==1);
    assert(recoveries==0 && NT_SUCCESS(queue.Failure));
#if TG_EXPECT_BASELINE
    assert(submit==STATUS_IO_TIMEOUT && reset==STATUS_IO_TIMEOUT && pmic_under_gate>0);
#else
    assert(submit==STATUS_SUCCESS && reset==STATUS_SUCCESS);
    assert(pmic_under_gate==0 && platform_under_gate==0);
#endif
}

/* Another bounded DispatchGate owner (an NVDEC frame, dock clock switch or
 * admission) outlasts the worker's one-second wait for an idle F-down step. */
static void scenario_gate_contention(void)
{
    setup(KHZ_HIGH,UV_HIGH,KHZ_LOW,UV_LOW);
    assert(TgGpuWaitForGate(&queue.DispatchGate,NULL)==STATUS_SUCCESS);
    assert(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);
    await_count(&gate_timeouts,1);
#if TG_EXPECT_BASELINE
    /* The step's STATUS_IO_TIMEOUT ends the worker: queue failed and paused,
     * recovery requested (a TDR) although no GPU work or fault existed. */
    await_count(&recoveries,1);
    { struct timespec end=deadline(-20000000LL);pthread_mutex_lock(&dispatcher);
      while(!((THREAD *)worker.Thread)->done)assert(pthread_cond_timedwait(&changed,&dispatcher,&end)==0);
      pthread_mutex_unlock(&dispatcher); }
    printf("gate-contention: worker exited, recovery=0x%08x queue.Failure=0x%08x paused=%d\n",
           (unsigned)recovery_reason,(unsigned)queue.Failure,queue.Paused);
    assert(recovery_reason==STATUS_IO_TIMEOUT && queue.Failure==STATUS_IO_TIMEOUT && queue.Paused);
    (VOID)KeReleaseMutex(&queue.DispatchGate,FALSE);
    assert(TgGpuStopWorkerEx(&worker,NULL)==STATUS_SUCCESS);
    assert(hardware.Clock.target_khz==KHZ_HIGH);
#else
    assert(!worker_done());
    assert(recoveries==0 && NT_SUCCESS(queue.Failure) && !queue.Paused);
    assert(hardware.Clock.target_khz==KHZ_HIGH && hardware.Clock.rail_uv==UV_HIGH);
    printf("gate-contention: worker alive after %u gate timeout(s), recoveries=%u\n",gate_timeouts,recoveries);
    (VOID)KeReleaseMutex(&queue.DispatchGate,FALSE);
    await_transition(KHZ_LOW,UV_LOW);
    assert(TgGpuStopWorkerEx(&worker,NULL)==STATUS_SUCCESS);
    assert(hardware.Clock.running && hardware.Clock.target_khz==KHZ_LOW && hardware.Clock.rail_uv==UV_LOW);
    assert(rail_code==(UV_LOW-250000u)/5000u && hardware.Dvfs.Transitions==1);
    assert(dvfs_steps>=2 && recovery_reason==STATUS_SUCCESS);
    assert(recoveries==0 && pmic_under_gate==0 && platform_under_gate==0);
#endif
}

/* StopWorkerEx or a reset closes DVFS admission while the PLL step runs. */
static void scenario_close_during_pll(void)
{
    setup(KHZ_HIGH,UV_HIGH,KHZ_LOW,UV_LOW);
    close_on_pll_select=1;
    NTSTATUS status=step_clock(&hardware,&queue,FALSE,now_us(),FALSE,FALSE);
    printf("close-during-pll: status=0x%08x pmic_after_select=%u rail=%u acks=%u\n",
           (unsigned)status,pmic_after_select,hardware.Clock.rail_uv,emc_acks);
    assert(status==STATUS_SUCCESS && hardware.Clock.running && hardware.Clock.target_khz==KHZ_LOW);
#if TG_EXPECT_BASELINE
    assert(pmic_after_select>0 && hardware.Clock.rail_uv==UV_LOW && pmic_under_gate>0);
#else
    /* No further platform I/O delays the join; the higher rail is safe. */
    assert(pmic_after_select==0 && emc_acks==0 && hardware.Clock.rail_uv==UV_HIGH);
    assert(rail_code==(UV_HIGH-250000u)/5000u && pmic_under_gate==0);
#endif
}

#if !TG_EXPECT_BASELINE
/* Admission can close after the worker entered the step or during PMIC I/O. */
static void scenario_close_around_rail(void)
{
    setup(KHZ_LOW,UV_LOW,KHZ_HIGH,UV_HIGH);
    (VOID)InterlockedExchange(&hardware.Dvfs.Configured,0);
    assert(step_clock(&hardware,&queue,FALSE,now_us(),FALSE,FALSE)==STATUS_SUCCESS);
    assert(!pmic_transactions && !platform_requests && !gate_acquisitions);
    assert(hardware.Clock.target_khz==KHZ_LOW && hardware.Clock.rail_uv==UV_LOW);

    setup(KHZ_HIGH,UV_HIGH,KHZ_LOW,UV_LOW);
    close_on_rail_write=1;
    assert(step_clock(&hardware,&queue,FALSE,now_us(),FALSE,FALSE)==STATUS_SUCCESS);
    close_on_rail_write=0;
    assert(!hardware.Dvfs.Configured && !platform_requests && !emc_acks);
    assert(hardware.Clock.target_khz==KHZ_LOW && hardware.Clock.rail_uv==UV_LOW);
    assert(hardware.Dvfs.EmcVoteWord!=hardware.Dvfs.EmcAckWord);
}
#endif

/* A recovery request paused the queue: no rail transaction may start. */
static void scenario_recovery_pending(void)
{
    setup(KHZ_LOW,UV_LOW,KHZ_HIGH,UV_HIGH);
    queue.Paused=TRUE;engine.RecoveryPending=TRUE;
    NTSTATUS status=step_clock(&hardware,&queue,FALSE,now_us(),FALSE,FALSE);
    assert(status==STATUS_SUCCESS && pmic_transactions==0 && platform_requests==0);
    assert(hardware.Clock.target_khz==KHZ_LOW && hardware.Clock.rail_uv==UV_LOW);
#if !TG_EXPECT_BASELINE
    assert(gate_acquisitions==0 && hardware.Dvfs.ClockRetryDueUs);
#endif
}

/* Stop still wins over a held gate; deferral applies to timeout only. */
static void scenario_stop_wins(void)
{
    setup(KHZ_HIGH,UV_HIGH,KHZ_LOW,UV_LOW);
    assert(TgGpuWaitForGate(&queue.DispatchGate,NULL)==STATUS_SUCCESS);
    (VOID)KeSetEvent(&queue.Stop,IO_NO_INCREMENT,FALSE);
    NTSTATUS status=step_clock(&hardware,&queue,FALSE,now_us(),FALSE,FALSE);
    (VOID)KeReleaseMutex(&queue.DispatchGate,FALSE);
    assert(status==STATUS_CANCELLED && pmic_transactions==0 && hardware.Clock.target_khz==KHZ_HIGH);
}

/* A pending EMC vote at an unchanged clock: GPCCLK is measured under the
 * gate, then the vote is acknowledged by a platform request. */
static void scenario_emc_ack_unchanged(void)
{
    setup(KHZ_LOW,UV_LOW,KHZ_LOW,UV_LOW);
    NTSTATUS status=step_clock(&hardware,&queue,FALSE,now_us(),TRUE,FALSE);
    assert(status==STATUS_SUCCESS && gate_acquisitions==1 && emc_acks==1 && pmic_transactions==0);
    assert(hardware.Dvfs.EmcAckWord==7 && hardware.Clock.measured_khz==KHZ_LOW);
#if TG_EXPECT_BASELINE
    assert(platform_under_gate==1);
#else
    assert(platform_under_gate==0);
#endif
}

#if !TG_EXPECT_BASELINE
/* ---- A V-up whose PLL step did not follow ----
 * A raised EMC floor at an unchanged frequency is a V-up before DispatchGate
 * and a PLL step under it that only recalibrates. When the PLL step does not
 * run, or runs and is rolled back, the rail already equals the request while
 * the PLL keeps the calibration of the lower voltage. */
#define KHZ_MID 614400u
#define UV_FLOOR 630000u
#define UV_FLOOR_HIGH 740000u
static void vote_floor(uint32_t sequence,uint32_t uv)
{
    hardware.Dvfs.EmcFloorUv=uv;
    hardware.Dvfs.EmcVoteWord=(sequence<<8)|((uv-250000u)/5000u);
}
static void set_channel_referenced(BOOLEAN referenced)
{
    KIRQL irql;
    KeAcquireSpinLock(&engine.Lock,&irql);engine.Channel.referenced=referenced;
    KeReleaseSpinLock(&engine.Lock,irql);
}
static void *try_emc_floor(void *unused)
{
    (void)unused;
    assert(step_clock(&hardware,&queue,FALSE,now_us(),TRUE,FALSE)==STATUS_SUCCESS);
    return NULL;
}

/* A pending memory-clock vote can raise the rail without changing GPCCLK.
 * If another owner held the gate, only the PMIC step was completed. */
static void scenario_emc_resume_after_raise(void)
{
    pthread_t attempt;
    setup(KHZ_LOW,UV_LOW,KHZ_LOW,UV_LOW);
    const uint32_t floor=tg_gpu_clock_emc_floor_uv(1659u,2500000u);
    assert(floor==UV_FLOOR);
    vote_floor(7u,floor);
    const int32_t original=hardware.Clock.external_calibration;
    assert(TgGpuWaitForGate(&queue.DispatchGate,NULL)==STATUS_SUCCESS);
    assert(pthread_create(&attempt,NULL,try_emc_floor,NULL)==0);
    assert(pthread_join(attempt,NULL)==0);
    (VOID)KeReleaseMutex(&queue.DispatchGate,FALSE);
    assert(gate_timeouts==1 && !emc_acks && !pll_selected);
    assert(!rollback_reads_outside_gate);
    assert(hardware.Clock.rail_uv==floor && hardware.Clock.external_calibration==original);
    const unsigned calls=pmic_transactions;
    assert(step_clock(&hardware,&queue,FALSE,now_us(),TRUE,FALSE)==STATUS_SUCCESS);
    fprintf(stderr,"EMC retry: rail=%u, calibration=%d -> %d, PLL selected=%d, ACKs=%u\n",
            hardware.Clock.rail_uv,original,hardware.Clock.external_calibration,pll_selected,emc_acks);
    assert(pll_selected && hardware.Clock.external_calibration!=original);
    assert(emc_acks==1 && hardware.Dvfs.Transitions==1 && hardware.Clock.measured_khz==KHZ_LOW);
    assert(!rollback_reads_outside_gate);
    assert(!pmic_under_gate && !platform_under_gate && pmic_transactions==calls);
    assert(step_clock(&hardware,&queue,FALSE,now_us(),FALSE,FALSE)==STATUS_SUCCESS);
    assert(emc_acks==1 && hardware.Dvfs.Transitions==1 && pmic_transactions==calls);
}

/* The same state without a gate timeout: a channel becomes referenced while
 * the regulator write is pending, so the check under the gate holds the
 * clock after the V-up. Returns the calibration that is still programmed. */
static int32_t raise_then_hold(void)
{
    pthread_t attempt;
    setup(KHZ_LOW,UV_LOW,KHZ_LOW,UV_LOW);
    vote_floor(7u,UV_FLOOR);
    const int32_t original=hardware.Clock.external_calibration;
    pmic_hold_armed=1;
    assert(pthread_create(&attempt,NULL,try_emc_floor,NULL)==0);
    await(&pmic_held);
    set_channel_referenced(TRUE);
    release_pmic();
    assert(pthread_join(attempt,NULL)==0);
    set_channel_referenced(FALSE);
    assert(gate_acquisitions==1 && !gate_timeouts && !pll_selected && !emc_acks && !platform_requests);
    assert(!rollback_reads_outside_gate);
    assert(hardware.Clock.rail_uv==UV_FLOOR && rail_code==(UV_FLOOR-250000u)/5000u);
    assert(hardware.Clock.external_calibration==original && !hardware.Dvfs.Transitions);
    return original;
}

static void scenario_emc_resume_after_hold(void)
{
    const int32_t original=raise_then_hold();
    /* The raised rail alone does not answer the vote. */
    acknowledge_emc(&hardware.Dvfs,&hardware);
    assert(!emc_acks && !platform_requests);
    const unsigned calls=pmic_transactions;
    assert(step_clock(&hardware,&queue,FALSE,now_us(),TRUE,FALSE)==STATUS_SUCCESS);
    assert(pll_selected && hardware.Clock.external_calibration!=original);
    assert(emc_acks==1 && hardware.Dvfs.EmcAckWord==hardware.Dvfs.EmcVoteWord);
    assert(hardware.Dvfs.Transitions==1 && hardware.Clock.measured_khz==KHZ_LOW);
    assert(pmic_transactions==calls && !pmic_under_gate && !platform_under_gate);
}

/* The provider goes away with the raised rail in place. Local control keeps
 * that rail and only programs the local PLL: it recalibrates for the rail
 * with no PMIC or provider request and acknowledges nothing. With the
 * provider back the clock is unchanged, and the vote is answered. */
static void scenario_local_recalibration(void)
{
    const int32_t original=raise_then_hold();
    TG_GPU_DVFS *d=&hardware.Dvfs;
    const unsigned calls=pmic_transactions;
    d->ProviderDown=TRUE;
    assert(step_clock(&hardware,&queue,FALSE,now_us(),FALSE,FALSE)==STATUS_SUCCESS);
    assert(pll_selected && hardware.Clock.external_calibration!=original && d->Transitions==1);
    assert(hardware.Clock.rail_uv==UV_FLOOR && pmic_transactions==calls);
    assert(!platform_requests && !emc_acks && !pmic_under_gate);
    d->ProviderDown=FALSE;
    pll_selected=0;
    assert(step_clock(&hardware,&queue,FALSE,now_us(),TRUE,FALSE)==STATUS_SUCCESS);
    assert(!pll_selected && emc_acks==1 && d->Transitions==1 && pmic_transactions==calls);
    assert(!platform_under_gate);
}

/* An F-up carries the V-up of a pending EMC floor. Its PLL step fails the
 * counter check and is rolled back under the raised rail; the vote is
 * rejected. The policy then returns to the old frequency and the provider
 * votes for the same floor again: the rail is already there. */
static void scenario_emc_revote_after_rollback(void)
{
    setup(KHZ_LOW,UV_LOW,KHZ_MID,UV_LOW);
    TG_GPU_DVFS *d=&hardware.Dvfs;
    vote_floor(7u,UV_FLOOR_HIGH);
    const uint32_t rejected=d->EmcVoteWord;
    const int32_t original=hardware.Clock.external_calibration;
    fail_counter_khz=KHZ_MID;
    assert(step_clock(&hardware,&queue,FALSE,now_us(),TRUE,FALSE)==STATUS_SUCCESS);
    fail_counter_khz=0;
    assert(d->Rollbacks==1 && !d->Transitions && !emc_acks && !pmic_under_gate);
    assert(d->EmcFailedWord==rejected && d->EmcVoteWord==d->EmcAckWord);
    assert(hardware.Clock.running && hardware.Clock.target_khz==KHZ_LOW &&
           hardware.Clock.measured_khz==KHZ_LOW && hardware.Clock.rail_uv==UV_FLOOR_HIGH);
    assert(hardware.Clock.external_calibration==original);
    d->BootKhz=KHZ_LOW;
    vote_floor(8u,UV_FLOOR_HIGH);
    pll_selected=0;
    const unsigned calls=pmic_transactions;
    assert(step_clock(&hardware,&queue,FALSE,now_us(),TRUE,FALSE)==STATUS_SUCCESS);
    fprintf(stderr,"EMC revote after rollback: rail=%u, calibration=%d -> %d, PLL selected=%d, ACKs=%u\n",
            hardware.Clock.rail_uv,original,hardware.Clock.external_calibration,pll_selected,emc_acks);
    assert(pll_selected && hardware.Clock.external_calibration!=original);
    assert(emc_acks==1 && d->EmcAckWord==d->EmcVoteWord && d->Transitions==1 && d->Rollbacks==1);
    assert(hardware.Clock.target_khz==KHZ_LOW && hardware.Clock.measured_khz==KHZ_LOW);
    assert(pmic_transactions==calls && !pmic_under_gate && !platform_under_gate);
}

/* Stop wins at the gate after the V-up as well. This generation ends with
 * the raised rail, the PLL untouched and the vote unanswered. */
static void scenario_stop_after_raise(void)
{
    setup(KHZ_LOW,UV_LOW,KHZ_LOW,UV_LOW);
    vote_floor(7u,UV_FLOOR);
    const int32_t original=hardware.Clock.external_calibration;
    assert(TgGpuWaitForGate(&queue.DispatchGate,NULL)==STATUS_SUCCESS);
    (VOID)KeSetEvent(&queue.Stop,IO_NO_INCREMENT,FALSE);
    NTSTATUS status=step_clock(&hardware,&queue,FALSE,now_us(),TRUE,FALSE);
    (VOID)KeReleaseMutex(&queue.DispatchGate,FALSE);
    assert(status==STATUS_CANCELLED && !pll_selected && !emc_acks && !platform_requests);
    assert(hardware.Clock.rail_uv==UV_FLOOR && hardware.Clock.external_calibration==original);
    assert(rail_code==(UV_FLOOR-250000u)/5000u && !hardware.Dvfs.Transitions);
}
#endif

/* Uncontended ladder through the worker: V-up/F-up, then F-down/V-down. */
static void scenario_normal_path(void)
{
    setup(KHZ_LOW,UV_LOW,KHZ_HIGH,UV_HIGH);
    assert(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);
    await_transition(KHZ_HIGH,UV_HIGH);
    /* Change the fixed target only while no worker runs, so that no torn
     * target pair is ever sampled. */
    assert(TgGpuStopWorkerEx(&worker,NULL)==STATUS_SUCCESS);
    queue.Paused=FALSE;KeClearEvent(&queue.Stop);
    hardware.Dvfs.BootKhz=KHZ_LOW;hardware.Dvfs.BootUv=UV_LOW;hardware.Dvfs.Configured=1;
    assert(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);
    await_transition(KHZ_LOW,UV_LOW);
    assert(TgGpuStopWorkerEx(&worker,NULL)==STATUS_SUCCESS);
    assert(hardware.Clock.running && hardware.Clock.measured_khz==KHZ_LOW && rail_code==(UV_LOW-250000u)/5000u);
    assert(hardware.Dvfs.Transitions==2 && recoveries==0 && hardware.Dvfs.Rollbacks==0);
#if !TG_EXPECT_BASELINE
    assert(pmic_under_gate==0 && platform_under_gate==0);
#endif
}

int main(void)
{
    scenario_pmic_holds_gate();
    scenario_gate_contention();
    scenario_close_during_pll();
#if !TG_EXPECT_BASELINE
    scenario_close_around_rail();
#endif
    scenario_recovery_pending();
    scenario_stop_wins();
    scenario_emc_ack_unchanged();
#if !TG_EXPECT_BASELINE
    scenario_emc_resume_after_raise();
    scenario_emc_resume_after_hold();
    scenario_local_recalibration();
    scenario_emc_revote_after_rollback();
    scenario_stop_after_raise();
#endif
    scenario_normal_path();
    printf("DVFS DispatchGate interleavings passed (%s expectations, host substitutes).\n",
           TG_EXPECT_BASELINE ? "pre-fix baseline" : "fixed");
    return 0;
}
