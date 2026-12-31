/* SPDX-License-Identifier: MIT */
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>

namespace tgd3d::legacy9 {

/* Nearly always a few vertices. The call of memcpy() alone takes as long, and
 * an emulated program leaves the emulation for it. */
inline void copy_vertices(uint8_t *out, const uint8_t *vertices, uint32_t bytes) {
   if (bytes < 16 || bytes > 1024) {
      std::memcpy(out, vertices, bytes);
      return;
   }
   const uint32_t last = bytes - 16;
   uint32_t at = 0;
   for (; at + 64 <= last; at += 64) std::memcpy(out + at, vertices + at, 64);
   for (; at < last; at += 16) std::memcpy(out + at, vertices + at, 16);
   std::memcpy(out + last, vertices + last, 16);
}

/* Sorted, disjoint byte ranges. Nearly every buffer needs only a few of them.
 * One which has the geometry of a whole level, drawn in any order, may need
 * some hundred: the list grows, up to a limit and as long as there is memory.
 * After that it closes gaps, and so covers more than it was given. */
template<uint32_t few, uint32_t most> class RangeList {
   static_assert(few >= 2 && few <= most && most <= UINT16_MAX);

public:
   RangeList() = default;
   RangeList(const RangeList &) = delete;
   RangeList &operator=(const RangeList &) = delete;

   /* Another limit for this one. */
   void may_grow_to(uint16_t limit) { m_limit = limit; }

   bool empty() const { return !m_count; }
   /* Whether it has closed gaps since it was empty or assigned: what is listed
    * may have been removed, or never been added. */
   bool coalesced() const { return m_coalesced; }
   void clear() { m_count = 0; m_coalesced = false; }
   /* Also gives back what it has grown by. */
   void reset() {
      m_many.reset();
      m_ranges = m_few;
      m_capacity = few;
      clear();
   }
   void assign(uint32_t first, uint32_t end) {
      m_ranges[0] = {first, end};
      m_count = first < end;
      m_coalesced = false;
   }
   uint32_t bytes() const {
      uint32_t sum = 0;
      for (uint32_t i = 0; i < m_count; ++i) sum += m_ranges[i].end - m_ranges[i].first;
      return sum;
   }
   bool intersects(uint32_t first, uint32_t end) const {
      const uint32_t at = skip([first](const Range &range) { return range.end <= first; });
      return at < m_count && m_ranges[at].first < end && first < end;
   }
   /* Covers what is listed of a range: nearly always one part. Several have
    * gaps between them. */
   struct Cover {
      uint32_t first = 0, end = 0;
      bool gaps = false;
      bool empty() const { return first >= end; }
   };
   Cover cover(uint32_t first, uint32_t end) const {
      if (m_count > 1) return cover_anywhere(first, end);
      if (!m_count) return {};
      return {std::max(first, m_ranges[0].first), std::min(end, m_ranges[0].end)};
   }
   /* Calls visit(first, end) for every part of what cover() has found. */
   template<typename Visit> void parts(const Cover &cover, Visit &&visit) const {
      if (cover.empty()) return;
      if (!cover.gaps) { visit(cover.first, cover.end); return; }
      for (uint32_t i = skip([&](const Range &range) { return range.end <= cover.first; });
           i < m_count && m_ranges[i].first < cover.end; ++i)
         visit(std::max(cover.first, m_ranges[i].first), std::min(cover.end, m_ranges[i].end));
   }
   /* The first ones, up to so many bytes of them. */
   Cover front(uint32_t bytes) const {
      Cover result;
      for (uint32_t i = 0; i < m_count && bytes; ++i) {
         const uint32_t part = std::min(bytes, m_ranges[i].end - m_ranges[i].first);
         if (!i) result.first = m_ranges[i].first;
         result.end = m_ranges[i].first + part;
         result.gaps = i > 0;
         bytes -= part;
      }
      return result;
   }
   Cover longest() const {
      Cover result;
      for (uint32_t i = 0; i < m_count; ++i)
         if (m_ranges[i].end - m_ranges[i].first > result.end - result.first) result = {m_ranges[i].first, m_ranges[i].end};
      return result;
   }
   /* The same with all of the ranges in which it begins and ends. */
   Cover around(Cover cover) const {
      uint32_t at = skip([&](const Range &range) { return range.end <= cover.first; });
      cover.first = m_ranges[at].first;
      while (m_ranges[at].end < cover.end) ++at;
      cover.end = m_ranges[at].end;
      return cover;
   }
   /* Whether a look at it is no longer a quick one. */
   bool many() const { return m_count >= few - few / 8; }
   /* Whether it will soon have to close gaps. */
   bool nearly_full() { return m_count >= m_capacity - m_capacity / 8u && !grow(); }

   /* Buffers are mostly filled from front to back: the first range, or one
    * that begins where the last one ends. */
   void add(uint32_t first, uint32_t end) {
      if (first >= end) return;
      if (!m_count) { assign(first, end); return; }
      Range &last = m_ranges[m_count - 1];
      if (first >= last.first && first <= last.end) last.end = std::max(last.end, end);
      else add_anywhere(first, end);
   }
   /* Adds all of another list, which is empty afterwards. */
   void take(RangeList &other) {
      if (other.m_count > 1) take_all(other);
      else if (other.m_count) add(other.m_ranges[0].first, other.m_ranges[0].end);
      m_coalesced |= other.m_coalesced;
      other.clear();
   }
   /* Nothing of this stays: if it leaves a gap for which there is no room,
    * others are closed. */
   void remove(uint32_t first, uint32_t end) {
      if (!m_count || first >= end) return;
      Range &only = m_ranges[0];
      if (m_count > 1 || first > only.first) remove_anywhere(first, end);
      else if (end >= only.end) clear();
      else only.first = std::max(only.first, end);
   }

private:
   struct Range { uint32_t first, end; };
   Range *m_ranges = m_few;
   uint32_t m_count = 0;
   uint16_t m_capacity = few, m_limit = most;
   bool m_coalesced = false;
   Range m_few[few];
   std::unique_ptr<Range[]> m_many;

   [[gnu::noinline]] void take_all(RangeList &other) {
      if (m_count) {
         for (uint32_t i = 0; i < other.m_count; ++i) add(other.m_ranges[i].first, other.m_ranges[i].end);
      } else if (other.m_many) {
         std::swap(m_many, other.m_many);
         std::swap(m_capacity, other.m_capacity);
         m_ranges = m_many.get();
         other.m_ranges = other.m_many ? other.m_many.get() : other.m_few;
         m_count = other.m_count;
      } else {
         std::copy_n(other.m_ranges, other.m_count, m_ranges);
         m_count = other.m_count;
      }
   }

   /* How many of the first ranges are like that, as no later one is. */
   template<typename Before> uint32_t skip(Before &&before) const {
      uint32_t at = 0;
      for (uint32_t rest = m_count; rest > 4;) {
         const uint32_t half = rest / 2;
         if (before(m_ranges[at + half - 1])) at += half;
         rest -= half;
      }
      while (at < m_count && before(m_ranges[at])) ++at;
      return at;
   }

   [[gnu::noinline]] Cover cover_anywhere(uint32_t first, uint32_t end) const {
      uint32_t at = skip([first](const Range &range) { return range.end <= first; });
      if (at == m_count || m_ranges[at].first >= end) return {};
      Cover result{std::max(first, m_ranges[at].first), std::min(end, m_ranges[at].end)};
      while (++at < m_count && m_ranges[at].first < end) {
         result.gaps = true;
         result.end = std::min(end, m_ranges[at].end);
      }
      return result;
   }
   [[gnu::noinline]] void add_anywhere(uint32_t first, uint32_t end) {
      if (first > m_ranges[m_count - 1].end && m_count < m_capacity) {
         m_ranges[m_count++] = {first, end};
         return;
      }
      const uint32_t at = skip([first](const Range &range) { return range.end < first; });
      uint32_t next = at; // The first range behind all that overlap or touch.
      while (next < m_count && m_ranges[next].first <= end) ++next;
      if (next > at) {
         m_ranges[at] = {std::min(first, m_ranges[at].first), std::max(end, m_ranges[next - 1].end)};
         erase(at + 1, next);
      } else if (m_count < m_capacity || grow()) {
         insert(at, {first, end});
      } else {
         close_gaps();
         add(first, end);
      }
   }
   [[gnu::noinline]] void remove_anywhere(uint32_t first, uint32_t end) {
      uint32_t at = skip([first](const Range &range) { return range.end <= first; });
      if (at < m_count && m_ranges[at].first < first && m_ranges[at].end > end) {
         if (m_count == m_capacity && !grow()) {
            close_gaps();
            at = skip([first](const Range &range) { return range.end <= first; });
         }
         insert(at, {m_ranges[at].first, first});
         m_ranges[at + 1].first = end;
         return;
      }
      if (at < m_count && m_ranges[at].first < first) m_ranges[at++].end = first;
      uint32_t next = at;
      while (next < m_count && m_ranges[next].end <= end) ++next;
      if (next < m_count && m_ranges[next].first < end) m_ranges[next].first = end;
      erase(at, next);
   }

   bool grow() {
      if (m_capacity >= m_limit) return false;
      const uint32_t capacity = std::min<uint32_t>(m_limit, m_capacity * 8u);
      std::unique_ptr<Range[]> many(new (std::nothrow) Range[capacity]);
      if (!many) return false;
      std::copy_n(m_ranges, m_count, many.get());
      m_many = std::move(many);
      m_ranges = m_many.get();
      m_capacity = capacity;
      return true;
   }
   /* Those which are no longer than the average, but at most half of them. */
   void close_gaps() {
      uint64_t sum = 0;
      for (uint32_t i = 1; i < m_count; ++i) sum += m_ranges[i].first - m_ranges[i - 1].end;
      const uint32_t average = uint32_t(sum / (m_count - 1));
      uint32_t last = 0, closed = 0;
      for (uint32_t i = 1; i < m_count; ++i) {
         if (closed < m_count / 2 && m_ranges[i].first - m_ranges[last].end <= average) {
            m_ranges[last].end = m_ranges[i].end;
            ++closed;
         } else {
            m_ranges[++last] = m_ranges[i];
         }
      }
      m_count = last + 1;
      m_coalesced = true;
   }
   void insert(uint32_t at, Range range) {
      std::copy_backward(m_ranges + at, m_ranges + m_count, m_ranges + m_count + 1);
      m_ranges[at] = range;
      ++m_count;
   }
   void erase(uint32_t at, uint32_t next) {
      if (at == next) return;
      std::copy(m_ranges + next, m_ranges + m_count, m_ranges + at);
      m_count -= next - at;
      if (!m_count) m_coalesced = false;
   }
};
using ByteRanges = RangeList<8, 512>;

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

