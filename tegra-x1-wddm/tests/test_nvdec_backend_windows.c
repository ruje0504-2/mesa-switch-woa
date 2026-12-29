/* SPDX-License-Identifier: MIT */
/* The decoder's backend and codec, the Host1x submission and the rest of the
 * thread as they are in the driver. Registers, memory, clock and timers belong
 * to a model which has a time of its own: what this says about times follows
 * from what it puts in, none of them was measured. No firmware is needed, and
 * no picture is really decoded. */
#include "../windows/nvdec_backend.c"
#include <ntimage.h>
#undef ALIGN_UP
#include "nvidia/video/nvdec_drv.h"

static ULONG_PTR cookie=0x00002b992ddfa232ULL;
const IMAGE_LOAD_CONFIG_DIRECTORY64 _load_config_used={
    .Size=sizeof(IMAGE_LOAD_CONFIG_DIRECTORY64),.SecurityCookie=(ULONGLONG)&cookie
};
__declspec(dllimport) __declspec(noreturn) void __stdcall ExitProcess(ULONG);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(ULONG);
__declspec(dllimport) BOOL __stdcall WriteFile(HANDLE,const void *,ULONG,ULONG *,void *);
__declspec(dllimport) HANDLE __stdcall GetProcessHeap(void);
__declspec(dllimport) void *__stdcall HeapAlloc(HANDLE,ULONG,SIZE_T);
__declspec(dllimport) BOOL __stdcall HeapFree(HANDLE,ULONG,void *);
#define CHECK(c) do { if (!(c)) ExitProcess(__LINE__); } while (0)
void *memset(void *p,int v,size_t n){UCHAR *d=p;while(n--)*d++=(UCHAR)v;return p;}
void *memcpy(void *p,const void *q,size_t n){UCHAR *d=p;const UCHAR *s=q;while(n--)*d++=*s++;return p;}
int memcmp(const void *p,const void *q,size_t n)
{const UCHAR *a=p,*b=q;for(;n--;++a,++b)if(*a!=*b)return *a<*b?-1:1;return 0;}
size_t strlen(const char *s){size_t n=0;while(s[n])++n;return n;}

/* --- time ---------------------------------------------------------------- */
#define US 1000ll
#define MS 1000000ll
#define REGISTER_NS 1000ll /* one register access */
enum clock_kind {
    Exact,      /* the timer comes when it should */
    Millisecond,/* any time within a millisecond after that */
    Tick,       /* at the next of the ticks which come each millisecond */
    CoarseTick, /* the same with 15.625 ms */
    Busy,       /* mostly in time, but one of 20 comes 4 ms late */
    Lost,       /* never */
    Stale,      /* later than anybody waits for it */
    ClockKinds
};
static LONGLONG now; /* in ns; the only thing which moves it is pass() */
static LONGLONG worked; /* the part of it which the CPU spent for this thread */
static UINT seed=1;
static UINT Random(UINT n){seed=seed*1664525u+1013904223u;return (seed>>8)%n;}
static struct {
    PEXT_CALLBACK callback;
    PVOID context;
    BOOLEAN refuse,exists,armed,races,raced;
    enum clock_kind kind;
    LONGLONG should,at,latest; /* latest: how much too late the last ones came */
    UINT allocations,deletions,sets,fired;
} timer;
static struct {
    BOOLEAN running,hangs,fails;
    LONGLONG length,end,late; /* late: from the end to the look which saw it */
    UINT starts,looks;
} decoder;
static UINT sleeps;
/* Independently account for pauses from the stalls and event waits seen by
 * the model. The register accesses themselves are not charged. */
static ULONG timeout_ms=2000,budget_us;
/* What the thread did between the last two looks. */
static struct {BOOLEAN stalled,waited;LONGLONG begun,too_long;} last_pause;
static KIRQL level;
static BOOLEAN allowed=TRUE;
BOOLEAN TgGpuDecoderRestPolicy(void){return allowed;}
static struct tg_nvdec_win *win;

