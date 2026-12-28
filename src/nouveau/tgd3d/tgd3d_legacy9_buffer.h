/* SPDX-License-Identifier: MIT */
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

namespace tgd3d::legacy9 {

/* Sorted, disjoint byte ranges in a fixed amount of space. A full list can no
 * longer be exact, so whoever adds to it says which error is harmless. */
class ByteRanges {
public:
   enum class Full {
      CoverMore, // Join the closest neighbours.
      CoverLess, // Forget the smallest range other than the added one.
   };
   static constexpr uint32_t capacity = 8;

   bool empty() const { return !m_count; }
   void clear() { m_count = 0; }
   uint64_t bytes() const {
      uint64_t sum = 0;
      for (uint32_t i = 0; i < m_count; ++i) sum += m_ranges[i].end - m_ranges[i].first;
      return sum;
   }
   bool contains(uint32_t first, uint32_t end) const {
      for (uint32_t i = 0; i < m_count && m_ranges[i].first <= first; ++i)
         if (first < m_ranges[i].end) return end <= m_ranges[i].end;
      return first >= end;
   }
   bool intersects(uint32_t first, uint32_t end) const {
      for (uint32_t i = 0; i < m_count && m_ranges[i].first < end; ++i)
         if (first < m_ranges[i].end) return first < end;
      return false;
   }
   /* Calls visit(first, end) for every part of the range the list lacks. */
   template<typename Visit> void gaps(uint32_t first, uint32_t end, Visit &&visit) const {
      for (uint32_t i = 0; i < m_count && first < end && m_ranges[i].first < end; ++i) {
         if (m_ranges[i].end <= first) continue;
         if (m_ranges[i].first > first) visit(first, m_ranges[i].first);
         first = m_ranges[i].end;
      }
      if (first < end) visit(first, end);
   }

   void add(uint32_t first, uint32_t end, Full full) {
      if (first >= end) return;
      uint32_t at = 0;
      while (at < m_count && m_ranges[at].end < first) ++at;
      uint32_t next = at; // The first range behind all that overlap or touch.
      while (next < m_count && m_ranges[next].first <= end) ++next;
      if (next > at) {
         m_ranges[at] = {std::min(first, m_ranges[at].first), std::max(end, m_ranges[next - 1].end)};
         erase(at + 1, next);
         return;
      }
      insert(at, {first, end});
      if (m_count <= capacity) return;
      if (full == Full::CoverLess) { forget_smallest(at); return; }
      uint32_t closest = 0;
      for (uint32_t i = 1; i + 1 < m_count; ++i)
         if (m_ranges[i + 1].first - m_ranges[i].end < m_ranges[closest + 1].first - m_ranges[closest].end) closest = i;
      m_ranges[closest].end = m_ranges[closest + 1].end;
      erase(closest + 1, closest + 2);
   }
   void add(const ByteRanges &other, Full full) {
      for (uint32_t i = 0; i < other.m_count; ++i) add(other.m_ranges[i].first, other.m_ranges[i].end, full);
   }
   /* Keeps no removed byte; a full list may forget others as well. */
   void remove(uint32_t first, uint32_t end) {
      if (first >= end) return;
      uint32_t at = 0;
      while (at < m_count && m_ranges[at].end <= first) ++at;
      if (at < m_count && m_ranges[at].first < first && m_ranges[at].end > end) {
         insert(at, {m_ranges[at].first, first});
         m_ranges[at + 1].first = end;
         if (m_count > capacity) forget_smallest(UINT32_MAX);
         return;
      }
      if (at < m_count && m_ranges[at].first < first) m_ranges[at++].end = first;
      uint32_t next = at;
      while (next < m_count && m_ranges[next].end <= end) ++next;
      if (next < m_count && m_ranges[next].first < end) m_ranges[next].first = end;
      erase(at, next);
   }

private:
   struct Range { uint32_t first, end; };
   Range m_ranges[capacity + 1];
   uint32_t m_count = 0;

