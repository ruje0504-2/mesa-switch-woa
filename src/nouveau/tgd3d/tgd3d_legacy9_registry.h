/* SPDX-License-Identifier: MIT
 *
 * Address index for runtime-visible legacy9 handles. The owning intrusive
 * list stays authoritative: every indexed object is also on the list, lookups
 * compare handle values without dereferencing them, and an index miss falls
 * back to the list walk. Indexing is best effort, so an allocation failure
 * leaves an object reachable through the walk instead of failing creation.
 */
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace tgd3d::legacy9 {

/* Objects which were found lately, because the same handles come again and
 * again. Compares handle values only. Whoever destroys an object takes it out. */
template <typename T> class RecentHandles {
public:
   T *find(const void *handle) const noexcept
   {
      T *item = items[place(handle)];
      return item == handle ? item : nullptr;
   }
   void insert(T *item) noexcept { items[place(item)] = item; }
   void erase(const T *item) noexcept
   {
      if (find(item))
         items[place(item)] = nullptr;
   }

private:
   static constexpr unsigned bits = 6;
   static size_t place(const void *handle) noexcept
   {
      return uint32_t(reinterpret_cast<uintptr_t>(handle) >> 4) * 0x9e3779b1u >> (32 - bits);
   }
   T *items[size_t(1) << bits] = {};
};

template <typename T> class HandleIndex {
public:
   /* Call together with linking `item` into the owning list. */
   void insert(T *item) noexcept
   {
      try {
         items.insert(position(item), item);
      } catch (...) {
         /* A failed vector reallocation leaves the index unchanged. */
      }
   }
   /* Call together with unlinking `item` from the owning list. */
   void erase(const T *item) noexcept
   {
      const auto at = position(item);
      if (at != items.end() && *at == item)
         items.erase(at);
   }
   /* For teardown that unlinks from the list head: the walk finds the head
    * first, and an empty index makes each erase constant time. */
   void clear() noexcept { items.clear(); }
   T *find(const void *handle) const noexcept
   {
      const auto at = position(handle);
      return at != items.end() && static_cast<const void *>(*at) == handle ? *at : nullptr;
   }
   size_t size() const noexcept { return items.size(); }

private:
   typename std::vector<T *>::const_iterator position(const void *key) const noexcept
   {
      return std::lower_bound(items.begin(), items.end(), key, [](const T *item, const void *value) {
         return std::less<const void *>()(item, value);
      });
   }
   std::vector<T *> items; /* sorted by address */
};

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
