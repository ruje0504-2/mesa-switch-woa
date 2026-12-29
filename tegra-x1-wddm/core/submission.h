/* SPDX-License-Identifier: MIT */
#ifndef TEGRA_GPU_SUBMISSION_H
#define TEGRA_GPU_SUBMISSION_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TG_GPU_COMMAND_CAPTURE 0x4000u
#define TG_GPU_COMMAND_CAPTURE_BYTES (64u*1024u)
#define TG_GPU_COMMAND_QMD (TG_GPU_COMMAND_CAPTURE+TG_GPU_COMMAND_CAPTURE_BYTES)
#define TG_GPU_COMMAND_QMD_BYTES TG_GPU_COMMAND_CAPTURE_BYTES
#define TG_GPU_COMMAND_BYTES (TG_GPU_COMMAND_QMD+TG_GPU_COMMAND_QMD_BYTES)
#define TG_GPU_COMMAND_RING 0u
#define TG_GPU_COMMAND_PUSH 0x1000u
#define TG_GPU_COMMAND_USERD 0x2000u
#define TG_GPU_COMMAND_FENCE (TG_GPU_COMMAND_USERD+0x48u) /* USERD.Reference */
#define TG_GPU_COMMAND_RUNLIST 0x3000u
#define TG_GPU_COMMAND_PAGE 0x1000u /* ring, completion packet, USERD, runlist */
/* What is known about the contents of a Commands allocation from one
 * submission to the next, so that a submission need not clear again what it
 * finds clear. CPU writes there are uncached and happen while the GPU waits.
 *
 * Only the functions below write the ring, the completion packet, the runlist
 * and the capture region: the GPU has no mapping of the runlist and read-only
 * mappings of the others. It does write USERD, which each submission clears,
 * and the QMD mirror, which work of the running process can fill with anything.
 * A process may find there zeros, its own packets and what its own work wrote,
 * never what another process has left. As long as the process stays the same
 * nothing has to be cleared for that: the KMD itself writes the addresses of
 * QMDs into a packet, and only ones within the part refreshed for it.
 *
 * All zero means that nothing is known: the next submission writes everything.
 * The owner of the allocation keeps this record with it, zeroes it whenever
 * anything else has written there, and serializes it with the execution slot.
 */
struct tg_gpu_command_memory {
    uint64_t qmd_process;   /* only this one has used the QMD mirror since it was cleared; 0 = unknown */
    uint32_t capture_clear; /* so many bytes at the end of the capture region are zero */
    bool control_clear;     /* ring, completion packet and runlist: zero apart from the words in use */
};
/* Stage a prepared, immutable DWORD-aligned payload into a DWORD-aligned
 * Commands allocation. The payload must not overlap its TG_GPU_COMMAND_BYTES
 * region. Preserve all control bytes; leave the capture tail zero and refresh
 * the prefix of the writable QMD mirror if the packet has a QMD. The rest of
 * the mirror is cleared unless it is known to belong to this process already.
 * process is a number which never identifies another process later, or 0; with
 * 0 or without a record everything is cleared.
 * Invalid arguments leave the allocation untouched. The caller must own a
 * quiescent execution slot and supply the publication barriers; this helper
 * neither validates command methods nor submits any GPU work.
 */
bool tg_gpu_stage_submission_payload(void *commands, size_t command_bytes,
    const void *payload, size_t payload_bytes, bool has_qmd,
    struct tg_gpu_command_memory *memory, uint64_t process);
/* The same for a packet of the driver itself, which has no QMD and leaves the
 * mirror alone. */
bool tg_gpu_stage_driver_packet(void *commands, size_t command_bytes,
    const void *packet, size_t packet_bytes, struct tg_gpu_command_memory *memory);
/* Driver-owned ring/USERD privileged pages, a read-only fetchable packet,
 * and a physical runlist. WFI + SET_REFERENCE updates USERD through the host
 * channel rather than a virtual semaphore store to its privileged PTE.
 * The application's packet stays USER; only the generated completion packet
 * is KERNEL. Caller owns all backing and must quiesce the hardware slot before
 * preparing it. QMDs use a separate writable data mirror: DFALCON writes
 * them during dispatch, while the captured command stream stays read-only.
 * RAMIN PDB words are preserved, not exposed in the mapped pages.
 */
bool tg_gpu_prepare_submission(void *commands, size_t bytes, uint64_t physical,
    uint64_t internal_va, void *instance, size_t instance_bytes,
    uint64_t instance_physical, uint64_t application_va, uint32_t application_bytes,
    uint32_t fence_value);
/* Optional indirect GPFIFO segment (SYNC_WAIT, USER) and continuation suffix
 * (PROCEED, USER) inside application_va..application_va+application_bytes.
 * Writes the total GPFIFO entry count (2..4) to *gp_put_out when non-NULL.
 * With notify the completion packet also raises the channel interrupt, after
 * SET_REFERENCE. That only tells a waiting CPU when to look: the reference in
 * USERD remains the one proof of completion.
 * With a record of the memory only USERD and the words in use are written.
 */
bool tg_gpu_prepare_indirect_submission(void *commands, size_t bytes, uint64_t physical,
    uint64_t internal_va, void *instance, size_t instance_bytes,
    uint64_t instance_physical, uint64_t application_va, uint32_t application_bytes,
    uint64_t indirect_va, uint32_t indirect_bytes, uint32_t suffix_offset,
    uint32_t fence_value, bool notify, uint32_t *gp_put_out,
    struct tg_gpu_command_memory *memory);
#endif