   void insert(uint32_t at, Range range) {
      std::copy_backward(m_ranges + at, m_ranges + m_count, m_ranges + m_count + 1);
      m_ranges[at] = range;
      ++m_count;
   }
   void erase(uint32_t at, uint32_t next) {
      if (at == next) return;
      std::copy(m_ranges + next, m_ranges + m_count, m_ranges + at);
      m_count -= next - at;
   }
   void forget_smallest(uint32_t keep) {
      uint32_t smallest = keep ? 0 : 1;
      for (uint32_t i = smallest + 1; i < m_count; ++i)
         if (i != keep && m_ranges[i].end - m_ranges[i].first < m_ranges[smallest].end - m_ranges[smallest].first) smallest = i;
      erase(smallest, smallest + 1);
   }
};

/* Applications lock a CPU store. This follows what the GPU storage of the
 * buffer holds of it and what recorded or executing draws may read there. A
 * draw uploads the bytes it reads and the storage lacks: in place, unless an
 * earlier draw may still need their old values.
 *
 * NOOVERWRITE promises not to change what draws since the last lock without
 * that flag refer to. Writing such bytes again with their old values, for a
 * lock which covers more than the application changes, does no harm.
 *
 * Callers validate ranges against the store, and report uploads only after
 * they succeeded: a failed operation has to be repeated by the next draw. */
class BufferUploadState {
public:
   uint64_t contentVersion = 0;
   bool ready = false; // The GPU buffer exists.

   void created(uint32_t bytes) {
      ready = true;
      m_size = bytes;
      m_uploaded = bytes;
      m_present.add(0, bytes, ByteRanges::Full::CoverLess);
   }
   /* Every lock says whether it makes the promise, even one which only reads. */
   void locked(bool promise, bool discard) {
      if (!ready) return;
      if (!m_followed) {
         // Assume that the draws so far have read everything.
         m_followed = true;
         (promise ? m_promised : m_guarded).add(0, m_size, ByteRanges::Full::CoverMore);
      } else if (!promise) {
         m_guarded.add(m_promised, ByteRanges::Full::CoverMore);
         m_promised.clear();
      }
      if (discard) m_present.clear(); // Changing the storage loses nothing.
   }
   void unlocked(uint32_t offset, uint32_t bytes) {
      if (!bytes) return;
      ++contentVersion;
      m_present.remove(offset, offset + bytes);
   }
   /* A write from outside a lock promises nothing. */
   void written(uint32_t offset, uint32_t bytes) {
      if (!bytes) return;
      locked(false, false);
      unlocked(offset, bytes);
   }

   /* The storage holds everything and no lock has followed: neither has a
    * draw anything to upload nor does anybody have to know what it reads. */
   bool settled() const { return ready && !m_followed; }
   bool current(uint32_t first, uint32_t end) const { return m_present.contains(first, end); }
   template<typename Visit> void missing(uint32_t first, uint32_t end, Visit &&visit) const {
      m_present.gaps(first, end, visit);
   }
   /* Whether uploading what the range lacks could change data in use. */
   bool busy(uint32_t first, uint32_t end) const {
      bool result = false;
      missing(first, end, [&](uint32_t from, uint32_t to) { result |= m_guarded.intersects(from, to); });
      return result;
   }
   /* New storage has to be allocated and filled again, a copy of just the
    * range serves one draw. Changes storage once copies have cost as much,
    * which is never worse than twice the better choice. */
   bool prefer_copy(uint32_t bytes) const {
      const uint64_t allocation = m_size / 8;
      const uint64_t loss = m_present.bytes() + (m_uploaded < allocation ? allocation - m_uploaded : 0);
      return m_copied + bytes <= loss;
   }
   void copied(uint32_t bytes) { m_copied += bytes; }