static void pass(LONGLONG ns)
{
    const LONGLONG to=now+ns;
    if(timer.armed && timer.at<=to) {
        if(timer.at>now)now=timer.at;
        timer.armed=FALSE;++timer.fired;
        level=DISPATCH_LEVEL;timer.callback((PEX_TIMER)&timer,timer.context);level=PASSIVE_LEVEL;
    }
    now=to;
}
static void work(LONGLONG ns){worked+=ns;pass(ns);}
static LONGLONG ticks(void){return now*24/1250;} /* 19.2 MHz */
#define FIRST_TICK 1000000007ll
static LARGE_INTEGER NTAPI Counter(PLARGE_INTEGER frequency)
{
    LARGE_INTEGER value={.QuadPart=FIRST_TICK+ticks()};
    if(frequency)frequency->QuadPart=19200000;
    return value;
}
/* When the picture at work was begun. */
static LONGLONG begun(void){return (win->rest.Begun-FIRST_TICK)*1250/24;}
static VOID NTAPI Stall(ULONG us)
{
    CHECK(us && us<=50 && !level);
    if(decoder.running) {
        CHECK(us==min(10u,budget_us));
        budget_us-=us;
    }
    last_pause.stalled=TRUE;last_pause.waited=FALSE;last_pause.begun=now;
    work(us*US);
}
static PEX_TIMER AllocateTimer(PEXT_CALLBACK callback,PVOID context,ULONG flags)
{
    CHECK(callback && context && flags==EX_TIMER_HIGH_RESOLUTION && !level && !timer.exists);
    ++timer.allocations;
    if(timer.refuse)return NULL;
    timer.exists=TRUE;timer.callback=callback;timer.context=context;
    return (PEX_TIMER)&timer;
}
static BOOLEAN SetTimer(PEX_TIMER t,LONGLONG due,LONGLONG period,PEXT_SET_PARAMETERS params)
{
    CHECK(t==(PEX_TIMER)&timer && timer.exists && due<0 && !period && !params && !level);
    const BOOLEAN before=timer.armed;
    const LONGLONG should=now-due*100;
    CHECK(should-now<=budget_us*US);
    LONGLONG late=0;
    /* A rest is worth it, and ends before the picture can have been finished,
     * unless it is one of the short ones after that. */
    CHECK(-due>=2500 && (-due==2500 || should-begun()<=win->rest.From*US+2*US));
    /* It may expire just now instead, too late to be cancelled. */
    if(before && timer.races && Random(2)){timer.at=now;pass(0);timer.raced=TRUE;}
    switch(timer.kind) {
    case Exact: break;
    case Millisecond: late=Random(1000)*US; break;
    case Tick: late=(MS-should%MS)%MS; break;
    case CoarseTick: late=(15625*US-should%(15625*US))%(15625*US); break;
    case Busy: late=Random(20)?Random(500)*US:4*MS; break;
    case Lost: late=MAXLONGLONG/2; break;
    case Stale: late=40*MS; break;
    default: CHECK(FALSE);
    }
    if(late>timer.latest)timer.latest=late;
    timer.should=should;timer.at=should+late;timer.armed=TRUE;++timer.sets;
    return before;
}
static BOOLEAN DeleteTimer(PEX_TIMER t,BOOLEAN cancel,BOOLEAN wait,PEXT_DELETE_PARAMETERS params)
{
    CHECK(t==(PEX_TIMER)&timer && timer.exists && cancel && wait && !params && !level);
    timer.exists=timer.armed=FALSE;++timer.deletions;return FALSE;
}
static VOID NTAPI InitializeEvent(PRKEVENT e,EVENT_TYPE type,BOOLEAN state)
{CHECK(e && type==SynchronizationEvent && !state);e->Header.SignalState=0;}
static VOID NTAPI ClearEvent(PRKEVENT e){CHECK(win && e==&win->rest.Due);e->Header.SignalState=0;timer.raced=FALSE;}
static LONG NTAPI SetEvent(PRKEVENT e,KPRIORITY increment,BOOLEAN wait)
{
    CHECK(win && e==&win->rest.Due && level==DISPATCH_LEVEL && increment==IO_SOUND_INCREMENT && !wait);
    e->Header.SignalState=1;return 0;
}
static NTSTATUS NTAPI WaitObject(PVOID object,KWAIT_REASON reason,KPROCESSOR_MODE mode,BOOLEAN alertable,PLARGE_INTEGER limit)
{
    CHECK(win && object==&win->rest.Due && reason==Executive && mode==KernelMode && !alertable && !level);
    CHECK(limit && limit->QuadPart<0);
    KEVENT *const e=object;
    const LONGLONG until=now-limit->QuadPart*100;
    const LONGLONG deadline=now+budget_us*US;
    CHECK(until==min(timer.should+20*MS,deadline));
    /* At 19.2 MHz each 96 ticks are five microseconds. */
    const LONGLONG before=(Counter(NULL).QuadPart-win->rest.Begun)*5/96;
    ++sleeps;
    last_pause.stalled=FALSE;last_pause.waited=TRUE;last_pause.begun=now;
    CHECK(!e->Header.SignalState || timer.raced);
    if(!e->Header.SignalState) {
        /* A normal timer is given up only at the channel deadline. */
        CHECK(!timer.armed || timer.kind==Lost || timer.kind==Stale || timer.at<until || until==deadline);
        pass((timer.armed && timer.at<until?timer.at:until)-now);
    }
    const LONGLONG after=(Counter(NULL).QuadPart-win->rest.Begun)*5/96;
    const LONGLONG charge=max(1ll,after-before);
    budget_us=charge>=budget_us?0:budget_us-(ULONG)charge;
    last_pause.too_long=now-timer.should;
    if(!e->Header.SignalState)return STATUS_TIMEOUT;
    e->Header.SignalState=0;return STATUS_SUCCESS;
}
LARGE_INTEGER (NTAPI *const __imp_KeQueryPerformanceCounter)(PLARGE_INTEGER)=Counter;
VOID (NTAPI *const __imp_KeStallExecutionProcessor)(ULONG)=Stall;
__typeof__(&ExAllocateTimer) const __imp_ExAllocateTimer=AllocateTimer;
__typeof__(&ExSetTimer) const __imp_ExSetTimer=SetTimer;
__typeof__(&ExDeleteTimer) const __imp_ExDeleteTimer=DeleteTimer;
VOID (NTAPI *const __imp_KeInitializeEvent)(PRKEVENT,EVENT_TYPE,BOOLEAN)=InitializeEvent;
VOID (NTAPI *const __imp_KeClearEvent)(PRKEVENT)=ClearEvent;
LONG (NTAPI *const __imp_KeSetEvent)(PRKEVENT,KPRIORITY,BOOLEAN)=SetEvent;
NTSTATUS (NTAPI *const __imp_KeWaitForSingleObject)(PVOID,KWAIT_REASON,KPROCESSOR_MODE,BOOLEAN,PLARGE_INTEGER)=WaitObject;

