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
      if (bank == ShaderBuffer::Bool) return update_bools(s, first, count, data);
      // The GPU copy stays good in front of the first difference.
      const uint32_t from = store((b ? ints[s].data() : floats[s].data()) + first * 4, data, count);
      if (from == count) return ConstantUpdate::Unchanged;
      return changes(s, b, (first + from) * 16);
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
   uint32_t changed(ShaderStage stage) const { return uint32_t(stage) < 2 ? changedBanks[uint32_t(stage)] : 0; }
   // The first byte of a bank changed since the previous call, or UINT32_MAX.
   uint32_t take_changes(ShaderStage stage, ShaderBuffer bank) {
      if (uint32_t(stage) >= 2 || uint32_t(bank) > uint32_t(ShaderBuffer::Bool)) return UINT32_MAX;
      changedBanks[uint32_t(stage)] &= ~(1u << uint32_t(bank));
      return std::exchange(changedFrom[uint32_t(stage)][uint32_t(bank)], UINT32_MAX);
   }

private:
   // Takes over the registers from the first one that differs, and returns
   // which one that is. Nearly always it is a vector or a matrix.
   static uint32_t store(uint32_t *registers, const void *data, uint32_t count) {
      const auto *source = static_cast<const uint8_t *>(data);
      uint32_t left = count;
      for (; !std::memcmp(registers, source, 16); registers += 4, source += 16)
         if (!--left) return count;
      const uint32_t from = count - left;
      if (left > 8) std::memcpy(registers, source, left * 16);
      else for (; left; --left, registers += 4, source += 16) std::memcpy(registers, source, 16);
      return from;
   }
   ConstantUpdate changes(uint32_t s, uint32_t b, uint32_t from) {
      changedFrom[s][b] = std::min(changedFrom[s][b], from);
      changedBanks[s] |= 1u << b;
      return ConstantUpdate::Changed;
   }
   ConstantUpdate update_bools(uint32_t s, uint32_t first, uint32_t count, const void *data) {
      uint32_t from = count;
      for (uint32_t i = 0; i < count; ++i) {
         uint32_t value;
         std::memcpy(&value, static_cast<const uint8_t *>(data) + i * 4, 4);
         value = value != 0;
         if (std::exchange(bools[s][first + i], value) != value) from = std::min(from, i);
      }
      if (from == count) return ConstantUpdate::Unchanged;
      return changes(s, uint32_t(ShaderBuffer::Bool), (first + from) * 4);
   }

   std::array<std::array<uint32_t, 256 * 4>, 2> floats{};
   std::array<std::array<uint32_t, 16 * 4>, 2> ints{};
   std::array<std::array<uint32_t, 16>, 2> bools{};
   std::array<std::array<uint32_t, 3>, 2> changedFrom{};
   std::array<uint32_t, 2> changedBanks{7, 7}; // Whose value there is another one than UINT32_MAX.
};

} // namespace tgd3d::legacy9
