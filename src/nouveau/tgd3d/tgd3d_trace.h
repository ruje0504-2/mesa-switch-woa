/* SPDX-License-Identifier: MIT
 *
 * Opt-in ETW provider. Version 2 appends the emitter's process creation
 * FILETIME to each v1 payload. This is identity, not an event clock: live
 * consumers use raw QPC stamps so wall-clock corrections cannot hide events.
 */
#ifndef TGD3D_TRACE_H
#define TGD3D_TRACE_H

#include <windows.h>
#include <stdint.h>

/* {5f0c4c6e-7a0b-4b52-9d3a-2f6d1e8b4a11} */
#define TGD3D_TRACE_GUID_INIT \
   {0x5f0c4c6e, 0x7a0b, 0x4b52, {0x9d, 0x3a, 0x2f, 0x6d, 0x1e, 0x8b, 0x4a, 0x11}}

enum tgd3d_trace_event {
   TGD3D_TRACE_OPEN_ADAPTER = 1,   /* arg0 interface, arg1 version */
   TGD3D_TRACE_ADAPTER_INFO,       /* arg0 flags, arg1 budget bytes */
   TGD3D_TRACE_VULKAN,             /* arg0 LUID, arg1 api version | nvk << 32 */
   TGD3D_TRACE_CREATE_DEVICE,      /* arg0 interface, arg1 stage on failure */
   TGD3D_TRACE_DESTROY_DEVICE,
   TGD3D_TRACE_RUNTIME_MEMORY,     /* arg0 stage << 32 | allocation, arg1 value */
   TGD3D_TRACE_RUNTIME_CONTEXT,    /* arg0 stage */
   TGD3D_TRACE_RESOURCE,           /* Entry only: dimension << 32 | bind, width << 32 | height */
   TGD3D_TRACE_OPEN_RESOURCE,      /* arg0 width << 32 | height, arg1 pitch */
   TGD3D_TRACE_SET_DISPLAY_MODE,   /* arg0 allocation */
   TGD3D_TRACE_ROTATE,             /* arg0 resources */
   TGD3D_TRACE_BLT,                /* arg0 flags, arg1 rotate */
   TGD3D_TRACE_SHADER,             /* arg0 stage << 32 | token count, arg1 microseconds */
   /* E_PENDING is entry; the matching result is return, paired by PID/TID.
    * These events must not be counted as successful device creation/submission. */
   TGD3D_TRACE_DEVICE_STAGE,       /* arg0 creation stage 1..5, arg1 Device address */
   TGD3D_TRACE_SHADER_PHASE,       /* arg0 phase << 32 | stage, arg1 Shader address. Phase 1 conversion,
                                    * 2 code when it is created, 3 code by a thread (arg1 ShaderProgram),
                                    * 4 a draw needs code which was not ready */
   TGD3D_TRACE_SUBMIT_PHASE,       /* arg0 phase (1 runtime signal, 2 Vulkan, 3 runtime wait), arg1 sequence */
   TGD3D_TRACE_RESOURCE_PHASE,     /* arg0 phase (0 DDI, 1 VkImage, 2 memory, 3 bind, 4 runtime bind), arg1 Resource address */
   TGD3D_TRACE_SHADER_CACHE,       /* arg0 0 miss, 1 binary hit, 2 queued write; arg1 binary bytes */
   TGD3D_TRACE_RED_PRIMARY,        /* diagnostic: arg0 phase << 32 | allocation; arg1 extent (0), wait target sequence (1) */
   TGD3D_TRACE_ERROR = 20,         /* tgd3d_trace_error */
   TGD3D_TRACE_MESSAGE = 21,       /* tgd3d_trace_message */
   /* arg0 operation << 32 | types/count, arg1 context identity or command bytes.
    * 1 create context, 2 destroy, 3 actual submit, 4 GPU wait, 5 GPU signal.
    * 6 runtime queue admission: low arg0 is the negotiated interface,
    * arg1 bits 0 and 1 report the public virtual-context and submit callbacks.
    * 7 CreateEventW failure, 8 WaitForSingleObject failure: arg1 raw Win32 error.
    * 9 CPU-wait DDI failure: result raw HRESULT, arg1 raw 32-bit HRESULT.
    * E_PENDING is entry; a successful return is admission, not GPU completion. */
   TGD3D_TRACE_RUNTIME_TRANSPORT = 22,
   TGD3D_TRACE_VIDEO = 23,         /* arg0 operation, arg1 real session or sync target/observed */
   TGD3D_TRACE_TIMING = 30,        /* tgd3d_trace_timing */
   TGD3D_TRACE_LEGACY9 = 31,       /* arg0 operation << 32 | selector, arg1 operation data.
                                    * 5 Present/Present1 flags. Success: bit 31 of selector marks Present1,
                                    * src allocation << 32 | dst allocation. Failure: unmodified flags,
                                    * SrcResources (UINT_MAX for Present) << 32 | FlipInterval.
                                    * 6 CreateResource2 flags, count << 32 | format; E_PENDING then result.
                                    * 7 surface rotation, width << 32 | height after basic argument checks.
                                    * 8 resource Flags2, mips << 32 | pool (request).
                                    * 9 SetDisplayMode subresource, opaque handle; E_PENDING then result.
                                    * 10 resource sample count, full 32-bit quality (request).
                                    * 11 Blt flags, src DXGI format << 16 | dst format (0 for unknown);
                                    * cross-format success or any failure.
                                    * 14 device creation flags, 1 calls are queued, 2 the runtime has the
                                    * callback for that, TGD3D_D3D9_WORKER << 8 (0 never, 1 allowed, 2 always).
                                    * 15 and 16 so far, after some hundred frames and at the end of the queue:
                                    * turns offered to the worker, KiB of calls << 32 | of those not made by it;
                                    * times it was woken, waits for its call << 32 | long ones. */
   TGD3D_TRACE_COPY_FLAGS = 32,    /* arg0 raw D3D11.1 copy/update flags; result from flag validation */
   TGD3D_TRACE_PIPELINE_LEVELS = 33, /* arg0 advertised DDI level mask, arg1 graphics UAV slots */
   TGD3D_TRACE_PRESENT1 = 34,       /* arg0 input Reserved, arg1 negotiated interface; E_PENDING entry, result return */
   TGD3D_TRACE_RESOURCE_FAIL = 35,  /* arg0 format << 32 | misc, arg1 samples << 48 | usage << 32 | mips << 16 | arraySize */
   TGD3D_TRACE_GRAPHICS_SHADER_SHORTCUT = 36, /* arg0 stage; S_OK imported, S_FALSE fell back, arg1 miss ns */
   TGD3D_TRACE_PACKED_STATE = 37, /* arg0 group, arg1 actual frontend calls (1 packed or 7 original) */
   TGD3D_TRACE_SHADER_PROGRAM = 38, /* arg0 op << 32 | stage, arg1 VkShaderEXT;
                                    * 1/2 SPIR-V/binary create, 3/4 reuse, 5 last ref, 6 retire */
   TGD3D_TRACE_SHADER_IMPORT = 39, /* preparation only: arg0 0 borrowed / 1 copied; arg1 binary bytes */
   TGD3D_TRACE_RESOURCE_SLICE_CACHE = 40, /* teardown: arg0 1 slabs allocated / 2 buffer renames / 3 peak slab bytes; arg1 value */
   TGD3D_TRACE_DESKTOP_MPO_CAPS = 41, /* arg0 KMT overlay caps, arg1 MaxPlanes << 32 | MaxRGBPlanes */
   TGD3D_TRACE_PRIMARY_LAYOUT = 42,  /* arg0 flags << 32 | mode rotation, arg1 requested width << 32 | height */
   TGD3D_TRACE_DESKTOP_MPO_DDI = 43, /* arg0 native adapter LUID, arg1 KMT MPO3DDI_SUPPORT */
   TGD3D_TRACE_MPO1 = 44, /* stage << 32 | DDI flags, interval << 32 | callback allocation.
                           * Invalid top-level arguments report only the plane count in arg1. */
   TGD3D_TRACE_COMPLETION_QUERY = 45, /* Error: raw VkResult, counter output, submitted value. */
   TGD3D_TRACE_PRESENT1_BATCH = 47, /* Includes pre-validation rejection: arg0 surface count << 32 | Reserved,
                                     * arg1 flags << 32 | destination-present. E_PENDING entry, HRESULT return. */
   TGD3D_TRACE_COMPLETION_DEVICE = 48, /* Error: raw VkResult, Device address, private timeline handle. */
   TGD3D_TRACE_RESIDENCY_ERROR = 49, /* Failure only: phase << 32 | count, Device address.
                                      * Phase 1 reports invalid priority in arg1; reclaim phases add 0x100. */
   TGD3D_TRACE_RESIDENCY_OWNER = 50, /* reason << 32 | index, Resource address. Reasons:
                                      * 1 null/foreign, 2 immutable, 3 buffer mapped, 4 texture mapped,
                                      * 5 shared/displayable, 6 no runtime owner, 7 offered state. */
   TGD3D_TRACE_RESIDENCY_FLAGS = 51, /* misc << 32 | usage, bind << 32 | state bits:
                                      * 1 owner, 2 offered, 4 buffer map, 8 texture map, 16 video write,
                                      * 32 primary, 64 displayable. Only for a validated Resource owner. */
   TGD3D_TRACE_RESIDENCY_RUNTIME = 52, /* rejected mask << 32 | index, RuntimeResource address.
                                       * 1 null, 2 dead, 4 unassociated, 8 no allocation, 16 device,
                                       * 32 paging queue, 64 offered state; 128 expects offered;
                                       * 256 primary, 512 displayable. */
   TGD3D_TRACE_SHADER_BACKEND_ERROR = 53, /* Raw VkResult; stage << 32 | binary-cache << 16 |
                                           * returned-handle << 8 | VkShaderCodeTypeEXT; Shader address. */
   TGD3D_TRACE_GM20B_BLITS = 67,  /* submit sequence, draws which scale, turn or convert an image, or make a level of
                                   * it, without NVK << 32 | what NVK has done of that; only if there was any */
   TGD3D_TRACE_GM20B_SUBMIT = 66, /* submit sequence, parts which tgd3d has submitted without NVK << 32 | what NVK did:
                                   * 1 = all of it, with vkQueueSubmit2(), 2 = something before it. In addition
                                   * 4 = in the context which also presents, without a fence between two of them,
                                   * 8 = behind a wait for memory which the paging queue was not done with */
   TGD3D_TRACE_GM20B_MEMORY = 65, /* submit sequence, memory allocated and mapped without NVK << 32 | what NVK has made of
                                   * that, and buffers of it; only if there was any */
   TGD3D_TRACE_GM20B_COPIES = 64, /* submit sequence, copies and fills without NVK << 32 | those which it recorded */
   TGD3D_TRACE_GM20B_COMMANDS = 63, /* submit sequence, words from memory of tgd3d's own << 32 | how often NVK has
                                     * recorded something in between or behind them: never if this is 0 */
   TGD3D_TRACE_GM20B_BATCH = 62,  /* submit sequence, those of the draws in event 61 which are one word each << 32 |
                                   * packets they are in */
   TGD3D_TRACE_GM20B_NATIVE = 61, /* submit sequence, draws << 32 | passes which were recorded without NVK;
                                   * TGD3D_TIMING_SUBMIT has all of them */
   TGD3D_TRACE_GM20B_STATE = 60,  /* submit sequence, compile flags << 32 | direct after state flush */
   TGD3D_TRACE_GM20B_USE = 59,    /* submit sequence, draws with UAM VS << 32 | draws with UAM PS */
   TGD3D_TRACE_GM20B_SHADER = 58, /* stage in arg0 low half; success: cache bit 32 and program bytes, miss: reason */
   TGD3D_TRACE_SHADER_SOURCE = 54, /* Version 3: tgd3d_trace_shader_source followed by byte_count bytes. */
   TGD3D_TRACE_SHADER_REJECT = 55, /* Final HRESULT; stage << 32 | token count; Shader address. */
   /* 56 and 57 are per-device records: each distinct one is written when first
    * seen, then at most once a second with its running total. Bit 31 of the
    * total marks the shared total of everything beyond 64 distinct records.
    * Nothing is counted while the event is disabled. */
   TGD3D_TRACE_LEGACY9_FAILURE = 56, /* D3D9 device DDI failure, HRESULT as returned (also WASSTILLDRAWING).
                                      * arg0 D3DDDI_DEVICEFUNCS slot << 48 | tgd3d_legacy9_draw.cpp line << 32 |
                                      * total; only refused draws have a line. arg1 request, otherwise zero:
                                      * SetRenderState state << 32 | value, SetTextureStageState stage << 48 |
                                      * state << 32 | value, SetTexture stage, Lock flags << 32 | subresource,
                                      * draws D3DPRIMITIVETYPE. */
   TGD3D_TRACE_LEGACY9_DRAW = 57, /* Accepted D3D9 draw. The result is the total, not an HRESULT. Hex digits
                                   * from the top, in D3D9 values unless noted. arg0: 1 primitive type;
                                   * 1 flags (1 indexed, 2 POSITIONT, 4 VS bound, 8 PS bound); 2 SRCBLEND
                                   * (0 blending off); 2 DESTBLEND; 1 COLORWRITEENABLE; 1 ALPHAFUNC (0 test
                                   * off); 2 ALPHAREF; 1 ZFUNC (0 test off); 1 flags (1 depth write,
                                   * 2 stencil, 4 scissor, 8 fog); 1 CULLMODE; 1 flags (1 RT0 is a texture,
                                   * 2 user clip planes, 4 stage 1 enabled); stage 0 ALPHAARG1, ALPHAARG2.
                                   * arg1, stage 0: 2 COLOROP; 2 ALPHAOP; 1 COLORARG1; 1 COLORARG2; then the
                                   * bound texture: 2 DXGI_FORMAT (0 none); 4 width; 4 height. */
};