/* --- memory -------------------------------------------------------------- */
static UINT objects,allocations;
/* Keep poisoned DMA storage unavailable for reuse throughout the test.
 * Preserve the original heap address independently of page alignment. */
struct dma_block { struct dma_block *next; };
static struct dma_block *blocks;
static BOOLEAN refuse_finish;
static PVOID NTAPI PoolAllocate(POOL_FLAGS flags,SIZE_T bytes,ULONG tag)
{
    CHECK(flags==POOL_FLAG_NON_PAGED && tag=='cvdN' && !level);
    PVOID p=HeapAlloc(GetProcessHeap(),0,bytes);
    CHECK(p);memset(p,0xcc,bytes);++objects;win=p;return p;
}
static VOID NTAPI PoolFree(PVOID p,ULONG tag)
{
    /* Nothing refers to the event in there any more. */
    CHECK(p==win && tag=='cvdN' && objects && !timer.exists);
    --objects;win=NULL;CHECK(HeapFree(GetProcessHeap(),0,p));
}
PVOID (NTAPI *const __imp_ExAllocatePool2)(POOL_FLAGS,SIZE_T,ULONG)=PoolAllocate;
VOID (NTAPI *const __imp_ExFreePoolWithTag)(PVOID,ULONG)=PoolFree;
static SIZE_T NTAPI Compare(const VOID *a,const VOID *b,SIZE_T n)
{const UCHAR *p=a,*q=b;SIZE_T i=0;while(i<n && p[i]==q[i])++i;return i;}
SIZE_T (NTAPI *const __imp_RtlCompareMemory)(const VOID *,const VOID *,SIZE_T)=Compare;
NTSTATUS TgNvdecMemoryInit(TG_NVDEC_MEMORY *m,const DXGKRNL_INTERFACE *d)
{memset(m,0,sizeof(*m));m->Dxgk=d;return STATUS_SUCCESS;}
BOOLEAN TgNvdecMemoryAllocate(TG_NVDEC_MEMORY *m,SIZE_T bytes,struct tg_nvdec_dma *out)
{
    static UINT64 bus=0x80000000u;
    CHECK(m==&win->memory && bytes && !out->cpu);
    CHECK(bytes<=MAXULONG_PTR-PAGE_SIZE-sizeof(struct dma_block));
    struct dma_block *b=HeapAlloc(GetProcessHeap(),8,sizeof(*b)+bytes+PAGE_SIZE);
    CHECK(b);b->next=blocks;blocks=b;
    out->cpu=(PVOID)(((ULONG_PTR)(b+1)+PAGE_SIZE-1)&~(ULONG_PTR)(PAGE_SIZE-1));
    out->bus=bus;out->size=bytes;bus+=(bytes+PAGE_SIZE-1)&~(UINT64)(PAGE_SIZE-1);
    ++allocations;return TRUE;
}
/* Keep stale references observable until the final check. */
VOID TgNvdecMemoryRetire(TG_NVDEC_MEMORY *m,struct tg_nvdec_dma *dma)
{
    CHECK(m==&win->memory);
    if(dma->cpu){memset(dma->cpu,0xdd,dma->size);--allocations;}
    memset(dma,0,sizeof(*dma));
}
NTSTATUS TgNvdecMemoryRetryRetired(TG_NVDEC_MEMORY *m){CHECK(m==&win->memory);return STATUS_SUCCESS;}
NTSTATUS TgNvdecMemoryFinish(TG_NVDEC_MEMORY *m)
{
    CHECK(m==&win->memory && !allocations);
    return refuse_finish?STATUS_DEVICE_BUSY:STATUS_SUCCESS;
}

/* --- trace --------------------------------------------------------------- */
static BOOLEAN traced;
static UINT traces;
static TG_GPU_SUBMISSION_TIMING last_trace;
ULONGLONG TgGpuTimingClock(VOID){return (ULONGLONG)Counter(NULL).QuadPart;}
TG_GPU_SUBMISSION_TIMING *TgGpuBeginTiming(TG_GPU_SUBMISSION_TIMING *sample,enum tg_gpu_timing_kind kind)
{
    CHECK(sample && kind==TgGpuTimingDecode);
    if(!traced)return NULL;
    *sample=(TG_GPU_SUBMISSION_TIMING){.Kind=kind};sample->Ticks[0]=TgGpuTimingClock();return sample;
}
VOID TgGpuEndTiming(TG_GPU_SUBMISSION_TIMING *sample,NTSTATUS status)
{
    if(!sample)return;
    sample->Ticks[11]=TgGpuTimingClock();sample->Status=status;last_trace=*sample;++traces;
}

