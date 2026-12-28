/* SPDX-License-Identifier: MIT
 * D3D9 framebuffer blend state. This translation owns no device or resources.
 * Keep the D3D9 values (including inactive separate-alpha state) until emission.
 */
#pragma once

#include <cstdint>
#include <d3d9types.h>
#include <vulkan/vulkan_core.h>

namespace tgd3d::legacy9 {

enum class BlendUpdate { Unhandled, Invalid, Unsupported, Unchanged, Changed };

struct BlendParameters {
   // The render states which update() handles.
   static constexpr uint8_t states[]{
      D3DRS_ALPHABLENDENABLE, D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1,
      D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3, D3DRS_BLENDFACTOR, D3DRS_SRCBLEND, D3DRS_DESTBLEND,
      D3DRS_SRCBLENDALPHA, D3DRS_DESTBLENDALPHA, D3DRS_BLENDOP, D3DRS_BLENDOPALPHA};
   uint32_t enabled = 0, separateAlpha = 0;
   uint32_t source = D3DBLEND_ONE, destination = D3DBLEND_ZERO;
   uint32_t sourceAlpha = D3DBLEND_ONE, destinationAlpha = D3DBLEND_ZERO;
   uint32_t operation = D3DBLENDOP_ADD, operationAlpha = D3DBLENDOP_ADD;
   uint32_t writeMask[4]{0xf, 0xf, 0xf, 0xf}, constant = 0xffffffff;

   BlendUpdate update(uint32_t state, uint32_t value)
   {
      uint32_t *field;
      switch (state) {
      case D3DRS_ALPHABLENDENABLE: field = &enabled; value = value != 0; break;
      case D3DRS_SEPARATEALPHABLENDENABLE: field = &separateAlpha; value = value != 0; break;
      case D3DRS_COLORWRITEENABLE: case D3DRS_COLORWRITEENABLE1:
      case D3DRS_COLORWRITEENABLE2: case D3DRS_COLORWRITEENABLE3:
         if (value & ~0xfu) return BlendUpdate::Invalid;
         field = &writeMask[state == D3DRS_COLORWRITEENABLE ? 0 : 1 + state - D3DRS_COLORWRITEENABLE1];
         break;
      case D3DRS_BLENDFACTOR: field = &constant; break;
      case D3DRS_SRCBLEND: case D3DRS_DESTBLEND:
      case D3DRS_SRCBLENDALPHA: case D3DRS_DESTBLENDALPHA:
         // Dual-source D3D9Ex factors require a programmable PS with oC1.
         // They are deliberately not advertised by this fixed-function path.
         if (value == D3DBLEND_SRCCOLOR2 || value == D3DBLEND_INVSRCCOLOR2)
            return BlendUpdate::Unsupported;
         if (value < D3DBLEND_ZERO || value > D3DBLEND_INVBLENDFACTOR ||
             ((value == D3DBLEND_BOTHSRCALPHA || value == D3DBLEND_BOTHINVSRCALPHA) &&
              state != D3DRS_SRCBLEND))
            return BlendUpdate::Invalid;
         field = state == D3DRS_SRCBLEND ? &source : state == D3DRS_DESTBLEND ? &destination :
                 state == D3DRS_SRCBLENDALPHA ? &sourceAlpha : &destinationAlpha;
         break;
      case D3DRS_BLENDOP: case D3DRS_BLENDOPALPHA:
         if (value < D3DBLENDOP_ADD || value > D3DBLENDOP_MAX) return BlendUpdate::Invalid;
         field = state == D3DRS_BLENDOP ? &operation : &operationAlpha;
         break;
      default: return BlendUpdate::Unhandled;
      }
      if (*field == value) return BlendUpdate::Unchanged;
      *field = value;
      return BlendUpdate::Changed;
   }

   VkColorBlendEquationEXT equation(bool opaqueDestination = false) const
   {
      uint32_t src = source, dst = destination;
      // These legacy source modes override the destination equation without
      // overwriting the stored DESTBLEND (which is needed on the next change).
      if (src == D3DBLEND_BOTHSRCALPHA) {
         src = D3DBLEND_SRCALPHA;
         dst = D3DBLEND_INVSRCALPHA;
      } else if (src == D3DBLEND_BOTHINVSRCALPHA) {
         src = D3DBLEND_INVSRCALPHA;
         dst = D3DBLEND_SRCALPHA;
      }
      const VkColorBlendEquationEXT eq = {factor(src, false), factor(dst, false), op(operation),
         factor(separateAlpha ? sourceAlpha : src, true),
         factor(separateAlpha ? destinationAlpha : dst, true),
         op(separateAlpha ? operationAlpha : operation)};
      return opaqueDestination ? opaque(eq) : eq;
   }