   /* With the contents of the store, or empty. In that case draws may not look
    * beside what they need, the list of what is missing gets longer. */
   void created(uint32_t bytes, bool filled = true) {
      ready = true;
      m_size = bytes;
      m_uploaded = filled ? bytes : 0;
      m_followed = !filled;
      m_missing.assign(0, filled ? 0 : bytes);
      if (!filled) m_missing.may_grow_to(4096);
   }
   /* Every lock says whether it makes the promise, even one which only reads.
    * Discarding allows to write anywhere and so takes the promise back, even
    * for a lock inside another one, which may ask for both.
    *
    * uses.last() is the last submission which reads the storage so far, and
    * uses.done(submission) tells whether the GPU is through with one. */
   template<typename Uses> [[gnu::always_inline]] void locked(bool promise, bool discard, const Uses &uses) {
      if (!ready) return;
      promise = promise && !discard;
      m_quiet = 0;
      if (!m_followed) {
         // Assume that the draws so far have read everything, and will again.
         m_followed = true;
         m_promised.assign(0, m_size);
         m_read = m_size;
         m_written = 0;
      }
      if (!promise && !m_promised.empty()) {
         if (!m_guarded.empty()) set_apart(uses);
         m_guarded.take(m_promised);
         m_guardedLast = uses.last();
      }
      if (discard) m_missing.assign(0, m_size); // Changing the storage loses nothing.
   }
   void unlocked(uint32_t offset, uint32_t bytes) {
      if (!bytes) return;
      ++contentVersion;
      if (!ready) return;
      m_written += bytes;
      m_missing.add(offset, offset + bytes);
   }
   /* A write from outside a lock promises nothing. */
   template<typename Uses> void written(uint32_t offset, uint32_t bytes, const Uses &uses) {
      if (!bytes) return;
      locked(false, false, uses);
      unlocked(offset, bytes);
   }