/* --- registers ----------------------------------------------------------- */
#define CHANNEL 11u
#define SYNCPOINT 191u
#define CH (CHANNEL*0x4000u)
#define SYNC (0x2100u+0xf80u+4u*SYNCPOINT)
static ULONG host[0x40000/4],car[0x1000/4],mc[0x1000/4],pmc[0x1000/4],falcon[0x40000/4];
static ULONG *aperture(enum tg_nvdec_aperture ap)
{
    switch(ap) {
    case TG_NVDEC_AP_NVDEC: return falcon;
    case TG_NVDEC_AP_HOST1X: return host;
    case TG_NVDEC_AP_PMC: return pmc;
    case TG_NVDEC_AP_CAR: return car;
    case TG_NVDEC_AP_MC: return mc;
    }
    ExitProcess(__LINE__);
}
static nvdec_status_s *picture_status(void)
{
    const struct tg_nvdec *e=&win->engine;
    return e->arena.cpu?(nvdec_status_s *)((UCHAR *)e->arena.cpu+e->arena_used-4096):NULL;
}
static UINT macroblocks;
static uint32_t Read(void *ctx,enum tg_nvdec_aperture ap,uint32_t off)
{
    CHECK(ctx==&host && !level);work(REGISTER_NS);
    if(ap==TG_NVDEC_AP_HOST1X && off==SYNC && decoder.running) {
        ++decoder.looks;
        if(!decoder.hangs && now>=decoder.end) {
            decoder.running=FALSE;decoder.late=now-decoder.end;++host[SYNC/4];
            if(win->engine.in_flight) {
                nvdec_status_s *st=picture_status();
                st->mbs_correctly_decoded=macroblocks-decoder.fails;st->mbs_in_error=decoder.fails;
                st->cycle_count=77;
            }
        }
    }
    return aperture(ap)[off/4];
}
static void Write(void *ctx,enum tg_nvdec_aperture ap,uint32_t off,uint32_t v)
{
    CHECK(ctx==&host && !level && ap!=TG_NVDEC_AP_PMC && !(ap==TG_NVDEC_AP_HOST1X && off==SYNC));
    work(REGISTER_NS);aperture(ap)[off/4]=v;
    if(ap==TG_NVDEC_AP_CAR) {
        if(off==0x29cu)car[0x298/4]|=v;
        if(off==0x2a0u)car[0x298/4]&=~v;
        if(off==0x2a8u)car[0x2a4/4]|=v;
        if(off==0x2acu)car[0x2a4/4]&=~v;
    }
    if(ap==TG_NVDEC_AP_MC && off==0x970u)mc[0x974/4]=v;
    if(ap==TG_NVDEC_AP_HOST1X) {
        if(off==0x21b0u)host[CH/4]|=1u<<11;
        if(off==CH+0x24u && (v&7u)==7u)host[(CH+0x1c)/4]=host[(CH+0x18)/4];
        if((off==CH+0x24u && (v&1u)) || off==0x21b0u)decoder.running=FALSE;
        if(off==CH+0x18u && v==16u) {
            budget_us=timeout_ms*1000u;
            decoder.running=TRUE;decoder.end=now+decoder.length;decoder.looks=0;++decoder.starts;
        }
    }
}
static void Delay(void *ctx,uint32_t us){CHECK(ctx==&host && !level);work(us*US);}
static bool Clock(void *ctx){CHECK(ctx==&host);return true;}
static const struct tg_nvdec_platform_io io={host,Read,Write,Delay};
static const struct tg_nvdec_platform_owner owner={host,0x12127u,0x48115408u,Clock,Clock,Clock};
static const DXGKRNL_INTERFACE dxgk;

static struct tg_nvdec_win *create(void)
{
    struct tg_nvdec_win *w=NULL;
    memset(host,0,sizeof(host));memset(car,0,sizeof(car));memset(mc,0,sizeof(mc));memset(falcon,0,sizeof(falcon));
    pmc[0x38/4]=0x3ffecf4d;car[0x298/4]=0x342;car[0x2a4/4]=0x0fe9d09d;car[0x698/4]=0xe0000000;
    host[CH/4]=1u<<11;host[(CH+0x24)/4]=1u;host[SYNC/4]=MAXULONG-2;
    decoder.length=MS;decoder.hangs=decoder.fails=decoder.running=FALSE;timer.kind=Exact;
    CHECK(TgNvdecCreate(&dxgk,&io,&owner,CHANNEL,SYNCPOINT,&w)==STATUS_SUCCESS && w==win);
    /* What loading and starting the real firmware leaves behind. */
    w->engine.firmware_loaded=w->engine.booted=true;w->firmware_ready=TRUE;
    return w;
}
static void destroy(struct tg_nvdec_win *w)
{
    CHECK(TgNvdecDestroy(w)==STATUS_SUCCESS && !objects && !allocations && !timer.exists);
}

