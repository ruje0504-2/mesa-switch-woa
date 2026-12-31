/* SPDX-License-Identifier: MIT
 *
 * Address index for runtime-visible legacy9 handles. The owning intrusive
 * list stays authoritative: every indexed object is also on the list, lookups
 * compare handle values without dereferencing them, and an index miss falls
 * back to the list walk. Indexing is best effort, so an allocation failure
 * leaves an object reachable through the walk instead of failing creation.
 */
#pragma once
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <new>
#include <utility>

namespace tgd3d::legacy9 {

/* Objects of one size mostly lie at regular distances. Some of those times the
 * constant are almost a whole number of tables, so that without the exclusive
 * or all objects would come to lie next to each other. The upper bits are the
 * place in a table. */
inline uint32_t spread_handle(const void *handle) noexcept
{
   const uint32_t key = uint32_t(reinterpret_cast<uintptr_t>(handle) >> 4);
   return (key ^ key >> 5) * 0x9e3779b1u;
}

/* A hash table. An object is at the place which follows from its address or,
 * if others are there, at the next free one behind it. More than half of the
 * places are free, so a lookup mostly reads one of them, however many objects
 * there are. */
template <typename T> class HandleIndex {
public:
   HandleIndex() = default;
   HandleIndex(const HandleIndex &) = delete;
   HandleIndex &operator=(const HandleIndex &) = delete;

   /* Call together with linking `item` into the owning list. */
   void insert(T *item) noexcept
   {
      /* Without memory for more it gets fuller, up to the last free place,
       * which is what ends a search. */
      if (2 * (count + 1) >= mask + 1 && !grow() && (!storage || count + 1 > mask))
         return;
      storage[locate(item)] = item;
      ++count;
   }
   /* Call together with unlinking `item` from the owning list. */
   void erase(const T *item) noexcept
   {
      size_t hole = locate(item);
      if (!entries[hole])
         return;
      /* Those behind it which would no longer be found move up. */
      for (size_t at = next(hole); T *other = entries[at]; at = next(at)) {
         if (((at - place(other)) & mask) < ((at - hole) & mask))
            continue; /* Its own place is behind the hole. */
         storage[hole] = other;
         hole = at;
      }
      storage[hole] = nullptr;
      --count;
   }
   /* For teardown that unlinks from the list head: the walk finds the head
    * first, and an empty index has nothing to move. */
   void clear() noexcept
   {
      entries = none;
      mask = std::size(none) - 1;
      shift = 32 - 1;
      count = 0;
      storage.reset();
   }
   T *find(const void *handle) const noexcept { return entries[locate(handle)]; }
   size_t size() const noexcept { return count; }
   /* How many places find() reads. */
   size_t reads(const void *handle) const noexcept { return ((locate(handle) - place(handle)) & mask) + 1; }

private:
   size_t place(const void *handle) const noexcept { return spread_handle(handle) >> shift; }
   size_t next(size_t at) const noexcept { return (at + 1) & mask; }
   /* Where `handle` is, or the free place where it would have to be. */
   size_t locate(const void *handle) const noexcept
   {
      size_t at = place(handle);
      while (entries[at] != handle && entries[at])
         at = next(at);
      return at;
   }
   bool grow() noexcept
   {
      const unsigned bits = storage ? 32 - shift + 1 : 6;
      std::unique_ptr<T *[]> larger(new (std::nothrow) T *[size_t(1) << bits]());
      if (!larger)
         return false;
      const size_t before = storage ? mask + 1 : 0;
      std::swap(storage, larger);
      entries = storage.get();
      mask = (size_t(1) << bits) - 1;
      shift = 32 - bits;
      for (size_t i = 0; i < before; ++i)
         if (T *item = larger[i])
            storage[locate(item)] = item;
      return true;
   }

   static constexpr T *none[2] = {}; /* What an empty index looks at. */
   T *const *entries = none;
   size_t mask = std::size(none) - 1;
   unsigned shift = 32 - 1;
   size_t count = 0;
   std::unique_ptr<T *[]> storage;
};

/* The owning list, linked in both directions: an application may drop thousands
 * of objects one after the other, the oldest first, so that nothing may search
 * all others for the one before it. */
template <typename T>
void link_first(T *&head, T *item) noexcept
{
   item->previous = nullptr;
   item->next = head;
   if (head)
      head->previous = item;
   head = item;
}
template <typename T>
void unlink_item(T *&head, T *item) noexcept
{
   (item->previous ? item->previous->next : head) = item->next;
   if (item->next)
      item->next->previous = item->previous;
}

/* Membership in an intrusive `next`-linked list that `index` accelerates. */
template <typename T>
T *find_linked(const HandleIndex<T> &index, T *head, const void *handle) noexcept
{
   if (!handle)
      return nullptr;
   if (T *found = index.find(handle))
      return found;
   for (T *item = head; item; item = item->next)
      if (item == handle)
         return item;
   return nullptr;
}

}
