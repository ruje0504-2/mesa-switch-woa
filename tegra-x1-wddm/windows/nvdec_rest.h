/* SPDX-License-Identifier: MIT
 *
 * How the thread which submitted a picture passes the time until the decoder
 * has finished it. The decoder runs with a low clock and takes milliseconds,
 * and nothing tells this driver about its end: somebody has to look at the
 * syncpoint. The thread sleeps while the end cannot be near, judging from the
 * pictures before, and only looks every few microseconds when it can.
 * See docs/DECODER_REST.md.
 */
#ifndef TEGRA_GPU_NVDEC_REST_H
#define TEGRA_GPU_NVDEC_REST_H
#include <ntddk.h>

#define TG_NVDEC_REST_PICTURES 16u

/* Belongs to the thread which decodes; one picture at a time. Times are in
 * microseconds, counted from TgNvdecRestBegin(). */
typedef struct _TG_NVDEC_REST {
    PEX_TIMER Timer; /* NULL: never sleep */
    KEVENT Due;
    LONGLONG Frequency,Begun; /* of the performance counter */
    ULONG Lasted[TG_NVDEC_REST_PICTURES]; /* the last pictures; zero: not known */
    ULONG Next;
    ULONG From,To; /* the end of this picture is likely in between */
    ULONG Unfinished; /* the last look which did not find the end */
    BOOLEAN Overslept; /* the last pause was much longer than it should have been */
    ULONG Late; /* so many rests in a row were */
    ULONG Awake; /* so many pictures without any, because of that */
} TG_NVDEC_REST;

_IRQL_requires_(PASSIVE_LEVEL)
void TgNvdecRestInitialize(TG_NVDEC_REST *Rest,BOOLEAN Allowed);
/* Nothing of the timer touches the memory any more. Also after a failure or
 * for a second time, but not without TgNvdecRestInitialize(). */
_IRQL_requires_(PASSIVE_LEVEL)
void TgNvdecRestDelete(TG_NVDEC_REST *Rest);
/* What was learned about the length of pictures does not hold any more. */
void TgNvdecRestForget(TG_NVDEC_REST *Rest);

/* Before the decoder starts, between two looks at the syncpoint, and after
 * the last one. A pause limits both the timer and its fallback wait to
 * RemainingUs. The caller counts late wakes and rechecks the syncpoint. */
_IRQL_requires_(PASSIVE_LEVEL)
void TgNvdecRestBegin(TG_NVDEC_REST *Rest);
_IRQL_requires_(PASSIVE_LEVEL)
ULONG TgNvdecRestPause(TG_NVDEC_REST *Rest,ULONG RemainingUs);
_IRQL_requires_(PASSIVE_LEVEL)
void TgNvdecRestEnd(TG_NVDEC_REST *Rest,BOOLEAN Completed);
#endif