/* --- the backend --------------------------------------------------------- */
static struct tg_nvdec_h264_pic picture(UINT width,UINT height,UINT slot)
{
    struct tg_nvdec_h264_pic p;
    memset(&p,0,sizeof(p));
    p.width=width;p.height=height;p.coded_width=width;p.coded_height=(height+15u)&~15u;
    p.chroma_format_idc=1;p.bit_depth_luma=p.bit_depth_chroma=8;
    p.log2_max_frame_num_minus4=p.log2_max_pic_order_cnt_lsb_minus4=4;
    p.frame_mbs_only_flag=p.direct_8x8_inference_flag=true;p.curr_slot=slot;
    return p;
}
static UCHAR *output;
static const UINT8 stream[8]={0,0,1,0x65,1,2,3,4};
static const UINT32 offsets[2]={0,8};
static NTSTATUS decode_one(struct tg_nvdec_win *w,UINT slot,struct tg_nvdec_status *st)
{
    const struct tg_nvdec_h264_pic p=picture(w->width,w->height,slot);
    UINT32 expected=1,observed=0;
    const NTSTATUS status=TgNvdecDecode(w,&p,stream,sizeof(stream),offsets,1,output,w->frame_size,st,&expected,&observed);
    CHECK(status!=STATUS_SUCCESS || expected==observed);
    CHECK(!w->timing && !w->engine.in_flight);
    return status;
}
static void whole_pictures(BOOLEAN with_timer)
{
    struct tg_nvdec_status st;
    UINT32 pitch,height,bytes;
    timer.refuse=!with_timer;
    struct tg_nvdec_win *w=create();
    CHECK(TgNvdecDecode(NULL,NULL,NULL,0,NULL,0,NULL,0,NULL,NULL,NULL)==STATUS_INVALID_PARAMETER);
    CHECK(TgNvdecConfigure(w,1280,720,&pitch,&height,&bytes)==STATUS_SUCCESS && pitch==1280 && height==720 && bytes==1382400);
    macroblocks=80*45;decoder.length=6*MS+500*US;traced=TRUE;
    for(UINT i=0;i<40;++i) {
        const UINT before=traces,asleep=sleeps;
        const LONGLONG cpu=worked,start=now;
        memset(w->surfaces[i%17].cpu,(int)(i+1),w->surfaces[i%17].size);
        output[bytes]=0xa5;
        CHECK(decode_one(w,i%17,&st)==STATUS_SUCCESS);
        for(UINT at=0;at<bytes;at+=4093)CHECK(output[at]==i+1);
        CHECK(output[bytes-1]==i+1 && output[bytes]==0xa5);
        CHECK(st.mbs_correctly_decoded==macroblocks && st.cycles==77);
        /* One record for each: prepared, decoded, copied. */
        const TG_GPU_SUBMISSION_TIMING *t=&last_trace;
        CHECK(traces==before+1 && t->Kind==TgGpuTimingDecode && t->Status==STATUS_SUCCESS && t->Bytes==sizeof(stream));
        CHECK(t->Ticks[0]<=t->Ticks[1] && t->Ticks[1]<t->Ticks[2] && t->Ticks[2]<=t->Ticks[11] && !t->Ticks[3]);
        /* In units of 10 us. The registers of the channel take some, too. */
        const ULONGLONG lasted=(t->Ticks[2]-t->Ticks[1])/192;
        CHECK(lasted>=650 && lasted<=656u+(i<16?26u:0u));
        CHECK(t->Polls==decoder.looks-1);
        /* Once it knows how long they take, the CPU is free for most of it. */
        if(!with_timer)CHECK(sleeps==asleep && t->Polls>=590 && t->Polls<=650 && worked-cpu==now-start);
        else if(i>=16)CHECK(sleeps==asleep+1 && t->Polls<=160 && worked-cpu<=(now-start)*3/10);
    }
    /* A picture with errors is none, but it took its time like the others. */
    decoder.fails=TRUE;CHECK(decode_one(w,3,&st)==STATUS_DEVICE_DATA_ERROR && st.mbs_in_error==1);decoder.fails=FALSE;
    CHECK(last_trace.Status==STATUS_DEVICE_DATA_ERROR && last_trace.Ticks[2]);
    CHECK(decode_one(w,4,&st)==STATUS_SUCCESS);
    if(with_timer)CHECK(last_trace.Polls<=160);
    /* Refused before it starts: nothing is said about the decoder's time. */
    const UINT starts=decoder.starts;
    w->engine.scratch_coded_width=64;
    CHECK(decode_one(w,4,&st)!=STATUS_SUCCESS && decoder.starts==starts && !last_trace.Ticks[1] && !last_trace.Ticks[2] && last_trace.Ticks[11]);
    w->engine.scratch_coded_width=1280;
    /* Nothing is traced, thus nothing is counted. */
    const UINT before=traces;
    traced=FALSE;CHECK(decode_one(w,5,&st)==STATUS_SUCCESS && traces==before);
    /* A new size: the first pictures are watched again. */
    CHECK(TgNvdecConfigure(w,1920,1080,&pitch,&height,&bytes)==STATUS_SUCCESS && bytes==3342336);
    for(UINT i=0;i<TG_NVDEC_REST_PICTURES;++i)CHECK(!w->rest.Lasted[i]);
    w->engine.scratch_coded_width=0;w->engine.scratch_coded_height=0;
    win_dma_free(w,&w->engine.scratch);
    macroblocks=120*68;decoder.length=2*MS;traced=TRUE;
    CHECK(decode_one(w,0,&st)==STATUS_SUCCESS);
    const LONGLONG took=(LONGLONG)(last_trace.Ticks[2]-last_trace.Ticks[1])*1250/24;
    CHECK(took>=2*MS && took<=2*MS+300*US);
    /* A decoder which never comes to an end: the time limit holds, the channel
     * and the decoder are stopped, and it takes a new start. */
    for(UINT i=0;i<20;++i)CHECK(decode_one(w,i%17,&st)==STATUS_SUCCESS);
    const LONGLONG cpu=worked,start=now;
    decoder.hangs=TRUE;
    CHECK(decode_one(w,1,&st)==STATUS_IO_TIMEOUT);
    /* The looks themselves take time which the limit does not count. */
    CHECK(now-start>=2000*MS && now-start<=(with_timer?2012*MS:2205*MS) && !decoder.running);
    if(with_timer)CHECK(worked-cpu<=12*MS);
    CHECK(!w->engine.booted && w->platform.quiesced && !TgNvdecFirmwareReady(w));
    for(UINT i=0;i<TG_NVDEC_REST_PICTURES;++i)CHECK(!w->rest.Lasted[i]);
    CHECK(decode_one(w,2,&st)!=STATUS_SUCCESS);
    /* The object stays complete until it can be given up. */
    refuse_finish=TRUE;CHECK(TgNvdecDestroy(w)==STATUS_DEVICE_BUSY && win==w && timer.exists==with_timer);
    refuse_finish=FALSE;destroy(w);
    timer.refuse=FALSE;
}

