/* SPDX-License-Identifier: MIT */
#include <ntifs.h>
#include "../windows/worker.h"
#include <ntimage.h>
static ULONG_PTR image_cookie=0x00002b992ddfa232ULL;
const IMAGE_LOAD_CONFIG_DIRECTORY64 _load_config_used={
    .Size=sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64),.SecurityCookie=(ULONGLONG)&image_cookie
};
__declspec(dllimport) void __stdcall ExitProcess(ULONG);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(ULONG);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE,const void *,ULONG,ULONG *,void *);
#define CHECK(x) do {if(!(x))ExitProcess(__LINE__);}while(0)
void *memset(void *p,int c,size_t n){UCHAR *d=p;while(n--)*d++=(UCHAR)c;return p;}
static TG_GPU_WORKER worker;
static TG_GPU_WORK_QUEUE queue;
static TG_GPU_HARDWARE hardware;
static TG_GPU_CONTEXT_ENGINE engine;
static struct {
    PKSTART_ROUTINE routine;
    PVOID context;
    NTSTATUS create,join,close,exit_status,service[3],dvfs_status;
    NTSTATUS waits[4];BOOLEAN timed[4],terminated,raised;
    LONGLONG expected_timeout[4];
    BOOLEAN have_timer,armed;
    UINT arms,busy_arms,timer_allocs,timer_arms,timer_cancels,timer_deletes;
    BOOLEAN trace_loop;
    UINT ticks,failed_loops;
    UINT services,wait_count,joins,event_cancels,closes,recovery_requests,dvfs_steps,dvfs_wakes,dvfs_begins,dvfs_completes;
} model;
/* The loop with a completion route, followed step by step: what it has to wait
 * for, for how long, and when it has to look at the queue. */
static struct {
    BOOLEAN on,pending,first,announced,completed,serve;
    UINT steps,random,flags;
    UINT ends,announced_ends,early,late,open,shut,none;
} route;
static UINT Random(UINT n){route.random=route.random*1664525u+1013904223u;return (route.random>>8)%n;}
static BOOLEAN RouteOpen(void){return engine.FaultIsr.Completion==TgGpuCompletionOpen;}
/* The DPC sets the event only for an open route, at any time. */
static void MaybeInterrupt(UINT n){if(RouteOpen() && !Random(n))engine.CompletionSignal.Header.SignalState=1;}
/* No real thread/dispatcher/GPU is used by this native scheduling fixture. */
static NTSTATUS Create(PHANDLE out,ULONG access,POBJECT_ATTRIBUTES attr,HANDLE process,
    PCLIENT_ID client,PKSTART_ROUTINE routine,PVOID context)
{
    CHECK(access==SYNCHRONIZE && attr->Attributes==OBJ_KERNEL_HANDLE && !attr->ObjectName);
    CHECK(!process && !client && routine && context==&worker);
    if(!NT_SUCCESS(model.create))return model.create;
    *out=(HANDLE)123;model.routine=routine;model.context=context;return STATUS_SUCCESS;
}
static NTSTATUS Terminate(NTSTATUS status)
{CHECK(!model.terminated && model.timer_allocs==1 && !model.armed &&
       model.timer_deletes==(UINT)model.have_timer);
 model.terminated=TRUE;model.exit_status=status;return STATUS_SUCCESS;}
