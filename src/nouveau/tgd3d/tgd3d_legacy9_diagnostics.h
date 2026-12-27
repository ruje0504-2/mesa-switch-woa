/* SPDX-License-Identifier: MIT */
#pragma once
#include <array>
#include <cstdint>

namespace tgd3d::legacy9 {

// Rate limit for opt-in diagnostics that a game can repeat for every object and
// frame. Each distinct record is due when first seen and then at most once a
// second with its running total: a capture that wraps keeps showing whatever
// still happens, and a frequent record does not push out a rare one.
// One device owns it under its DDI lock.
struct DiagnosticLog {
   static constexpr uint32_t capacity = 64, interval = 1000; // Records, milliseconds.
   static constexpr uint32_t overflow = 0x80000000u; // Total of everything beyond capacity.
   struct Record { uint64_t first, second, written; uint32_t count; };
   std::array<Record, capacity + 1> records{};
   uint32_t used = 0;

   // The running total if this occurrence is due, otherwise zero.
   uint32_t add(uint64_t first, uint64_t second, uint64_t now)
   {
      uint32_t i = 0;
      while (i < used && (records[i].first != first || records[i].second != second)) ++i;
      if (i == used && used < capacity) records[used++] = {first, second, 0, 0};
      auto &record = records[i]; // A full log leaves i == capacity, the shared record.
      if (record.count < overflow - 1) ++record.count;
      if (record.count > 1 && now - record.written < interval) return 0;
      record.written = now;
      return record.count | (i == capacity ? overflow : 0);
   }
};

} // namespace tgd3d::legacy9