   /* The storage holds everything and no lock has followed: neither has a
    * draw anything to upload nor does anybody have to know what it reads. */
   bool settled() const { return ready && !m_followed; }
   /* What it lacks of a range, and every part of that. */
   using Lack = ByteRanges::Cover;
   Lack lacks(uint32_t first, uint32_t end) const { return m_missing.cover(first, end); }
   template<typename Visit> void missing(const Lack &lack, Visit &&visit) const { m_missing.parts(lack, visit); }
   /* Whether uploading that could change data in use. */
   bool busy(const Lack &lack) const { return !m_guarded.empty() && in_use(lack); }
   /* Whether that would write again what draws have read since the last lock
    * without the promise. The application keeps the promise, but it does not
    * know which gaps the list has closed. */
   bool may_rewrite(const Lack &lack) const { return m_missing.coalesced() && promised(lack); }
   /* Forgets draws which the GPU is through with, and tells if there were any. */
   template<typename Uses> bool release(const Uses &uses) {
      if (m_guarded.empty()) return false;
      const bool all = uses.done(m_guardedLast);
      if (!all && (m_earlier.empty() || !uses.done(m_earlierLast))) return false;
      if (all) m_guarded.clear();
      m_earlier.clear();
      m_copied = 0;
      return true;
   }