/* The worker raises its own priority, once in its life. */
static UCHAR thread_object;
static PKTHREAD NTAPI CurrentThread(VOID){return (PKTHREAD)&thread_object;}
static KPRIORITY NTAPI SetPriority(PKTHREAD thread,KPRIORITY priority)
{CHECK(thread==CurrentThread() && priority==LOW_REALTIME_PRIORITY && !model.raised);model.raised=TRUE;return 8;}
PKTHREAD (NTAPI * const __imp_KeGetCurrentThread)(VOID)=CurrentThread;
KPRIORITY (NTAPI * const __imp_KeSetPriorityThread)(PKTHREAD,KPRIORITY)=SetPriority;
static PEX_TIMER AllocateTimer(PEXT_CALLBACK callback,PVOID context,ULONG flags)
{
    CHECK(!callback && !context && flags==EX_TIMER_HIGH_RESOLUTION && !model.timer_allocs);
    ++model.timer_allocs;return model.have_timer?(PEX_TIMER)&model.armed:NULL;
}
static BOOLEAN SetTimer(PEX_TIMER timer,LONGLONG due,LONGLONG period,PEXT_SET_PARAMETERS params)
{
    if(route.on) {
        /* Early when an interval begins, unless the last one was ended by an
         * interrupt, and after an interrupt which found the work unfinished. */
        const BOOLEAN early=route.first?!route.announced:route.completed;
        CHECK(timer==(PEX_TIMER)&model.armed && !model.armed && route.pending && !period && !params);
        CHECK(due==(early?-2500:-10000));
        if(early)++route.early;else ++route.late;
        model.armed=TRUE;return FALSE;
    }
    CHECK(timer==(PEX_TIMER)&model.armed && !model.armed && due==model.expected_timeout[model.wait_count] && !period && !params);
    ++model.timer_arms;model.armed=TRUE;return FALSE;
}
static BOOLEAN CancelTimer(PEX_TIMER timer,PEXT_CANCEL_PARAMETERS params)
{
    CHECK(timer==(PEX_TIMER)&model.armed && model.armed && !params);
    ++model.timer_cancels;model.armed=FALSE;return TRUE;
}
static BOOLEAN DeleteTimer(PEX_TIMER timer,BOOLEAN cancel,BOOLEAN wait,PEXT_DELETE_PARAMETERS params)
{
    CHECK(timer==(PEX_TIMER)&model.armed && !model.armed && cancel && wait && !params);
    ++model.timer_deletes;return FALSE;
}
static VOID NTAPI InitializeEvent(PRKEVENT e,EVENT_TYPE type,BOOLEAN state)
{CHECK((e==&worker.Stop || e==&worker.PlatformSignal) && type==NotificationEvent && !state);e->Header.SignalState=state;}
static LONG NTAPI SetEvent(PRKEVENT e,KPRIORITY priority,BOOLEAN wait)
{CHECK((e==&worker.Stop || e==&queue.Stop) && !priority && !wait);e->Header.SignalState=1;return 0;}
static VOID NTAPI ClearEvent(PRKEVENT e){CHECK(e==&worker.PlatformSignal);e->Header.SignalState=0;}
__typeof__(&KeClearEvent) const __imp_KeClearEvent=ClearEvent;
static LONG NTAPI ReadEvent(PRKEVENT e)
{CHECK(e==&queue.Stop);return e->Header.SignalState;}
LONG (NTAPI * const __imp_KeReadStateEvent)(PRKEVENT)=ReadEvent;
static KIRQL NTAPI Lock(PKSPIN_LOCK l){CHECK(l==&queue.Lock && !*l);*l=1;return PASSIVE_LEVEL;}
static VOID NTAPI Release(PKSPIN_LOCK l,KIRQL old){CHECK(l==&queue.Lock && *l && old==PASSIVE_LEVEL);*l=0;}
static NTSTATUS RouteWait(ULONG count,PVOID objects[],PLARGE_INTEGER timeout,PKWAIT_BLOCK blocks)
{
    const BOOLEAN open=route.pending && RouteOpen(),timer=route.pending && model.have_timer;
    CHECK(!route.serve && model.armed==timer);
    CHECK(objects[0]==&worker.Stop && objects[1]==&queue.Wake);
    CHECK(count==(route.pending?2u+timer+open:3u) && (blocks!=NULL)==(count>THREAD_WAIT_OBJECTS));
    if(!route.pending)CHECK(objects[2]==&worker.PlatformSignal && !timeout);
    else if(timer)CHECK(objects[2]==(PVOID)&model.armed && !timeout);
    else CHECK(timeout && timeout->QuadPart==-10000);
    if(open)CHECK(objects[count-1]==&engine.CompletionSignal);
    route.flags=route.pending?TgGpuTimingLoopActive:0;route.completed=FALSE;
    if(!route.steps--)return STATUS_WAIT_0;
    if(open)++route.open;else if(route.pending)++route.shut;
    MaybeInterrupt(route.pending?3:16);
    /* The lowest signaled object ends the wait. */
    NTSTATUS wait;
    if(!Random(route.pending?16:2)){wait=STATUS_WAIT_0+1;route.flags|=TgGpuTimingLoopWake;}
    else if(!route.pending){wait=STATUS_WAIT_0+2;route.flags|=TgGpuTimingLoopSignal;}
    else if(!Random(3) || !open || !engine.CompletionSignal.Header.SignalState) {
        if(timer)model.armed=FALSE;
        wait=timer?STATUS_WAIT_0+2:STATUS_TIMEOUT;
    } else {
        engine.CompletionSignal.Header.SignalState=0;route.completed=TRUE;
        route.flags|=TgGpuTimingLoopCompletion;wait=(NTSTATUS)(STATUS_WAIT_0+count-1);
    }
    route.serve=route.pending || wait==STATUS_WAIT_0+1;
    if(!Random(16))engine.FaultIsr.Completion=(LONG)Random(5);
    else if(!Random(8))engine.FaultIsr.Completion=TgGpuCompletionOpen;
    return wait;
}
static NTSTATUS NTAPI Wait(ULONG count,PVOID objects[],WAIT_TYPE type,KWAIT_REASON reason,
    KPROCESSOR_MODE mode,BOOLEAN alertable,PLARGE_INTEGER timeout,PKWAIT_BLOCK blocks)
{
    CHECK(model.raised);
    if(route.on) {
        CHECK(type==WaitAny && reason==Executive && mode==KernelMode && !alertable);
        return RouteWait(count,objects,timeout,blocks);
    }
    UINT i=model.wait_count++;
    CHECK(i<4 && objects[0]==&worker.Stop && objects[1]==&queue.Wake);
    CHECK(type==WaitAny && reason==Executive && mode==KernelMode && !alertable && !blocks);
    if(model.armed) {
        CHECK(count==3 && objects[2]==(PVOID)&model.armed && !timeout && model.timed[i]);
        if(model.waits[i]==STATUS_TIMEOUT){model.armed=FALSE;return STATUS_WAIT_0+2;}
        return model.waits[i];
    }
    if (model.services && model.service[model.services-1]==STATUS_PENDING)
        CHECK(count==2);
    else CHECK(count==3 && objects[2]==&worker.PlatformSignal);
    CHECK((timeout!=NULL)==model.timed[i]);
    if(timeout)CHECK(timeout->QuadPart==(model.expected_timeout[i]?model.expected_timeout[i]:-10000));
    return model.waits[i];
}
static NTSTATUS NTAPI Join(HANDLE h,BOOLEAN alertable,PLARGE_INTEGER timeout)
{CHECK(h==(HANDLE)123 && !alertable && (timeout && timeout->QuadPart==-10000000LL) &&
    worker.Stop.Header.SignalState && model.event_cancels==model.joins+1);++model.joins;return model.join;}
