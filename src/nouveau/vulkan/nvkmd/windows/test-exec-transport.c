/* SPDX-License-Identifier: MIT */
#include "exec_transport.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define INCR(subc, method, count) \
   (0x20000000u | ((subc) << 13) | ((count) << 16) | ((method) >> 2))
#define ONEINCR(subc, method, count) \
   (0xa0000000u | ((subc) << 13) | ((count) << 16) | ((method) >> 2))

int
main(void)
{
   /* 1. Linear slice. */
   const struct tg_win_exec_slice linear = {
      .addr = 0x100000, .size_B = 64, .incomplete = false, .no_prefetch = false,
   };
   struct tg_win_exec_packet pkt = tg_win_exec_plan_step(&linear, 0, 1, NULL);
   assert(pkt.status == TG_WIN_EXEC_LINEAR);
   assert(pkt.consumed == 1 && pkt.command_bytes == 64);

   /* 2. DrawIndirect 2-slice pairing. */
   const uint32_t draw_prefix[] = {
      INCR(0, NVB06F_WFI, 1), NVB06F_WFI_SCOPE_ALL,
      ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_DRAW_INDIRECT), 12),
      2, 1, /* 2 draws * (4 + 1) = 10 indirect words = 40 bytes */
   };
   const struct tg_win_exec_slice draw_slices[2] = {
      { .addr = 0x100000, .size_B = sizeof(draw_prefix), .incomplete = true },
      { .addr = 0x200000, .size_B = 40, .no_prefetch = true },
   };
   pkt = tg_win_exec_plan_step(draw_slices, 0, 2, draw_prefix);
   assert(pkt.status == TG_WIN_EXEC_INDIRECT);
   assert(pkt.consumed == 2 && pkt.mme_slot == NVK_MME_DRAW_INDIRECT);
   assert(pkt.command_bytes == sizeof(draw_prefix));
   assert(pkt.indirect.address == 0x200000 && pkt.indirect.bytes == 40 &&
          pkt.indirect.suffix_offset == 0);

   /* 3. DrawIndexedIndirect 2-slice pairing. */
   const uint32_t idx_prefix[] = {
      INCR(0, NVB06F_WFI, 1), NVB06F_WFI_SCOPE_ALL,
      ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_DRAW_INDEXED_INDIRECT), 7),
      1, 0,
   };
   const struct tg_win_exec_slice idx_slices[2] = {
      { .addr = 0x100000, .size_B = sizeof(idx_prefix), .incomplete = true },
      { .addr = 0x200100, .size_B = 20, .no_prefetch = true },
   };
   pkt = tg_win_exec_plan_step(idx_slices, 0, 2, idx_prefix);
   assert(pkt.status == TG_WIN_EXEC_INDIRECT &&
          pkt.mme_slot == NVK_MME_DRAW_INDEXED_INDIRECT && pkt.consumed == 2);

   /* 4. XfbDrawIndirect and XfbCounterLoad 2-slice pairing. */
   const uint32_t xfb_draw_prefix[] = {
      ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_XFB_DRAW_INDIRECT), 3), 4, 16,
   };
   const struct tg_win_exec_slice xfb_slices[2] = {
      { .addr = 0x100000, .size_B = sizeof(xfb_draw_prefix), .incomplete = true },
      { .addr = 0x200200, .size_B = 4, .no_prefetch = true },
   };
   pkt = tg_win_exec_plan_step(xfb_slices, 0, 2, xfb_draw_prefix);
   assert(pkt.status == TG_WIN_EXEC_INDIRECT &&
          pkt.mme_slot == NVK_MME_XFB_DRAW_INDIRECT && pkt.consumed == 2);

   const uint32_t xfb_load_prefix[] = {
      ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_XFB_COUNTER_LOAD), 2), 0,
   };
   const struct tg_win_exec_slice xfb_load_slices[2] = {
      { .addr = 0x100000, .size_B = sizeof(xfb_load_prefix), .incomplete = true },
      { .addr = 0x200200, .size_B = 4, .no_prefetch = true },
   };
   pkt = tg_win_exec_plan_step(xfb_load_slices, 0, 2, xfb_load_prefix);
   assert(pkt.status == TG_WIN_EXEC_INDIRECT &&
          pkt.mme_slot == NVK_MME_XFB_COUNTER_LOAD && pkt.consumed == 2);

   /* 5. DispatchIndirect 3-slice pairing. */
   const uint32_t disp_prefix[] = {
      INCR(0, NVB06F_WFI, 1), NVB06F_WFI_SCOPE_ALL,
      ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_DISPATCH_INDIRECT), 8),
   };
   const struct tg_win_exec_slice disp_slices[3] = {
      { .addr = 0x100000, .size_B = sizeof(disp_prefix), .incomplete = true },
      { .addr = 0x200300, .size_B = 12, .no_prefetch = true },
      { .addr = 0x10000c, .size_B = 296 },
   };
   pkt = tg_win_exec_plan_step(disp_slices, 0, 3, disp_prefix);
   assert(pkt.status == TG_WIN_EXEC_INDIRECT &&
          pkt.mme_slot == NVK_MME_DISPATCH_INDIRECT);
   assert(pkt.consumed == 3);
   assert(pkt.command_bytes == sizeof(disp_prefix) + 296);
   assert(pkt.indirect.address == 0x200300 && pkt.indirect.bytes == 12 &&
          pkt.indirect.suffix_offset == sizeof(disp_prefix));

   /* 6. Reject malformed / unsupported sequences with specific diagnostics. */
   pkt = tg_win_exec_plan_step(disp_slices, 0, 2, disp_prefix);
   assert(pkt.status == TG_WIN_EXEC_MISSING_CONTINUATION);

   pkt = tg_win_exec_plan_step(draw_slices, 0, 1, draw_prefix);
   assert(pkt.status == TG_WIN_EXEC_MISSING_INDIRECT_SEGMENT);

   const struct tg_win_exec_slice orphan = {
      .addr = 0x300000, .size_B = 16, .no_prefetch = true,
   };
   pkt = tg_win_exec_plan_step(&orphan, 0, 1, NULL);
   assert(pkt.status == TG_WIN_EXEC_ORPHAN_NO_PREFETCH);

   const struct tg_win_exec_slice oversized = {
      .addr = 0x300000, .size_B = TG_GPU_SUBMIT_MAX_BYTES + 4,
   };
   pkt = tg_win_exec_plan_step(&oversized, 0, 1, NULL);
   assert(pkt.status == TG_WIN_EXEC_OVERSIZED);

   const uint32_t unsupported_prefix[] = {
      ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_DRAW), 5), 1,
   };
   const struct tg_win_exec_slice unsupported_slices[2] = {
      { .addr = 0x100000, .size_B = sizeof(unsupported_prefix), .incomplete = true },
      { .addr = 0x200000, .size_B = 16, .no_prefetch = true },
   };
   pkt = tg_win_exec_plan_step(unsupported_slices, 0, 2, unsupported_prefix);
   assert(pkt.status == TG_WIN_EXEC_UNSUPPORTED_INDIRECT_MACRO);

   assert(strlen(tg_win_exec_status_str(pkt.status)) > 0);

   const uint32_t malformed_prefix[] = {
      0xffffffffu, NVB06F_WFI_SCOPE_ALL,
      ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_DISPATCH_INDIRECT), 8),
   };
   pkt = tg_win_exec_plan_step(disp_slices, 0, 3, malformed_prefix);
   assert(pkt.status == TG_WIN_EXEC_MALFORMED_PREFIX);

   struct tg_win_exec_slice bad_suffix[3];
   memcpy(bad_suffix, disp_slices, sizeof(bad_suffix));
   bad_suffix[2].incomplete = true;
   pkt = tg_win_exec_plan_step(bad_suffix, 0, 3, disp_prefix);
   assert(pkt.status == TG_WIN_EXEC_MISSING_CONTINUATION);
   memcpy(bad_suffix, disp_slices, sizeof(bad_suffix));
   bad_suffix[2].size_B = UINT64_MAX - 3;
   pkt = tg_win_exec_plan_step(bad_suffix, 0, 3, disp_prefix);
   assert(pkt.status == TG_WIN_EXEC_OVERSIZED);

   /* 7. What comes after a draw and its parameters does not matter to it. */
   const struct tg_win_exec_slice later[] = {
      { .addr = 0x300000, .size_B = 8 },
      { .addr = 0x300000, .size_B = UINT64_MAX - 3 },
      { .addr = 0x300000, .size_B = 4, .no_prefetch = true },
      { .addr = 0x300000, .size_B = 4, .incomplete = true },
      { .addr = 0, .size_B = 0 },
   };
   for (unsigned i = 0; i < sizeof(later) / sizeof(later[0]); i++) {
      const struct tg_win_exec_slice slices[3] = { draw_slices[0], draw_slices[1], later[i] };
      pkt = tg_win_exec_plan_step(slices, 0, 3, draw_prefix);
      assert(pkt.status == TG_WIN_EXEC_INDIRECT && pkt.consumed == 2);
      assert(pkt.command_bytes == sizeof(draw_prefix) && !pkt.indirect.suffix_offset);
   }

   /* 8. Exactly 64 KiB of commands, one word more, and bounds of the slices. */
   static uint32_t large[TG_GPU_SUBMIT_MAX_BYTES / 4];
   memcpy(large + TG_GPU_SUBMIT_MAX_BYTES / 4 - 3, idx_prefix + 2, 3 * 4);
   const struct tg_win_exec_slice large_draw[2] = {
      { .addr = 0x100000, .size_B = TG_GPU_SUBMIT_MAX_BYTES, .incomplete = true },
      { .addr = 0x200000, .size_B = 20, .no_prefetch = true },
   };
   pkt = tg_win_exec_plan_step(large_draw, 0, 2, large);
   assert(pkt.status == TG_WIN_EXEC_INDIRECT && pkt.command_bytes == TG_GPU_SUBMIT_MAX_BYTES);

   struct tg_win_exec_slice large_disp[3] = {
      { .addr = 0x100000, .size_B = 4, .incomplete = true },
      { .addr = 0x200000, .size_B = 12, .no_prefetch = true },
      { .addr = 0x300000, .size_B = TG_GPU_SUBMIT_MAX_BYTES - 4 },
   };
   pkt = tg_win_exec_plan_step(large_disp, 0, 3, disp_prefix + 2);
   assert(pkt.status == TG_WIN_EXEC_INDIRECT && pkt.command_bytes == TG_GPU_SUBMIT_MAX_BYTES &&
          pkt.indirect.suffix_offset == 4);
   large_disp[2].size_B += 4;
   pkt = tg_win_exec_plan_step(large_disp, 0, 3, disp_prefix + 2);
   assert(pkt.status == TG_WIN_EXEC_OVERSIZED);

   for (unsigned bad = 0; bad < 8; bad++) {
      struct tg_win_exec_slice invalid[3];
      memcpy(invalid, disp_slices, sizeof(invalid));
      if (bad == 0) invalid[0].size_B = TG_GPU_SUBMIT_MAX_BYTES + 4;
      if (bad == 1) invalid[0].addr = 0;
      if (bad == 2) invalid[0].addr++;
      if (bad == 3) invalid[1].size_B = UINT64_MAX - 3;
      if (bad == 4) invalid[1].no_prefetch = false;
      if (bad == 5) invalid[0].no_prefetch = true;
      if (bad == 6) invalid[1].incomplete = true;
      if (bad == 7) invalid[1].addr = 0;
      /* All of this is found without a look at the words. */
      pkt = tg_win_exec_plan_step(invalid, 0, 3, NULL);
      assert(pkt.status == (bad == 0 || bad == 3 ? TG_WIN_EXEC_OVERSIZED :
                            bad == 1 || bad == 2 ? TG_WIN_EXEC_INVALID_SLICE :
                            bad == 5 ? TG_WIN_EXEC_ORPHAN_NO_PREFETCH :
                            TG_WIN_EXEC_MISSING_INDIRECT_SEGMENT));
      assert(!pkt.consumed && !pkt.command_bytes);
   }
   assert(tg_win_exec_plan_step(NULL, 0, 0, NULL).status == TG_WIN_EXEC_INVALID_SLICE);
   assert(tg_win_exec_plan_step(disp_slices, 3, 3, disp_prefix).status == TG_WIN_EXEC_INVALID_SLICE);
   assert(tg_win_exec_plan_step(disp_slices, 0, 3, NULL).status == TG_WIN_EXEC_INVALID_SLICE);

   puts("NVK Windows indirect exec transport tests passed");
   return 0;
}
