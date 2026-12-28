/* SPDX-License-Identifier: MIT
 *
 * Binding of constant buffers to the shaders of the 3D class.  Comes after
 * nv_push_cl9097.h, which nobody can include twice.
 */
#ifndef NVK_CMD_CBUF_H
#define NVK_CMD_CBUF_H 1

#include "nvk_cmd_buffer.h"
#include "nvk_mme.h"

/* Most dwords nvk_push_bind_cbuf() and nvk_push_select_cb0() take together */
#define NVK_BIND_CBUF_DW 7

/* Everybody relies on LOAD_CONSTANT_BUFFER writing to the root table. */
static inline void
nvk_push_select_cb0(struct nv_push *p)
{
   P_1INC(p, NV9097, CALL_MME_MACRO(NVK_MME_SELECT_CB0));
   P_INLINE_DATA(p, 0);
}

/** Binds a constant buffer to a slot unless the hardware has it there already
 *
 * Returns whether another buffer than cb0 is selected now.
 */
static ALWAYS_INLINE bool
nvk_push_bind_cbuf(struct nv_push *p, uint32_t g, struct nvk_cbuf_group *group,
                   uint32_t c, struct nvk_buffer_address ba)
{
   const uint64_t addr = ba.base_addr;
   const uint64_t size_tag = (uint64_t)ba.size + 1;

   if (group->bound[c].addr == addr && group->bound[c].size_tag == size_tag)
      return false;

   group->bound[c].addr = addr;
   group->bound[c].size_tag = size_tag;

   const uint32_t size = MIN2(ba.size, NVK_MAX_CBUF_SIZE);
   if (unlikely(size == 0)) {
      P_IMMD_WORD(p, NV9097, BIND_GROUP_CONSTANT_BUFFER(g), {
         .valid = false,
         .shader_slot = c,
      });
      return false;
   }

   P_MTHD(p, NV9097, SET_CONSTANT_BUFFER_SELECTOR_A);
   P_NV9097_SET_CONSTANT_BUFFER_SELECTOR_A(p, size);
   P_NV9097_SET_CONSTANT_BUFFER_SELECTOR_B(p, addr >> 32);
   P_NV9097_SET_CONSTANT_BUFFER_SELECTOR_C(p, addr);
   P_IMMD_WORD(p, NV9097, BIND_GROUP_CONSTANT_BUFFER(g), {
      .valid = true,
      .shader_slot = c,
   });
   return true;
}

#endif /* NVK_CMD_CBUF_H */