static NTSTATUS NTAPI Close(HANDLE h)
{CHECK(h==(HANDLE)123 && model.terminated && model.joins);++model.closes;return model.close;}
NTSTATUS (* const __imp_PsCreateSystemThread)(PHANDLE,ULONG,POBJECT_ATTRIBUTES,HANDLE,PCLIENT_ID,PKSTART_ROUTINE,PVOID)=Create;
NTSTATUS (* const __imp_PsTerminateSystemThread)(NTSTATUS)=Terminate;
__typeof__(&ExAllocateTimer) const __imp_ExAllocateTimer=AllocateTimer;
__typeof__(&ExSetTimer) const __imp_ExSetTimer=SetTimer;
__typeof__(&ExCancelTimer) const __imp_ExCancelTimer=CancelTimer;
__typeof__(&ExDeleteTimer) const __imp_ExDeleteTimer=DeleteTimer;
VOID (NTAPI * const __imp_KeInitializeEvent)(PRKEVENT,EVENT_TYPE,BOOLEAN)=InitializeEvent;
LONG (NTAPI * const __imp_KeSetEvent)(PRKEVENT,KPRIORITY,BOOLEAN)=SetEvent;
KIRQL (NTAPI * const __imp_KeAcquireSpinLockRaiseToDpc)(PKSPIN_LOCK)=Lock;
VOID (NTAPI * const __imp_KeReleaseSpinLock)(PKSPIN_LOCK,KIRQL)=Release;
NTSTATUS (NTAPI * const __imp_KeWaitForMultipleObjects)(ULONG,PVOID[],WAIT_TYPE,KWAIT_REASON,
    KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER,PKWAIT_BLOCK)=Wait;