enum tgd3d_mpo1_stage {
   TGD3D_MPO1_ARGUMENTS = 1,
   TGD3D_MPO1_DEVICE,
   TGD3D_MPO1_FLAGS,
   TGD3D_MPO1_PLANE,
   TGD3D_MPO1_PACING,
   TGD3D_MPO1_RENDER,
   TGD3D_MPO1_CALLBACK,
};

enum tgd3d_timing_kind {
   /* qpc: first command, submit enter, submit return.
    * value: draws, render passes, upload bytes, GPU copy bytes, readback bytes,
    * GM20B direct draws << 32 | fallbacks for non-empty direct DDI draws. */
   TGD3D_TIMING_SUBMIT = 1,
   /* qpc: enter, after submit and fence gate, after backpressure, after PresentCb.
    * value: DDI flags, interval, in-flight submissions, backpressure ns. */
   TGD3D_TIMING_PRESENT = 2,
   /* qpc: wait begin, wait end. value: reason, target sequence, raw VkResult. */
   TGD3D_TIMING_CPU_WAIT = 3,
   /* Same fields, end is zero and result is E_PENDING. */
   TGD3D_TIMING_CPU_WAIT_BEGIN = 4,
   /* One record per QueueSubmit2 call. qpc: residency preparation enter/return.
    * value: allocations which the recording uses and which had been evicted
    * (twice; the first was the length of the resource list while all of it was
    * scanned), Device identity, VkResult (signed low 32 bits), accumulated
    * make-resident ticks.
    * The outer interval includes any paging waits.
    * completed is unused. sequence is the attempted render timeline value. */
   TGD3D_TIMING_RESIDENCY_SCAN = 5,
   /* A Present of a D3D9 device whose calls a worker makes: the time before
    * the driver's own part of it. qpc: enter, worker stopped, runtime told,
    * all calls made. The second and the third are zero if the worker had
    * nothing to do. Values: bytes of calls left for this thread, then since
    * the last such event: bytes of all calls, those made by this thread,
    * high/low uint32 pairs offers/wakes and waits/sleeps, and at last whether
    * this Present had to wait for the worker (1), and slept (2). */
   TGD3D_TIMING_LEGACY9_QUEUE = 8,
   /* One Present interval. Values: submits, passes, draws, then high/low
    * uint32 pairs: slice allocations/reuses, chunk creates/barriers, VB/IB binds. */
   TGD3D_TIMING_FRAME = 6,
   /* D3D9 only. Same four QPC boundaries as DXGI. Zero for stages not
    * reached. Values: D3D9 flags, interval, backpressure ns, pacing ns,
    * Present1 boolean, runtime callback HRESULT (low 32 bits, E_PENDING
    * when skipped). Backpressure includes earlier flushes since the last
    * Present. Use qpc[2] - qpc[1] for this Present alone. */
   TGD3D_TIMING_LEGACY9_PRESENT = 7,
};