/* --- the rest ------------------------------------------------------------ */
enum pictures {
    Same1080,  /* 15 ms each: 8160 macroblocks at 375 cycles and 204 MHz */
    Same720,   /* 6.6 ms, the same with 3600 */
    Varied,    /* 12 to 18 ms */
    Kinds,     /* one of 15 ms, then three of 9 ms */
    Shorter,   /* 24 ms, and 8 ms from the middle on */
    PictureKinds,
    Nearly=PictureKinds /* 25.4 ms, but one of 20 takes 24 ms */
};
static LONGLONG length_of(enum pictures kind,UINT i,UINT count)
{
    switch(kind) {
    case Same1080: return 15*MS;
    case Same720: return 6600*US;
    case Varied: return 12*MS+Random(6000)*US;
    case Kinds: return i%4?9*MS:15*MS;
    case Shorter: return i<count/2?24*MS:8*MS;
    default: return i%20?25400*US:24*MS;
    }
}
static void say(const char *text)
{
    const ULONG n=(ULONG)strlen(text);ULONG written;
    CHECK(WriteFile(GetStdHandle((ULONG)-11),text,n,&written,NULL) && written==n);
}
static void number(LONGLONG v,UINT decimals,UINT width)
{
    char text[32];UINT n=sizeof(text);UINT digits=0;
    text[--n]=0;
    do {
        if(decimals && digits==decimals)text[--n]='.';
        text[--n]=(char)('0'+v%10);v/=10;++digits;
    } while(v || digits<=decimals);
    while(sizeof(text)-1-n<width)text[--n]=' ';
    say(text+n);
}
/* What was learned from a finished picture: the time of the last look which did
 * not see its end, but nothing if the thread slept too long after that one. */
static void learned(const TG_NVDEC_REST *r,ULONG next)
{
    const LONGLONG expected=last_pause.stalled || last_pause.waited?last_pause.begun-begun():0;
    if(last_pause.waited && last_pause.too_long>MS+US){CHECK(r->Next==next);return;}
    if(last_pause.waited && last_pause.too_long>MS-US && r->Next==next)return; /* too close to say */
    CHECK(r->Next==(next+1)%TG_NVDEC_REST_PICTURES);
    CHECK(r->Lasted[next]*US<=expected+US && r->Lasted[next]*US>=expected-2*US);
}
static struct {LONGLONG total,busy,late,worst;UINT sleeps,looks;} result;
/* A number of pictures through the submission of the backend, which sees them
 * as they are in the driver. */