   /* Whether everything can be uploaded in place as it is, without asking
    * anybody. If not, these two tell whether that can be, because no draw may
    * still read what this writes to. Asking the GPU can find the device lost:
    * the caller has to look at that before it uploads anything, whatever the
    * answer is. */
   bool unhindered() const { return m_guarded.empty() && !m_missing.coalesced() && !m_missing.many(); }
   template<typename Uses> [[gnu::noinline]] bool fits_in_place(const Lack &lack, const Uses &uses) {
      if (busy(lack) && !(release(uses) && !busy(lack))) return false;
      return !may_rewrite(lack) || uses.done(uses.last());
   }
   /* For what a draw lacks. If much is missing here and there, this had better
    * not leave more of that: every draw has to search the list, and a full one
    * closes gaps. So what is missing right before and behind it goes along if it
    * is not larger. When the list is nearly full the smaller part always does,
    * so that no range becomes two. */
   template<typename Uses> bool widen_in_place(Lack *lack, const Uses &uses) {
      return m_missing.many() ? widen(lack, uses) : fits_in_place(*lack, uses);
   }

   /* Draws have to look for what they lack and to say what they read, as long
    * as anything is missing and for some time after a lock. If there are many
    * without one, now and then one of them gets a chore: to upload some more,
    * until there is nothing left and nobody has to follow any more.
    *
    * That also takes a GPU which is through with all that was drawn before the
    * last lock without the promise. The next lock which makes it does not mean
    * those draws, but by then nobody could tell them from the later ones. */
   static constexpr uint32_t chore_draws = 256, chore_bytes = 16384;
   bool chore() { return !(++m_quiet % chore_draws); }
   Lack chore_lack() const { return m_missing.front(chore_bytes); }
   /* For whoever does this between two frames, because draws can not: whether
    * it would shorten a long list, and what is not to be touched. Where most is
    * missing the application is about to write, as long as there are locks. */
   bool scattered() const { return m_missing.many(); }
   Lack reserved() const { return m_quiet < 16 * chore_draws ? m_missing.longest() : Lack{}; }
   void settle() {
      if (!m_missing.empty() || !m_guarded.empty()) return;
      for (ByteRanges *list : {&m_missing, &m_promised, &m_guarded, &m_earlier}) list->reset();
      m_followed = false;
   }

