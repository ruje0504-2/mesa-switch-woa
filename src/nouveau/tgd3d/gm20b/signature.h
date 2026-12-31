/* SPDX-License-Identifier: MIT */
#pragma once

#include "../tgd3d.h"
#include "tgd3d_gm20b_shader.h"

namespace tgd3d {

/* Vertex fetch already supplies untyped dwords on GM20B. DXBC decides
 * how each instruction consumes those bits. Honour every type provided
 * by the DDI. Older signatures omit it, so allow an integer fetch for
 * their ordinary user attributes as well. */
inline bool gm_vertex_key(const Shader &s, uint64_t key)
{
   if (s.stage != STAGE_VS || (key >> 32)) return false;
   uint32_t remaining = uint32_t(key);
   for (const auto &e : s.inputs) {
      if (e.SystemValue != D3D10_SB_NAME_UNDEFINED) continue;
      if (e.Register >= 16) return false;
      const unsigned shift = 2 * e.Register;
      const unsigned kind = (key >> shift) & 3;
      if (kind == 3) return false; // D3D9 missing w
      const auto expected = kind == 1 ? D3D10_SB_REGISTER_COMPONENT_UINT32 :
                            kind == 2 ? D3D10_SB_REGISTER_COMPONENT_SINT32 :
                                        D3D10_SB_REGISTER_COMPONENT_FLOAT32;
      if (e.RegisterComponentType && e.RegisterComponentType != expected) return false;
      remaining &= ~(3u << shift);
   }
   return !remaining;
}

/* The bytecode describes registers. The runtime signature describes their
 * use at the DDI boundary, including system names. */
inline bool gm_signature(const Shader &s, const tgd3d_gm20b_program &p, uint64_t key = 0)
{
   if (s.stage == STAGE_VS ? !gm_vertex_key(s, key) : key != 0) return false;
   if (s.stage == STAGE_VS) {
      for (uint16_t count : p.cb_vectors)
         if (count && (!s.dev || s.dev->directSrvs != 32 || !s.dev->vk.Binding.set_handles))
            return false;
   }
   const bool vs = s.stage == STAGE_VS;
   if ((!vs && s.stage != STAGE_PS) || p.vertex != unsigned(vs) || p.position > 16 || p.vertex_id > 16 ||
       (vs && (!p.position || p.images || p.samplers)) ||
       (!vs && (p.vertex_id || p.outputs != 1)) ||
       (p.inputs | p.outputs) >= (1u << 16))
      return false;
   if (p.images || p.samplers) {
      /* D3D9 and partial binding tables may have different strides.
       * Check both ends of each range before accepting a sampled program. */
      const Device *dev = s.dev;
      constexpr uint32_t base = TGD3D_GM20B_PS_HANDLE;
      static_assert(D3D_SAMPLER_SLOTS == TGD3D_GM20B_SAMPLERS);
      if (!p.images || !p.samplers || dev->directSrvs < 16 ||
          direct_srv_binding(dev, STAGE_PS, 0) != base + 16 ||
          direct_srv_binding(dev, STAGE_PS, 15) != base + 31 ||
          direct_sampler_binding(dev, STAGE_PS, 0) != base + 15 ||
          direct_sampler_binding(dev, STAGE_PS, 15) != base)
         return false;
   }
   for (unsigned side = 0; side < 2; ++side) {
      const auto &entries = side ? s.outputs : s.inputs;
      const uint8_t *masks = side ? p.output_mask : p.input_mask;
      const bool ps_input = !vs && !side;
      bool extra_position = false;
      uint8_t seen[16] = {};
      for (const auto &e : entries) {
         if (e.Register >= 16 || !e.Mask || (e.Mask & ~15u) || (seen[e.Register] & e.Mask))
            return false;
         const bool vertex_id = !side && p.vertex_id == e.Register + 1;
         bool position = (bool(side) == vs) && p.position == e.Register + 1;
         /* The linker can retain the full VS/PS interface even when DXBC
          * drops dcl_input_ps for an entire varying. Only float user
          * inputs and a single unused float4 position may be extra.
          * Never synthesize an input or move a live interpolator. */
         if (ps_input && !masks[e.Register] && e.SystemValue == D3D10_SB_NAME_POSITION) {
            if (p.position || extra_position || e.Mask != 15)
               return false;
            position = extra_position = true;
         }
         if (e.SystemValue != (vertex_id ? D3D10_SB_NAME_VERTEX_ID :
                              position ? D3D10_SB_NAME_POSITION : D3D10_SB_NAME_UNDEFINED))
            return false;
         if ((!vs || side || vertex_id) && e.RegisterComponentType && e.RegisterComponentType !=
             (vertex_id ? D3D10_SB_REGISTER_COMPONENT_UINT32 : D3D10_SB_REGISTER_COMPONENT_FLOAT32))
            return false;
         seen[e.Register] |= e.Mask;
      }
      for (unsigned r = 0; r < 16; ++r) {
         const unsigned expected = !side && p.vertex_id == r + 1 ? 1 : masks[r];
         /* DDI supplies signature components, whereas DXBC dcl_input
          * can omit lanes not read by the instructions. For instance a
          * float4 SV_Position often only consumes xy. Require the full
          * read set within that same semantic and register. For a
          * completely unused register check both compiler declarations
          * and masks before ignoring an extra DDI input. */
         if (ps_input) {
            if (bool(p.inputs & (1u << r)) != bool(expected) ||
                (p.position == r + 1 && !expected) ||
                (seen[r] & expected) != expected)
               return false;
         } else if (seen[r] != expected) {
            return false;
         }
      }
   }
   return true;
}

} // namespace tgd3d