static void run(BOOLEAN rest,enum clock_kind kind,enum pictures pictures,UINT count)
{
    UINT8 gather[64];
    LONGLONG last[TG_NVDEC_REST_PICTURES]={0};
    allowed=rest;
    struct tg_nvdec_win *w=create();
    const struct tg_nvdec_dma dma={gather,0x90000000u,sizeof(gather)};
    memset(&result,0,sizeof(result));timer.kind=kind;timer.latest=0;
    CHECK(!!w->rest.Timer==rest);
    for(UINT i=0;i<count;++i) {
        UINT32 expected=0,observed=1;
        LONGLONG shortest=MAXLONGLONG;
        const LONGLONG start=now,cpu=worked;const UINT asleep=sleeps;const ULONG next=w->rest.Next;
        decoder.length=length_of(pictures,i,count);memset(&last_pause,0,sizeof(last_pause));
        CHECK(win_submit(w,&dma,5,SYNCPOINT,2000,&expected,&observed)==TG_NVDEC_OK && expected==observed);
        CHECK(!decoder.running && host[(CH+0x24)/4]==1u);
        learned(&w->rest,next);
        for(UINT k=0;k<TG_NVDEC_REST_PICTURES;++k)shortest=min(shortest,last[k]);
        /* A picture which is not shorter than all of the last ones, but for a
         * bit, waits for one short step, or for its timer, at most. */
        if(decoder.length>=shortest-shortest/16 && timer.latest<=MS)
            CHECK(decoder.late<=(rest && decoder.length>=MS?250*US+timer.latest:10*US)+3*REGISTER_NS);
        last[i%TG_NVDEC_REST_PICTURES]=decoder.length;
        result.total+=now-start;result.busy+=worked-cpu;result.late+=decoder.late;result.worst=max(result.worst,decoder.late);
        result.sleeps+=sleeps-asleep;result.looks+=decoder.looks;
        pass(Random(20000)*US); /* the copy, and whatever else before the next one */
    }
    destroy(w);
    allowed=TRUE;
}
static void rests(void)
{
    static const char *const names[PictureKinds]={
        "15 ms                 ","6.6 ms                ","12 to 18 ms           ","15, 9, 9, 9 ms        ","24 ms, later 8 ms     "};
    static const char *const clocks[ClockKinds]={
        "exact timer            ","up to 1 ms late        ","ticks of 1 ms          ","ticks of 15.6 ms       ",
        "1 of 20 is 4 ms late   ","timer never comes      ","timer is 40 ms late    "};
    enum {Count=2000};
    say("                                               the end is seen after        CPU  sleeps per\n"
        "pictures of           clock                    mean  at most (us)       busy (%)   picture\n");
    for(UINT p=0;p<PictureKinds;++p) {
        run(FALSE,Exact,p,64);
        CHECK(!result.sleeps && result.busy==result.total && result.worst<=13*US);
        say(names[p]);say("never sleeps           ");number(result.late/64/10,2,5);number(result.worst/10,2,12);
        number(result.busy*1000/result.total,1,13);number(0,2,9);say("\n");
        for(UINT c=0;c<ClockKinds;++c) {
            run(TRUE,c,p,Count);
            const LONGLONG mean=result.late/Count,busy=result.busy*1000/result.total;
            say(names[p]);say(clocks[c]);number(mean/10,2,5);number(result.worst/10,2,12);
            number(busy,1,13);number(result.sleeps*100ll/Count,2,9);say("\n");
            if(c<=Tick) {
                /* Awake from a sixteenth and a millisecond before the end. */
                if(p==Same1080)CHECK(busy<=145 && mean<=20*US);
                if(p==Same720)CHECK(busy<=230 && mean<=20*US);
                if(p==Varied || p==Kinds)CHECK(busy<=330 && mean<=600*US);
                if(p==Shorter)CHECK(busy<=170 && mean<=60*US && result.worst<=16*MS);
            }
            /* It pays, or it is given up soon enough. */
            if(c==Busy)CHECK(mean<=800*US && busy<=250);
            if(c>=CoarseTick && c!=Busy)CHECK(mean<=400*US && result.worst<=22*MS);
        }
    }
    run(TRUE,Exact,Nearly,Count);
}
/* A clock which was too coarse may be a good one later. */
static void recovers(void)
{
    UINT8 gather[64];
    const struct tg_nvdec_dma dma={gather,0x90000000u,sizeof(gather)};
    struct tg_nvdec_win *w=create();
    UINT asleep=0;
    decoder.length=15*MS;
    for(UINT i=0;i<1200;++i) {
        UINT32 expected=0,observed=1;
        timer.kind=i<300?CoarseTick:Exact;
        if(i==270)CHECK(sleeps-asleep<=8);
        if(i==600)asleep=sleeps;
        if(!i)asleep=sleeps;
        CHECK(win_submit(w,&dma,5,SYNCPOINT,2000,&expected,&observed)==TG_NVDEC_OK && expected==observed);
    }
    CHECK(sleeps-asleep==600);
    destroy(w);
}
/* Whatever else happens to the event and to the clock, each picture comes to
 * its end, and none before. */
static void disturbed(void)
{
    UINT8 gather[64];
    const struct tg_nvdec_dma dma={gather,0x90000000u,sizeof(gather)};
    struct tg_nvdec_win *w=create();
    LONGLONG least=0;
    UINT late=0;
    timer.races=TRUE;
    for(UINT i=0;i<30000;++i) {
        UINT32 expected=0,observed=1;
        const LONGLONG start=now;const ULONG next=w->rest.Next;
        memset(&last_pause,0,sizeof(last_pause));
        timer.kind=Random(8)?Random(Tick+1):Random(ClockKinds);
        /* For a while they take a certain time at least, then another. */
        if(!(i%64))least=Random(4)?Random(Random(2)?9000:1500)*US:0;
        decoder.length=least+(Random(3)?Random(3000)*US:Random(200)*US);
        if(!Random(4))w->rest.Due.Header.SignalState=1; /* somebody was too late */
        if(!Random(500))TgNvdecRestForget(&w->rest);
        if(!Random(50))decoder.length=0; /* finished at the first look */
        const BOOLEAN hangs=!Random(1000);
        decoder.hangs=hangs;
        timeout_ms=hangs?50:2000;
        const enum tg_nvdec_result r=win_submit(w,&dma,5,SYNCPOINT,timeout_ms,&expected,&observed);
        CHECK(r==(hangs?TG_NVDEC_ERR_TIMEOUT:TG_NVDEC_OK) && !decoder.running);
        CHECK(observed==expected-(hangs?1u:0u) && now-start>=(hangs?50*MS:decoder.length));
        CHECK(now-start<=(hangs?50*MS:decoder.length)+80*MS);
        if(!hangs)learned(&w->rest,next);
        for(UINT k=0;hangs && k<TG_NVDEC_REST_PICTURES;++k)CHECK(!w->rest.Lasted[k]);
        late+=!hangs && decoder.late>300*US;
    }
    CHECK(late>100 && late<10000);
    decoder.hangs=FALSE;destroy(w);
}