   /* New storage has to be allocated and filled again, a copy of just the
    * range serves one draw. Changes storage once copies have cost as much
    * since the GPU was last through with some of the draws, which is never
    * worse than twice the better choice. All costs are in bytes, also those of
    * a copy which do not depend on its size: finding a place for it and binding
    * that instead of the buffer.
    *
    * What the storage holds is lost only if a draw reads it again. That takes
    * draws which read more than the application writes: if it renews all it
    * draws, the old contents are worth nothing. So draws never need more
    * uploads than the application has written itself and copies have cost,
    * however often the storage changes. */
   static constexpr uint32_t copy_cost = 1024;
   bool prefer_copy(uint32_t bytes) const {
      const uint64_t cost = m_copied + copy_cost + bytes, allocation = m_size / 8;
      const uint64_t unused = m_uploaded < allocation ? allocation - m_uploaded : 0;
      const uint64_t again = m_read > m_written ? m_read - m_written : 0;
      return cost <= unused + again && cost <= unused + m_size - m_missing.bytes();
   }
   void copied(uint32_t bytes) { m_copied += copy_cost + bytes; }

   void idle() { m_guarded.clear(); m_earlier.clear(); m_promised.clear(); }
   void replaced() {
      idle();
      m_missing.assign(0, m_size);
      m_uploaded = m_copied = m_read = m_written = 0;
   }
   void uploaded(const Lack &lack) {
      missing(lack, [&](uint32_t from, uint32_t to) { m_uploaded += to - from; });
      m_missing.remove(lack.first, lack.end);
   }
   /* Before a draw which reads this range from the storage. */
   void read(uint32_t first, uint32_t end) {
      if (!m_followed) return;
      m_read += end - first;
      m_promised.add(first, end);
   }

private:
   template<typename Uses> [[gnu::noinline]] bool widen(Lack *lack, const Uses &uses) {
      const Lack all = m_missing.around(*lack);
      const uint32_t bytes = lack->end - lack->first, before = lack->first - all.first, behind = all.end - lack->end;
      uint32_t limit = bytes;
      if (std::min(before, behind) > limit && m_missing.nearly_full()) limit = std::min(before, behind);
      Lack wide = *lack;
      if (before <= limit) wide.first = all.first;
      if (behind <= limit) wide.end = all.end;
      if (wide.end - wide.first > bytes && fits_in_place(wide, uses)) {
         *lack = wide;
         return true;
      }
      return fits_in_place(*lack, uses);
   }
   [[gnu::noinline]] bool in_use(const Lack &lack) const {
      if (!lack.gaps) return m_guarded.intersects(lack.first, lack.end) || m_earlier.intersects(lack.first, lack.end);
      bool result = false;
      missing(lack, [&](uint32_t from, uint32_t to) { result |= m_guarded.intersects(from, to) || m_earlier.intersects(from, to); });
      return result;
   }
   [[gnu::noinline]] bool promised(const Lack &lack) const {
      bool result = false;
      missing(lack, [&](uint32_t from, uint32_t to) { result |= m_promised.intersects(from, to); });
      return result;
   }
   /* The GPU gets through with one submission after the other. Two parts of
    * what is guarded are enough to notice that even if there are locks in
    * every frame. */
   template<typename Uses> [[gnu::noinline]] void set_apart(const Uses &uses) {
      if (m_guardedLast == uses.last() || !(m_earlier.empty() || uses.done(m_earlierLast))) return;
      m_earlier.clear();
      m_earlier.take(m_guarded);
      m_earlierLast = m_guardedLast;
   }