   static VkColorBlendEquationEXT opaque(VkColorBlendEquationEXT eq)
   {
      // X8 is backed by a Vulkan A8 image. Its unused storage byte can be
      // arbitrary after Lock/Copy/shared imports; masking alpha writes is
      // not enough to make destination-alpha factors observe one.
      eq.srcColorBlendFactor = opaque_factor(eq.srcColorBlendFactor);
      eq.dstColorBlendFactor = opaque_factor(eq.dstColorBlendFactor);
      eq.srcAlphaBlendFactor = opaque_factor(eq.srcAlphaBlendFactor);
      eq.dstAlphaBlendFactor = opaque_factor(eq.dstAlphaBlendFactor);
      return eq;
   }

   bool uses_constant() const { return uses_constant(equation()); }
   // The same for the result of equation(), which may be that of opaque().
   bool uses_constant(const VkColorBlendEquationEXT &eq) const
   {
      return enabled && (is_constant(eq.srcColorBlendFactor) || is_constant(eq.dstColorBlendFactor) ||
                         is_constant(eq.srcAlphaBlendFactor) || is_constant(eq.dstAlphaBlendFactor));
   }

   void constants(float out[4]) const
   {
      // D3DCOLOR is packed ARGB, whereas vkCmdSetBlendConstants takes RGBA.
      out[0] = float((constant >> 16) & 0xff) / 255.0f;
      out[1] = float((constant >> 8) & 0xff) / 255.0f;
      out[2] = float(constant & 0xff) / 255.0f;
      out[3] = float(constant >> 24) / 255.0f;
   }

private:
   static VkBlendFactor opaque_factor(VkBlendFactor f)
   {
      switch (f) {
      case VK_BLEND_FACTOR_DST_ALPHA: return VK_BLEND_FACTOR_ONE;
      case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
      case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE: return VK_BLEND_FACTOR_ZERO;
      default: return f;
      }
   }

   static bool is_constant(VkBlendFactor f)
   {
      return f == VK_BLEND_FACTOR_CONSTANT_COLOR || f == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR ||
             f == VK_BLEND_FACTOR_CONSTANT_ALPHA || f == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
   }

   // What an alpha equation makes of a color factor is its alpha.
   struct Factor { uint8_t color, alpha; };
   static constexpr Factor factors[]{
      {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE}, // Unreachable for state accepted by update().
      {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ZERO},
      {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE},
      {VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA},
      {VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA},
      {VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_SRC_ALPHA},
      {VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA},
      {VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_DST_ALPHA},
      {VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA},
      {VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_DST_ALPHA},
      {VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA},
      {VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_ONE},
      {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE}, // For D3DBLEND_BOTH(INV)SRCALPHA see equation().
      {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE},
      {VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_CONSTANT_ALPHA},
      {VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA},
   };
   static_assert(D3DBLEND_ZERO == 1 && D3DBLEND_SRCALPHASAT == 11 && D3DBLEND_BOTHINVSRCALPHA == 13 &&
                 D3DBLEND_INVBLENDFACTOR == 15 && sizeof(factors) / sizeof(factors[0]) == 16);

   static VkBlendFactor factor(uint32_t value, bool alpha)
   {
      const Factor &known = factors[value & 15];
      return VkBlendFactor(alpha ? known.alpha : known.color);
   }

   static VkBlendOp op(uint32_t value)
   {
      switch (value) {
      case D3DBLENDOP_SUBTRACT: return VK_BLEND_OP_SUBTRACT;
      case D3DBLENDOP_REVSUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
      case D3DBLENDOP_MIN: return VK_BLEND_OP_MIN;
      case D3DBLENDOP_MAX: return VK_BLEND_OP_MAX;
      default: return VK_BLEND_OP_ADD;
      }
   }
};

} // namespace tgd3d::legacy9