/* A learned long picture must not extend a short deadline, even when the
 * timer is lost. Completion exactly on the last look still wins. */
static void pause_limits(void)
{
    UINT8 gather[64];
    const struct tg_nvdec_dma dma={gather,0x90000000u,sizeof(gather)};
    struct tg_nvdec_win *w=create();
    TG_NVDEC_REST *r=&w->rest;
    timer.races=FALSE;timer.kind=Lost;timeout_ms=1;
    for(UINT i=0;i<2;++i) {
        for(UINT k=0;k<TG_NVDEC_REST_PICTURES;++k)r->Lasted[k]=20000;
        UINT32 expected=0,observed=0;
        const UINT waits=sleeps;
        decoder.hangs=i==0;decoder.length=MS;
        CHECK(win_submit(w,&dma,5,SYNCPOINT,timeout_ms,&expected,&observed)==
              (i?TG_NVDEC_OK:TG_NVDEC_ERR_TIMEOUT));
        CHECK(sleeps==waits+1 && timer.should-last_pause.begun==MS && !last_pause.too_long);
        CHECK(!budget_us && decoder.looks==2 && !decoder.running && host[(CH+0x24)/4]==1);
        CHECK(observed==expected-(i?0u:1u));
    }
    timeout_ms=2000;
    destroy(w);
}

/* Four late waits affect the next 256 complete pictures. The 257th uses
 * the timer again. Check the short final stall separately with a live timer. */
static void awake_interval(void)
{
    struct tg_nvdec_win *w=create();
    TG_NVDEC_REST *r=&w->rest;
    for(UINT k=0;k<TG_NVDEC_REST_PICTURES;++k)r->Lasted[k]=10000;
    timer.kind=Lost;
    for(UINT i=0;i<4;++i) {
        TgNvdecRestBegin(r);budget_us=30000;
        CHECK(TgNvdecRestPause(r,budget_us)==28375 && r->Overslept);
        TgNvdecRestEnd(r,TRUE);
        CHECK(r->Awake==(i==3?256u:0u));
    }
    const UINT sets=timer.sets;
    timer.kind=Exact;
    for(UINT i=0;i<256;++i) {
        TgNvdecRestBegin(r);
        CHECK(TgNvdecRestPause(r,5000)==10 && timer.sets==sets);
        pass(2*MS);
        CHECK(TgNvdecRestPause(r,5000)==10 && timer.sets==sets);
        TgNvdecRestEnd(r,TRUE);
        CHECK(r->Awake==255-i);
    }
    TgNvdecRestBegin(r);budget_us=5000;
    CHECK(TgNvdecRestPause(r,budget_us)>=250 && timer.sets==sets+1);
    TgNvdecRestEnd(r,TRUE);
    TgNvdecRestBegin(r);pass(4*MS);
    const LONGLONG start=now;
    CHECK(TgNvdecRestPause(r,7)==7 && now-start==7*US && timer.sets==sets+1);
    TgNvdecRestEnd(r,FALSE);
    destroy(w);
}

/* Saturation at either sample and a tick delta too large to scale in a
 * signed 64-bit product must never yield another zero-length sleep. */
static void clock_limits(void)
{
    struct tg_nvdec_win *w=create();
    TG_NVDEC_REST *r=&w->rest;
    TgNvdecRestBegin(r);
    pass((MAXLONG-100ll)*US);
    budget_us=1000;
    CHECK(TgNvdecRestPause(r,budget_us)==1000 && r->Overslept);
    TgNvdecRestEnd(r,TRUE);
    CHECK(!r->Next);
    const UINT sets=timer.sets;
    for(UINT i=0;i<2;++i) {
        TgNvdecRestBegin(r);
        pass(i?500000000ll*MS:(MAXLONG+10ll)*US);
        const LONGLONG start=now;
        CHECK(TgNvdecRestPause(r,1234)==1234 && r->Overslept && now==start && timer.sets==sets);
        TgNvdecRestEnd(r,TRUE);
        CHECK(!r->Next);
    }
    destroy(w);
}

void start(void)
{
    output=HeapAlloc(GetProcessHeap(),0,3342336+1);CHECK(output);
    whole_pictures(TRUE);
    whole_pictures(FALSE);
    CHECK(timer.allocations==2 && timer.deletions==1);
    /* Switched off, there is no timer in the first place. */
    allowed=FALSE;destroy(create());CHECK(timer.allocations==2);allowed=TRUE;
    /* It may be given up more than once. */
    struct tg_nvdec_win *const w=create();
    TgNvdecRestDelete(&w->rest);CHECK(!timer.exists);destroy(w);
    rests();
    recovers();
    disturbed();
    pause_limits();
    awake_interval();
    clock_limits();
    CHECK(!allocations && !objects && !timer.exists);
    while(blocks) {
        struct dma_block *b=blocks;
        blocks=b->next;
        CHECK(HeapFree(GetProcessHeap(),0,b));
    }
    CHECK(HeapFree(GetProcessHeap(),0,output));output=NULL;
    say("PASS: decoder backend, waits and rests (model of registers, memory, clock and timers)\n");
    ExitProcess(0);
}