enum tgd3d_wait_reason {
   TGD3D_WAIT_BACKPRESSURE = 1,
   TGD3D_WAIT_READBACK = 2,
   TGD3D_WAIT_DESTROY = 3,
   TGD3D_WAIT_QUERY = 4,
   TGD3D_WAIT_SYNC_CONTROL = 5,
   TGD3D_WAIT_MODE_CHANGE = 6,
};

struct tgd3d_trace_data {
   int32_t result;
   uint32_t reserved;
   uint64_t arg0, arg1;
   WCHAR image[32];
   uint64_t process_start_time;
};

struct tgd3d_trace_timing {
   int32_t result;
   uint32_t kind;
   uint64_t sequence, completed;
   uint64_t qpc[4];
   uint64_t value[6];
   uint64_t qpc_frequency;
   WCHAR image[32];
   uint64_t process_start_time;
};

struct tgd3d_trace_message {
   WCHAR image[32];
   WCHAR message[256];
   uint64_t process_start_time;
};

struct tgd3d_trace_error {
   int32_t result;
   uint32_t line;
   WCHAR image[32];
   WCHAR file[64];
   uint64_t process_start_time;
};

struct tgd3d_trace_shader_source {
   int32_t result;
   uint32_t format, stage, flags; /* 1 DXBC, 2 SPIR-V, 3 opaque binary, 4 DDI tokens; flags: 1 truncated. */
   uint64_t shader, variant_key, total_bytes;
   uint32_t offset, byte_count;
   WCHAR image[32];
   uint64_t process_start_time;
};

