/* SPDX-License-Identifier: MIT */
#include <ntifs.h>
#include "worker.h"
#include "platform_io.h"

static VOID run(PVOID context)
{
    TG_GPU_WORKER *w=context;
    PEX_TIMER poll_timer=ExAllocateTimer(NULL,NULL,EX_TIMER_HIGH_RESOLUTION);
    PVOID idle[3]={&w->Stop,&w->Queue->Wake,&w->PlatformSignal};
    PVOID busy[4]={&w->Stop,&w->Queue->Wake};
    KWAIT_BLOCK blocks[4]; /* four objects are more than the thread has blocks for */
    LARGE_INTEGER timeout,dvfs_timeout;NTSTATUS status=STATUS_SUCCESS;BOOLEAN pending=FALSE;
    BOOLEAN announced=FALSE; /* the completion interrupt ended the last pending interval */
    LONGLONG precise_due=-10000;
    TG_GPU_SUBMISSION_TIMING storage,*timing;
    /* The GPU has nothing to do until this thread has seen the end of a packet
     * and started the next one. With the priority of ordinary threads it can
     * wait there for whole time slices of a game which keeps every core busy. */
    (VOID)KeSetPriorityThread(KeGetCurrentThread(),LOW_REALTIME_PRIORITY);
    timeout.QuadPart=-10000; /* dispatcher fallback and subsequent pending waits */
    for(;;) {
        timing=TgGpuBeginTiming(&storage,TgGpuTimingLoop);
        BOOLEAN dvfs=InterlockedCompareExchange(&w->Hardware->Dvfs.Configured,0,0)!=0;
        BOOLEAN ready=dvfs && w->Hardware->Ready && w->Queue->Engine;
        /* Service a visible preemption marker before starting idle platform
         * work. A marker arriving during a call must still wait for it and
         * any active packet. Check again when the wait returns. */
        if (ready && (pending || !TgGpuPreemptPending(w->Queue)))
            TgGpuDvfsArmPlatformEvent(&w->Hardware->Dvfs,&w->PlatformSignal,pending);
        TgGpuMarkTiming(timing,1);
        PLARGE_INTEGER wait_timeout=pending?&timeout:
            (ready?TgGpuDvfsWaitTimeout(&w->Hardware->Dvfs,&dvfs_timeout):NULL);
        /* A relative dispatcher timeout can defer a completed fence to the
         * next system tick. Arm a one-shot only while work is outstanding. */
        BOOLEAN precise=pending && poll_timer!=NULL;
        /* An interrupt can only come early. The timer stays armed, since the
         * route may close at any time and a signal is not a completion. */
        PKEVENT const signal=pending?TgGpuCompletionSignal(w->Queue->Engine):NULL;
        ULONG objects=pending?2:3;
        if(precise){busy[objects++]=poll_timer;(VOID)ExSetTimer(poll_timer,precise_due,0,NULL);}
        if(signal)busy[objects++]=signal;
        NTSTATUS wait=KeWaitForMultipleObjects(objects,pending?busy:idle,WaitAny,Executive,KernelMode,
            FALSE,precise?NULL:wait_timeout,objects>THREAD_WAIT_OBJECTS?blocks:NULL);
        const BOOLEAN completed=signal && wait==(NTSTATUS)(STATUS_WAIT_0+objects-1);
        if(precise) {
            if(wait==STATUS_WAIT_0+2)wait=STATUS_TIMEOUT;
            else (VOID)ExCancelTimer(poll_timer,NULL);
        }
        if(completed)wait=STATUS_TIMEOUT; /* the same service pass, only sooner */
        TgGpuMarkTiming(timing,2);
        if(wait==STATUS_WAIT_0)break;
        if(wait!=STATUS_WAIT_0+1 && !(!pending && wait==STATUS_WAIT_0+2) && !(wait_timeout && wait==STATUS_TIMEOUT)) {
            status=NT_SUCCESS(wait)?STATUS_UNSUCCESSFUL:wait;break;
        }
        if (!pending && !dvfs && wait==STATUS_WAIT_0+2) KeClearEvent(&w->PlatformSignal);
        const BOOLEAN preempt=!pending && TgGpuPreemptPending(w->Queue);
        if(timing)timing->Flags=(pending?TgGpuTimingLoopActive:0)|(preempt?TgGpuTimingLoopMarker:0)|
            (wait==STATUS_WAIT_0+1?TgGpuTimingLoopWake:0)|(wait==STATUS_WAIT_0+2?TgGpuTimingLoopSignal:0)|
            (completed?TgGpuTimingLoopCompletion:0);
        if(!pending && dvfs && !preempt) {
            status=TgGpuDvfsStep(w->Hardware,w->Queue,wait==STATUS_WAIT_0+1);
            TgGpuMarkTiming(timing,3);
            if(status==STATUS_CANCELLED && KeReadStateEvent(&w->Queue->Stop)) {
                status=STATUS_SUCCESS;break;
            }
            if(!NT_SUCCESS(status))break;
        }
        if(pending || preempt || wait==STATUS_WAIT_0+1) {
            if(!pending && dvfs)TgGpuDvfsNoteServiceBegin(&w->Hardware->Dvfs);
            status=TgGpuServiceWorkQueue(w->Queue,&w->Hardware->Io,&w->Hardware->Power);
            if(status==STATUS_CANCELLED && KeReadStateEvent(&w->Queue->Stop)) {
                status=STATUS_SUCCESS;break;
            }
            if(!NT_SUCCESS(status))break;
            /* Try one early observation on entering a pending interval. A long
             * packet retains the one-millisecond cadence after this wake. While
             * interrupts announce the ends, the early one is only needed after
             * an interrupt which came before the fence could be seen. */
            const BOOLEAN active=pending;
            pending=status==STATUS_PENDING;
            if(active && !pending)announced=completed;
            precise_due=(active?completed:!announced)?-2500:-10000;
            if(!pending && dvfs)TgGpuDvfsNoteServiceComplete(&w->Hardware->Dvfs);
        }
        TgGpuEndTiming(timing,status);
    }
    /* A failed wait, policy step or service pass also has a duration. */
    if(!NT_SUCCESS(status))TgGpuEndTiming(timing,status);
    if(poll_timer)(VOID)ExDeleteTimer(poll_timer,TRUE,TRUE,NULL);
    if(!NT_SUCCESS(status)) {
        KIRQL irql;
        KeAcquireSpinLock(&w->Queue->Lock,&irql);
        w->Queue->Paused=TRUE;w->Queue->Failure=status;
        KeReleaseSpinLock(&w->Queue->Lock,irql);w->Failure=status;
        (VOID)TgGpuRequestEngineRecoveryAt(w->Queue->Engine,status,TgGpuRecoveryWorker,NULL);
    }
    (VOID)PsTerminateSystemThread(NT_SUCCESS(status)?STATUS_SUCCESS:status);
}
NTSTATUS TgGpuStartWorker(TG_GPU_WORKER *w,TG_GPU_WORK_QUEUE *q,TG_GPU_HARDWARE *h)
{
    OBJECT_ATTRIBUTES attributes;NTSTATUS status;KIRQL irql;
    PAGED_CODE();
    if(!w || !q || !h || w->Thread || w->Queue || w->Hardware ||
       !q->Engine || h->Engine!=q->Engine || !h->Ready || !h->Power.owned || !h->Power.ready ||
       !h->Engine->UserdBar1Ready)return STATUS_INVALID_DEVICE_STATE;
    KeAcquireSpinLock(&q->Lock,&irql);
    status=q->Paused || !NT_SUCCESS(q->Failure) || q->Servicing?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
    KeReleaseSpinLock(&q->Lock,irql);
    if(!NT_SUCCESS(status))return status;
    w->Queue=q;w->Hardware=h;w->Failure=STATUS_SUCCESS;
    KeInitializeEvent(&w->Stop,NotificationEvent,FALSE);
    KeInitializeEvent(&w->PlatformSignal,NotificationEvent,FALSE);
    InitializeObjectAttributes(&attributes,NULL,OBJ_KERNEL_HANDLE,NULL,NULL);
    status=PsCreateSystemThread(&w->Thread,SYNCHRONIZE,&attributes,NULL,NULL,run,w);
    if(!NT_SUCCESS(status)){w->Thread=NULL;w->Queue=NULL;w->Hardware=NULL;}
    else TgGpuStartFaultWork(q->Engine);
    return status;
}
NTSTATUS TgGpuStopWorkerEx(TG_GPU_WORKER *w,PLARGE_INTEGER timeout)
{
    NTSTATUS status;
    LARGE_INTEGER bounded={.QuadPart=TG_GPU_WAIT_100NS};
    PAGED_CODE();
    if(!w)return STATUS_INVALID_PARAMETER;
    if(!w->Thread)return STATUS_SUCCESS;
    InterlockedExchange(&w->Hardware->Dvfs.Configured,0);
    TgGpuPauseWorkQueue(w->Queue);
    (VOID)KeSetEvent(&w->Stop,IO_NO_INCREMENT,FALSE);
    TgGpuPlatformEventCancel(w->Hardware->Dvfs.Platform);
    status=ZwWaitForSingleObject(w->Thread,FALSE,timeout?timeout:&bounded);
    if(status!=STATUS_SUCCESS)return NT_SUCCESS(status)?STATUS_DEVICE_BUSY:status;
    status=ZwClose(w->Thread);
    if(NT_SUCCESS(status)){w->Thread=NULL;w->Queue=NULL;w->Hardware=NULL;}
    return status;
}
NTSTATUS TgGpuStopWorker(TG_GPU_WORKER *w)
{
    return TgGpuStopWorkerEx(w,NULL);
}