   void idle() { m_guarded.clear(); m_promised.clear(); }
   void replaced() {
      idle();
      m_present.clear();
      m_uploaded = m_copied = 0;
   }
   void uploaded(uint32_t first, uint32_t end) {
      missing(first, end, [&](uint32_t from, uint32_t to) { m_uploaded += to - from; });
      m_present.add(first, end, ByteRanges::Full::CoverLess);
   }
   /* Before a draw which reads this range from the storage. */
   void read(uint32_t first, uint32_t end) {
      if (m_followed) m_promised.add(first, end, ByteRanges::Full::CoverMore);
   }

private:
   uint32_t m_size = 0;
   bool m_followed = false; // Draws count from the first lock after creation.
   ByteRanges m_present;    // Equal in the store and the storage.
   ByteRanges m_promised;   // Read since the last lock without the promise.
   ByteRanges m_guarded;    // Read before it.
   uint64_t m_uploaded = 0, m_copied = 0; // For the current storage.
};

/* The range of values in an index window. */
struct IndexBounds { uint32_t low = UINT32_MAX, high = 0; };

template<typename Index> inline IndexBounds index_bounds(const uint8_t *data, uint32_t count) {
   Index low = std::numeric_limits<Index>::max(), high = 0;
   for (uint32_t i = 0; i < count; ++i) {
      Index value;
      std::memcpy(&value, data + size_t(i) * sizeof(value), sizeof(value));
      low = std::min(low, value);
      high = std::max(high, value);
   }
   return {low, high};
}

// The caller has checked the byte span and that the window is not empty.
inline IndexBounds index_bounds(const uint8_t *data, uint32_t count, uint32_t size) {
   return size == 2 ? index_bounds<uint16_t>(data, count) : index_bounds<uint32_t>(data, count);
}

/* Bounds of windows scanned since their buffer was written. */
class IndexBoundsCache {
public:
   struct Window {
      uint64_t version;
      uint32_t start, count; // No draw has a zero count.
      bool operator==(const Window &w) const { return version == w.version && start == w.start && count == w.count; }
   };
   const IndexBounds *find(const Window &window) const {
      const Entry &entry = m_table ? m_table[slot(window)] : m_last;
      return entry.window == window ? &entry.bounds : nullptr;
   }
   void store(const Window &window, const IndexBounds &bounds, uint32_t indices) {
      /* A second window without a write in between: several meshes share the
       * buffer. One which is written for every draw needs no table. */
      if (!m_table && m_last.window.count && m_last.window.version == window.version) {
         uint32_t bits = 2;
         while (bits < 8 && indices >> (bits + 6)) ++bits;
         m_table.reset(new (std::nothrow) Entry[size_t(1) << bits]{});
         m_shift = 32 - bits;
         if (m_table) m_table[slot(m_last.window)] = m_last;
      }
      (m_table ? m_table[slot(window)] : m_last) = {window, bounds};
   }

private:
   struct Entry { Window window{}; IndexBounds bounds{}; };
   uint32_t slot(const Window &w) const { return ((w.start ^ w.count << 7) * 0x9e3779b1u) >> m_shift; }
   Entry m_last;
   std::unique_ptr<Entry[]> m_table;
   uint32_t m_shift = 0;
};

// Preserve the existing prefix-copy path for large strides, byte-unaligned
// bindings or buffer sizes outside the signed DDI update-box domain.
constexpr bool resident_vertex_range(uint32_t bytes, uint32_t stride, uint64_t offset) {
   return bytes && bytes <= INT32_MAX && offset < bytes && !(offset & 3) &&
          stride <= 2048 && !(stride & 3);
}

constexpr bool resident_index_range(uint32_t bytes, uint32_t size, uint64_t offset) {
   return bytes && bytes <= INT32_MAX && offset < bytes &&
          (size == 2 || size == 4) && offset % size == 0;
}

constexpr bool index_in_range(uint32_t value, uint32_t minimum, uint32_t vertices) {
   return value >= minimum && value - minimum < vertices;
}

// The shared D3D10 backend enables strip restart; D3D9 treats this as a vertex.
constexpr bool index_strip_cut(uint32_t value, uint32_t size) {
   return size == 2 ? value == UINT16_MAX : value == UINT32_MAX;
}

struct IndexWindow { uint32_t count, size, minimum, vertices; bool triangleStrip; };

struct IndexValidation {
   bool valid = false, stripCut = false;
   IndexBounds bounds; // Meaningful for a valid window.
};

// A legacy triangle strip containing the native restart value has to gather
// these vertices and issue a plain draw.
constexpr IndexValidation check_index_window(const IndexBounds &bounds, const IndexWindow &window) {
   return {index_in_range(bounds.low, window.minimum, window.vertices) &&
              index_in_range(bounds.high, window.minimum, window.vertices),
           window.triangleStrip && index_strip_cut(bounds.high, window.size), bounds};
}

constexpr uint32_t index_batch_count = 256;

// Validate exactly the bytes copied to the GPU. Upload mappings may be
// write-combined, so the CPU only reads the source and the stack snapshot.
inline IndexValidation copy_index_window(uint8_t *dst, const uint8_t *src, const IndexWindow &window) {
   alignas(uint32_t) uint8_t block[index_batch_count * sizeof(uint32_t)];
   IndexBounds bounds;
   uint32_t count;
   for (uint32_t first = 0; first < window.count; first += count) {
      count = std::min(index_batch_count, window.count - first);
      const size_t bytes = size_t(count) * window.size;
      std::memcpy(block, src, bytes);
      const auto part = index_bounds(block, count, window.size);
      bounds = {std::min(bounds.low, part.low), std::max(bounds.high, part.high)};
      if (!check_index_window(part, window).valid) break;
      std::memcpy(dst, block, bytes);
      src += bytes;
      dst += bytes;
   }
   return check_index_window(bounds, window);
}

} // namespace tgd3d::legacy9
