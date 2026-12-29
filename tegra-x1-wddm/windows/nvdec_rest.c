/* SPDX-License-Identifier: MIT */
#include "nvdec_rest.h"

#define STALL_US 10u   /* between two looks while the end is likely */
#define STEP_US 250u   /* the same after that */
#define LATE_US 1000u  /* a timer of high resolution may come so much too late */
#define LOST_US 20000u /* nobody waits longer than that for one */
/* A clock which ticks every 15 ms, say, would cost more than the CPU is worth.
 * After so many rests in a row which were much too long there is none for a
 * while. That other threads have the CPU now and then is no reason for it. */
#define COARSE_RESTS 4u
#define AWAKE_PICTURES 256u

static EXT_CALLBACK due;
static VOID due(PEX_TIMER timer,PVOID context)
{
    UNREFERENCED_PARAMETER(timer);
    /* The GPU does nothing until this thread has the picture. Unlike the timer
     * itself, an event can let it go on before others of the same priority. */
    (VOID)KeSetEvent(context,IO_SOUND_INCREMENT,FALSE);
}

void TgNvdecRestInitialize(TG_NVDEC_REST *r,BOOLEAN allowed)
{
    LARGE_INTEGER frequency;
    PAGED_CODE();
    RtlZeroMemory(r,sizeof(*r));
    KeInitializeEvent(&r->Due,SynchronizationEvent,FALSE);
    (VOID)KeQueryPerformanceCounter(&frequency);
    r->Frequency=frequency.QuadPart;
    if(allowed)r->Timer=ExAllocateTimer(due,&r->Due,EX_TIMER_HIGH_RESOLUTION);
}

void TgNvdecRestDelete(TG_NVDEC_REST *r)
{
    PAGED_CODE();
    if(r->Timer)(VOID)ExDeleteTimer(r->Timer,TRUE,TRUE,NULL);
    r->Timer=NULL;
}

void TgNvdecRestForget(TG_NVDEC_REST *r)
{
    RtlZeroMemory(r->Lasted,sizeof(r->Lasted));
}

static ULONG elapsed(const TG_NVDEC_REST *r)
{
    const LONGLONG current=KeQueryPerformanceCounter(NULL).QuadPart;
    if(r->Frequency<=0 || r->Begun<0 || current<r->Begun)return MAXLONG;
    const LONGLONG ticks=current-r->Begun;
    if(ticks>MAXLONGLONG/1000000)return MAXLONG;
    const LONGLONG us=ticks*1000000/r->Frequency;
    return us<MAXLONG?(ULONG)us:MAXLONG;
}

void TgNvdecRestBegin(TG_NVDEC_REST *r)
{
    /* Different kinds of pictures take different times, but one of each kind is
     * usually among the last. The shortest says what this one takes at least,
     * apart from some variation and from the timer, which comes too late. */
    ULONG shortest=r->Lasted[0];
    for(ULONG i=1;i<TG_NVDEC_REST_PICTURES;++i)shortest=min(shortest,r->Lasted[i]);
    const ULONG margin=shortest/16+LATE_US;
    r->From=shortest>margin?shortest-margin:0;
    r->To=shortest+margin;
    r->Unfinished=0;
    r->Overslept=FALSE;
    r->Begun=KeQueryPerformanceCounter(NULL).QuadPart;
}

ULONG TgNvdecRestPause(TG_NVDEC_REST *r,ULONG remaining)
{
    const ULONG now=elapsed(r);
    ULONG rest=0;
    /* Never subtract two saturated readings. Finish the budget and leave
     * the final syncpoint check to the channel, without learning this sample. */
    if(now==MAXLONG || !remaining) {
        r->Overslept=TRUE;
        return remaining;
    }
    r->Unfinished=now;
    r->Overslept=FALSE;
    if(r->Timer && !r->Awake && remaining>=STEP_US) {
        if(now+STEP_US<=r->From)rest=r->From-now;
        else if(now>=r->To)rest=STEP_US;
    }
    if(!rest) {
        const ULONG stall=min(remaining,STALL_US);
        KeStallExecutionProcessor(stall);
        return stall;
    }
    rest=min(rest,remaining);
    LARGE_INTEGER limit={.QuadPart=-10*(LONGLONG)min(remaining,rest+LOST_US)};
    KeClearEvent(&r->Due);
    (VOID)ExSetTimer(r->Timer,-10*(LONGLONG)rest,0,NULL);
    (VOID)KeWaitForSingleObject(&r->Due,Executive,KernelMode,FALSE,&limit);
    const ULONG end=elapsed(r);
    if(end==MAXLONG || end<now) {
        r->Overslept=TRUE;
        return remaining;
    }
    const ULONG passed=end-now;
    r->Overslept=passed>rest+LATE_US;
    r->Late=r->Overslept?r->Late+1:0;
    if(r->Late==COARSE_RESTS) {
        r->Late=0;
        /* End accounts for the triggering picture as well. */
        r->Awake=AWAKE_PICTURES+1;
    }
    return passed;
}

void TgNvdecRestEnd(TG_NVDEC_REST *r,BOOLEAN completed)
{
    if(r->Awake)--r->Awake;
    if(!completed) {
        TgNvdecRestForget(r);
        return;
    }
    /* The end was somewhere in the last pause: count from its beginning. For a
     * long rest that is next to nothing, and the next pictures, which may be as
     * short, get none. But if the thread overslept, this one may well have been
     * like the others. */
    if(r->Overslept)return;
    r->Lasted[r->Next]=r->Unfinished;
    r->Next=(r->Next+1)%TG_NVDEC_REST_PICTURES;
}
