/* SPDX-License-Identifier: MIT */
#pragma once
#include "tgd3d_legacy9_shader.h"
#include <algorithm>
#include <cstring>
#include <utility>

namespace tgd3d::legacy9 {

enum class ConstantUpdate { Invalid, Unchanged, Changed };

// D3D9 registers are separate namespaces, retained across shader changes. Store
// exact float/int bits; bools have scalar U32 storage and canonical truth values.
class ShaderConstants {
public:
   static constexpr uint32_t register_limit(ShaderStage stage, ShaderBuffer bank) {
      return uint32_t(stage) >= 2 || uint32_t(bank) > 2 ? 0 :
         bank == ShaderBuffer::Float ? (stage == ShaderStage::Vertex ? 256 : 224) : 16;
   }
   ConstantUpdate update(ShaderStage stage, ShaderBuffer bank, uint32_t first, uint32_t count, const void *data) {
      const uint32_t s = uint32_t(stage), b = uint32_t(bank);
      if (s >= 2 || b > uint32_t(ShaderBuffer::Bool)) return ConstantUpdate::Invalid;
      const uint32_t limit = register_limit(stage, bank);
      if (first > limit || count > limit - first || (count && !data)) return ConstantUpdate::Invalid;
      if (!count) return ConstantUpdate::Unchanged;
      const uint32_t components = b == uint32_t(ShaderBuffer::Bool) ? 1 : 4;
      uint32_t normalized[16];
      if (b == uint32_t(ShaderBuffer::Bool)) {
         const auto *bytes = static_cast<const uint8_t *>(data);
         for (uint32_t i = 0; i < count; ++i) {
            uint32_t value;
            std::memcpy(&value, bytes + i * 4, 4);
            normalized[i] = value != 0;
         }
         data = normalized;
      }
      uint32_t *destination = b == 0 ? floats[s].data() : b == 1 ? ints[s].data() : bools[s].data();
      destination += first * components;
      const uint32_t words = count * components;
      if (!std::memcmp(destination, data, words * 4)) return ConstantUpdate::Unchanged;
      // The GPU copy stays good in front of the first difference.
      const auto *source = static_cast<const uint8_t *>(data);
      uint32_t same = 0;
      while (words - same > 4 && !std::memcmp(destination + same, source + same * 4, 16)) same += 4;
      std::memcpy(destination + same, source + same * 4, (words - same) * 4);
      changedFrom[s][b] = std::min(changedFrom[s][b], (first * components + same) * 4);
      return ConstantUpdate::Changed;
   }

   const void *data(ShaderStage stage, ShaderBuffer bank) const {
      const uint32_t s = uint32_t(stage), b = uint32_t(bank);
      if (s >= 2 || b > uint32_t(ShaderBuffer::Bool)) return nullptr;
      return b == 0 ? floats[s].data() : b == 1 ? ints[s].data() : bools[s].data();
   }
   uint32_t bytes(ShaderStage stage, ShaderBuffer bank) const {
      if (uint32_t(stage) >= 2) return 0;
      switch (bank) {
      case ShaderBuffer::Float: return (stage == ShaderStage::Vertex ? 256 : 224) * 16;
      case ShaderBuffer::Int: return 16 * 16;
      case ShaderBuffer::Bool: return 16 * 4;
      default: return 0;
      }
   }
   // The banks, a bit for each, for which take_changes() has something to tell.
   uint32_t changed(ShaderStage stage) const {
      if (uint32_t(stage) >= 2) return 0;
      const auto &from = changedFrom[uint32_t(stage)];
      return uint32_t(from[0] != UINT32_MAX) | uint32_t(from[1] != UINT32_MAX) << 1 | uint32_t(from[2] != UINT32_MAX) << 2;
   }
   // The first byte of a bank changed since the previous call, or UINT32_MAX.
   uint32_t take_changes(ShaderStage stage, ShaderBuffer bank) {
      if (uint32_t(stage) >= 2 || uint32_t(bank) > uint32_t(ShaderBuffer::Bool)) return UINT32_MAX;
      return std::exchange(changedFrom[uint32_t(stage)][uint32_t(bank)], UINT32_MAX);
   }

private:
   std::array<std::array<uint32_t, 256 * 4>, 2> floats{};
   std::array<std::array<uint32_t, 16 * 4>, 2> ints{};
   std::array<std::array<uint32_t, 16>, 2> bools{};
   std::array<std::array<uint32_t, 3>, 2> changedFrom{};
};

} // namespace tgd3d::legacy9