NTSTATUS (NTAPI * const __imp_ZwWaitForSingleObject)(HANDLE,BOOLEAN,PLARGE_INTEGER)=Join;
NTSTATUS (NTAPI * const __imp_ZwClose)(HANDLE)=Close;
NTSTATUS TgGpuServiceWorkQueue(TG_GPU_WORK_QUEUE *q,const struct tg_gpu_power_io *io,
    const struct tg_gpu_power *power)
{
    CHECK(q==&queue && io==&hardware.Io && power==&hardware.Power && !queue.Lock && !model.terminated);
    if(route.on) {
        CHECK(route.serve && !model.armed);route.serve=FALSE;
        /* A new packet starts with the event cleared (submit_worker.c). */
        if(!route.pending && RouteOpen())engine.CompletionSignal.Header.SignalState=0;
        MaybeInterrupt(8);
        route.first=!route.pending;
        const BOOLEAN done=!Random(route.pending?3:8);
        if(done && route.pending){++route.ends;route.announced_ends+=route.completed;route.announced=route.completed;}
        route.none+=done && !route.pending;
        route.pending=!done;return done?STATUS_SUCCESS:STATUS_PENDING;
    }
    CHECK(model.services<3);if(queue.Preemptions)--queue.Preemptions;
    return model.service[model.services++];
}
/* Trace the iteration that fails during DVFS. A worker exiting for
 * recovery must publish that iteration even when it never reaches service. */