#ifdef __cplusplus
#include <atomic>
namespace tgd3d {
/* Zero while no session listens to the provider, nonzero before it is registered,
 * which the first event does. ETW reports every change. Nearly all events end
 * with this test, several of them in every draw; the exact one follows it. */
extern std::atomic<uint32_t> trace_listening;
void trace_event(tgd3d_trace_event event, HRESULT result, uint64_t arg0, uint64_t arg1);
bool trace_event_enabled(tgd3d_trace_event event);
void trace_timing_event(tgd3d_timing_kind kind, HRESULT result, uint64_t sequence, uint64_t completed,
                        const uint64_t qpc[4], const uint64_t value[6]);

inline void trace(tgd3d_trace_event event, HRESULT result, uint64_t arg0, uint64_t arg1)
{
   if (__builtin_expect(trace_listening.load(std::memory_order_relaxed) != 0, 0))
      trace_event(event, result, arg0, arg1);
}
inline bool trace_enabled(tgd3d_trace_event event) /* For events whose arguments take work to collect. */
{
   return __builtin_expect(trace_listening.load(std::memory_order_relaxed) != 0, 0) && trace_event_enabled(event);
}
inline bool trace_timing_enabled() { return trace_enabled(TGD3D_TRACE_TIMING); }
inline void trace_timing(tgd3d_timing_kind kind, HRESULT result, uint64_t sequence, uint64_t completed,
                         const uint64_t qpc[4], const uint64_t value[6])
{
   if (__builtin_expect(trace_listening.load(std::memory_order_relaxed) != 0, 0))
      trace_timing_event(kind, result, sequence, completed, qpc, value);
}
void trace_message(const char *message);
void trace_shader_source(HRESULT result, uint32_t format, uint32_t stage, uint64_t shader,
                         uint64_t variant_key, const void *bytes, size_t size);
void trace_error(HRESULT result, const char *file, unsigned line);
uint64_t qpc_now();
uint64_t qpc_nanoseconds(uint64_t ticks);
}
#endif

#endif