   uint32_t m_size = 0;
   uint32_t m_quiet = 0;    // Draws since the last lock which lacked nothing.
   bool m_followed = false; // Draws count from the first lock after creation or after all had settled.
   ByteRanges m_missing;    // Not known to be equal in the store and the storage.
   ByteRanges m_promised;   // Read since the last lock without the promise.
   ByteRanges m_guarded;    // Read before it.
   ByteRanges m_earlier;    // Read before that, in submissions which are not through yet. Empty if m_guarded is.
   uint64_t m_guardedLast = 0, m_earlierLast = 0; // The last submissions which did.
   uint64_t m_uploaded = 0, m_copied = 0; // For the current storage.
   uint64_t m_read = 0, m_written = 0;    // By draws and by the application, since following began or it is current.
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

/* Bounds of windows scanned since their buffer was written. All the meshes of
 * a level may be in one buffer, and every frame asks for each of them. */
class IndexBoundsCache {
public:
   struct Window {
      uint64_t version;
      uint32_t start, count; // No draw has a zero count.
      bool operator==(const Window &w) const { return version == w.version && start == w.start && count == w.count; }
   };
   /* Most windows are in their own place, */
   const IndexBounds *find(const Window &window) const {
      const Entry &entry = m_table ? m_table[slot(window)] : m_last;
      return entry.window == window ? &entry.bounds : nullptr;
   }
   /* and the others not far behind it. */
   const IndexBounds *find_displaced(const Window &window) const {
      for (uint32_t i = 1; m_table && i < places; ++i)
         if (const Entry &entry = m_table[slot(window, i)]; entry.window == window) return &entry.bounds;
      return nullptr;
   }
   void store(const Window &window, const IndexBounds &bounds, uint32_t indices) {
      /* A second window without a write in between: several meshes share the
       * buffer. One which is written for every draw needs no table. */
      if (!m_table && m_last.window.count && m_last.window.version == window.version) {
         uint32_t bits = 2;
         while (bits < 8 && indices >> (bits + 6)) ++bits;
         resize(bits, window.version);
      }
      Entry *entry = m_table ? free_place(window) : &m_last;
      if (!entry) {
         /* The table stays smaller than the buffer. */
         const uint32_t bits = 33 - m_shift;
         if (bits <= 12 && indices >> (bits + 4)) resize(bits, window.version);
         entry = free_place(window);
         if (!entry) entry = &m_table[slot(window)];
      }
      *entry = {window, bounds};
   }

private:
   struct Entry { Window window{}; IndexBounds bounds{}; };
   static constexpr uint32_t places = 4; /* No table has less. */

   uint32_t slot(const Window &w, uint32_t further = 0) const {
      return (((w.start ^ w.count << 7) * 0x9e3779b1u) + (further << m_shift)) >> m_shift;
   }
   /* Nothing in it, or what was known of earlier contents. */
   Entry *free_place(const Window &window) const {
      for (uint32_t i = 0; i < places; ++i)
         if (Entry &entry = m_table[slot(window, i)]; !entry.window.count || entry.window.version != window.version) return &entry;
      return nullptr;
   }
   /* Without memory all stays as it is. */
   void resize(uint32_t bits, uint64_t version) {
      std::unique_ptr<Entry[]> table(new (std::nothrow) Entry[size_t(1) << bits]{});
      if (!table) return;
      const uint32_t before = m_table ? 1u << (32 - m_shift) : 1;
      m_shift = 32 - bits;
      table.swap(m_table);
      for (uint32_t i = 0; i < before; ++i) {
         const Entry &known = table ? table[i] : m_last;
         if (!known.window.count || known.window.version != version) continue;
         if (Entry *entry = free_place(known.window)) *entry = known;
      }
   }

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

// The bounds of what the GPU gets, even if the source changes meanwhile: every
// index is loaded once. Upload mappings may be write-combined, so the CPU does
// not read them.
template<typename Index> inline IndexBounds copy_indices(uint8_t *dst, const uint8_t *src, uint32_t count) {
   Index low = std::numeric_limits<Index>::max(), high = 0;
   for (uint32_t i = 0; i < count; ++i) {
      Index value;
      std::memcpy(&value, src + size_t(i) * sizeof(value), sizeof(value));
      std::memcpy(dst + size_t(i) * sizeof(value), &value, sizeof(value));
      low = std::min(low, value);
      high = std::max(high, value);
   }
   return {low, high};
}

inline IndexValidation copy_index_window(uint8_t *dst, const uint8_t *src, const IndexWindow &window) {
   return check_index_window(window.size == 2 ? copy_indices<uint16_t>(dst, src, window.count) :
                                                copy_indices<uint32_t>(dst, src, window.count), window);
}

} // namespace tgd3d::legacy9