TG_GPU_SUBMISSION_TIMING *TgGpuBeginTiming(TG_GPU_SUBMISSION_TIMING *sample,enum tg_gpu_timing_kind kind)
{
    CHECK(sample && kind==TgGpuTimingLoop);
    if(!model.trace_loop)return NULL;
    *sample=(TG_GPU_SUBMISSION_TIMING){.Kind=kind};
    sample->Ticks[0]=TgGpuTimingClock();
    return sample;
}
ULONGLONG TgGpuTimingClock(VOID){CHECK(model.trace_loop);return ++model.ticks;}
VOID TgGpuEndTiming(TG_GPU_SUBMISSION_TIMING *sample,NTSTATUS status)
{
    if(route.on) {
        CHECK(sample && sample->Kind==TgGpuTimingLoop && sample->Flags==route.flags && !route.serve);
        CHECK(status==STATUS_SUCCESS || (status==STATUS_PENDING && route.pending));return;
    }
    if(!model.trace_loop){CHECK(!sample);return;}
    CHECK(sample && sample->Kind==TgGpuTimingLoop && status==STATUS_DEVICE_DATA_ERROR);
    CHECK(sample->Ticks[0]==1 && sample->Ticks[1]==2 && sample->Ticks[2]==3 && sample->Ticks[3]==4);
    CHECK(!queue.Lock && !model.terminated && !model.services);
    ++model.failed_loops;
}
VOID TgGpuStartFaultWork(TG_GPU_CONTEXT_ENGINE *e)
{CHECK(e==&engine && worker.Thread && !queue.Lock);}
NTSTATUS TgGpuRequestEngineRecoveryAt(TG_GPU_CONTEXT_ENGINE *e,NTSTATUS status,
    enum tg_gpu_recovery_source source,const DXGKARG_SUBMITCOMMANDVIRTUAL *submit)
{
    CHECK(source==TgGpuRecoveryWorker && !submit);
    CHECK(e==&engine && !NT_SUCCESS(status) && queue.Paused && queue.Failure==status);
    ++model.recovery_requests;return STATUS_SUCCESS;
}
VOID TgGpuDvfsArmPlatformEvent(TG_GPU_DVFS *d,PRKEVENT signal,BOOLEAN busy)
{
    CHECK(d==&hardware.Dvfs && signal==&worker.PlatformSignal && d->Configured);
    ++model.arms;if (busy) ++model.busy_arms;
}
VOID TgGpuPlatformEventCancel(struct _TG_GPU_PLATFORM *p)
{
    CHECK(p==hardware.Dvfs.Platform && !hardware.Dvfs.Configured && !worker.Queue->Lock);
    ++model.event_cancels;
}
PLARGE_INTEGER TgGpuDvfsWaitTimeout(const TG_GPU_DVFS *d,LARGE_INTEGER *storage)
{
    CHECK(d==&hardware.Dvfs && storage && d->Configured);
    storage->QuadPart=-2000000LL;return storage;
}
VOID TgGpuDvfsNoteServiceBegin(TG_GPU_DVFS *d){CHECK(d==&hardware.Dvfs && d->Configured);++model.dvfs_begins;}
VOID TgGpuDvfsNoteServiceComplete(TG_GPU_DVFS *d){CHECK(d==&hardware.Dvfs && d->Configured);++model.dvfs_completes;}
NTSTATUS TgGpuDvfsStep(TG_GPU_HARDWARE *h,TG_GPU_WORK_QUEUE *q,BOOLEAN woke)
{
    CHECK(h==&hardware && q==&queue && h->Dvfs.Configured && !queue.Lock && !model.terminated);
    ++model.dvfs_steps;if(woke)++model.dvfs_wakes;return model.dvfs_status;
}
static void Setup(void)
{
    CHECK(!worker.Thread && !worker.Queue && !worker.Hardware);
    memset(&worker,0,sizeof(worker));memset(&queue,0,sizeof(queue));
    memset(&hardware,0,sizeof(hardware));memset(&model,0,sizeof(model));
    queue.Engine=&engine;hardware.Engine=&engine;hardware.Ready=TRUE;
    hardware.Power.owned=hardware.Power.ready=true;engine.UserdBar1Ready=TRUE;
    model.waits[0]=STATUS_WAIT_0+1;model.waits[1]=STATUS_TIMEOUT;
    model.waits[2]=STATUS_WAIT_0+1;model.waits[3]=STATUS_WAIT_0;
    model.timed[1]=model.timed[2]=TRUE;model.service[0]=model.service[1]=STATUS_PENDING;
}
void start(void)
{
    static const char pass[]="PASS: pending one-shot, early wake and stop, allocation fallback, completion route, DVFS, marker order, recovery and worker lifetime (controlled imports)\r\n";
    ULONG written;
    Setup();hardware.Ready=FALSE;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_INVALID_DEVICE_STATE);
    hardware.Ready=TRUE;model.create=STATUS_INSUFFICIENT_RESOURCES;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_INSUFFICIENT_RESOURCES);
    CHECK(!worker.Thread && !worker.Queue && !worker.Hardware);
    Setup();CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_INVALID_DEVICE_STATE);
    model.routine(model.context);
    CHECK(model.services==3 && model.wait_count==4 && model.terminated && model.exit_status==STATUS_SUCCESS);
    CHECK(!queue.Paused && worker.Queue==&queue && worker.Hardware==&hardware);
    CHECK(!model.recovery_requests);
    model.join=STATUS_TIMEOUT;
    CHECK(TgGpuStopWorker(&worker)==STATUS_DEVICE_BUSY && !model.closes && worker.Thread);
    model.join=STATUS_SUCCESS;model.close=STATUS_UNSUCCESSFUL;
    CHECK(TgGpuStopWorker(&worker)==STATUS_UNSUCCESSFUL && worker.Thread && worker.Queue==&queue);
    model.close=STATUS_SUCCESS;CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS && !worker.Thread && !worker.Queue && !worker.Hardware);
    CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    {
        LARGE_INTEGER timeout={.QuadPart=-10000000LL};
        Setup();CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
        model.join=STATUS_TIMEOUT;
        CHECK(TgGpuStopWorkerEx(&worker,&timeout)==STATUS_DEVICE_BUSY && model.joins==1 &&
              !model.closes && worker.Thread && worker.Queue==&queue);
        model.join=STATUS_SUCCESS;
        CHECK(TgGpuStopWorkerEx(&worker,&timeout)==STATUS_SUCCESS && model.joins==2 &&
              model.closes==1 && !worker.Thread && !worker.Queue && !worker.Hardware);
    }
    Setup();model.have_timer=TRUE;hardware.Dvfs.Configured=1;
    model.expected_timeout[1]=-2500;model.expected_timeout[2]=-10000;
    model.timed[0]=model.timed[3]=TRUE;model.expected_timeout[0]=model.expected_timeout[3]=-2000000;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
    CHECK(model.services==3 && model.timer_arms==2 && model.timer_cancels==1 &&
          model.dvfs_begins==1 && model.dvfs_completes==1 && model.dvfs_steps==1 && model.busy_arms==2);
    CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    Setup();model.have_timer=TRUE;model.expected_timeout[1]=-2500;model.waits[1]=STATUS_WAIT_0;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
    CHECK(model.services==1 && model.timer_arms==1 && model.timer_cancels==1 && !model.recovery_requests);
    CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    /* An enqueue wake cancels the early timer, but cannot restart that short
     * interval while the same work is pending. A failed recheck runs recovery. */
    Setup();model.have_timer=TRUE;model.waits[1]=STATUS_WAIT_0+1;
    model.waits[2]=STATUS_TIMEOUT;model.expected_timeout[1]=-2500;model.expected_timeout[2]=-10000;
    model.service[2]=STATUS_DEVICE_DATA_ERROR;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
    CHECK(model.services==3 && model.timer_arms==2 && model.timer_cancels==1 &&
          queue.Paused && model.recovery_requests==1 && worker.Failure==STATUS_DEVICE_DATA_ERROR);
    CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    Setup();model.service[0]=STATUS_DEVICE_DATA_ERROR;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
    CHECK(model.wait_count==1 && model.services==1 && model.exit_status==STATUS_DEVICE_DATA_ERROR);
    CHECK(queue.Paused && queue.Failure==STATUS_DEVICE_DATA_ERROR && worker.Failure==STATUS_DEVICE_DATA_ERROR);
    CHECK(model.recovery_requests==1);
    CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    Setup();model.waits[0]=STATUS_UNSUCCESSFUL;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
    CHECK(!model.services && queue.Paused && worker.Failure==STATUS_UNSUCCESSFUL);
    CHECK(model.recovery_requests==1 && !model.dvfs_steps);
    CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    /* Configured DVFS hook: idle holdoff timer, quiescent wake/idle steps, and
     * zero DVFS calls while a packet is pending on the GPU. */
    Setup();hardware.Dvfs.Configured=1;
    model.timed[0]=model.timed[1]=model.timed[2]=model.timed[3]=TRUE;
    model.expected_timeout[0]=model.expected_timeout[3]=-2000000LL;
    model.expected_timeout[1]=-10000LL;model.expected_timeout[2]=-2000000LL;
    model.waits[0]=STATUS_WAIT_0+1;model.waits[1]=STATUS_TIMEOUT;
    model.waits[2]=STATUS_TIMEOUT;model.waits[3]=STATUS_WAIT_0;
    model.service[0]=STATUS_PENDING;model.service[1]=STATUS_SUCCESS;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
    CHECK(model.wait_count==4 && model.services==2 && model.dvfs_steps==2 && model.dvfs_wakes==1);
    CHECK(model.dvfs_begins==1 && model.dvfs_completes==1 && !queue.Paused && !model.recovery_requests);
    CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    Setup();hardware.Dvfs.Configured=1;model.timed[0]=TRUE;model.expected_timeout[0]=-2000000LL;
    model.waits[0]=STATUS_TIMEOUT;model.dvfs_status=STATUS_DEVICE_DATA_ERROR;model.trace_loop=TRUE;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
    CHECK(model.dvfs_steps==1 && !model.services && queue.Paused && model.recovery_requests==1);
    CHECK(model.failed_loops==1 && model.ticks==4);
    CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    Setup();hardware.Dvfs.Configured=1;
    model.timed[0]=model.timed[1]=TRUE;
    model.expected_timeout[0]=model.expected_timeout[1]=-2000000LL;
    model.waits[0]=STATUS_WAIT_0+2;model.waits[1]=STATUS_WAIT_0;
    CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
    CHECK(model.dvfs_steps==1 && !model.services && !model.dvfs_wakes && !model.recovery_requests);
    CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    /* A queued marker goes before the platform arm and the DVFS step, whatever
     * ended the wait. A paused queue answers none: its owner is about to join. */
    for(UINT paused=0;paused<2;++paused) {
        Setup();hardware.Dvfs.Configured=1;model.timed[0]=model.timed[1]=TRUE;
        model.expected_timeout[0]=model.expected_timeout[1]=-2000000LL;
        model.waits[0]=STATUS_TIMEOUT;model.waits[1]=STATUS_WAIT_0;model.service[0]=STATUS_SUCCESS;
        CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);
        queue.Preemptions=1;queue.Paused=paused!=0;model.routine(model.context);
        CHECK(model.exit_status==STATUS_SUCCESS && model.wait_count==2 && !model.recovery_requests);
        CHECK(model.services==!paused && queue.Preemptions==paused && model.dvfs_steps==paused);
        CHECK(model.arms==1+paused && !model.busy_arms && model.dvfs_begins==!paused);
        CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    }
    /* Interrupts at the end of the work, late, early, lost and stale, on a
     * route which opens and closes at any time, with the timer and without. */
    for(UINT timer=0;timer<2;++timer) {
        Setup();model.have_timer=timer!=0;model.trace_loop=TRUE;
        engine.FaultIsr.Completion=TgGpuCompletionOpen;engine.CompletionSignal.Header.SignalState=1;
        memset(&route,0,sizeof(route));route.on=TRUE;route.steps=300000;route.random=timer+1;
        CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);model.routine(model.context);
        CHECK(model.terminated && model.exit_status==STATUS_SUCCESS && !queue.Paused && !model.recovery_requests);
        CHECK(route.ends>20000 && route.announced_ends>5000 && route.ends-route.announced_ends>5000);
        CHECK(route.open>50000 && route.shut>20000 && route.none>1000);
        CHECK(timer?route.early>20000 && route.late>20000:!route.early && !route.late);
        route.on=FALSE;engine.FaultIsr.Completion=TgGpuCompletionOff;
        CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS);
    }
    /* Cancellation only means normal exit when this queue is being stopped. */
    for(UINT path=0;path<3;++path) {
        Setup();queue.Stop.Header.SignalState=path!=2;
        if(path==1) {
            hardware.Dvfs.Configured=1;model.timed[0]=TRUE;
            model.expected_timeout[0]=-2000000LL;model.dvfs_status=STATUS_CANCELLED;
        } else model.service[0]=STATUS_CANCELLED;
        CHECK(TgGpuStartWorker(&worker,&queue,&hardware)==STATUS_SUCCESS);
        model.routine(model.context);
        CHECK(model.terminated && model.recovery_requests==(path==2));
        CHECK(model.exit_status==(path==2?STATUS_CANCELLED:STATUS_SUCCESS));
        CHECK(TgGpuStopWorker(&worker)==STATUS_SUCCESS && queue.Paused && queue.Stop.Header.SignalState);
    }
    CHECK(WriteFile(GetStdHandle((ULONG)-11),pass,sizeof(pass)-1,&written,NULL));ExitProcess(0);
}
