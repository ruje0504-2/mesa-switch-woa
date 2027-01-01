/* SPDX-License-Identifier: MIT */
#include "tgd3d_copies.h"
#include "nouveau/tgd3d/gm20b/copies.h"

#include <algorithm>
#include <cstdlib>
#include <iterator>

using namespace tgd3d::gm20b;

template<typename Copy> static uint32_t
all(uint32_t *words, Copy copy)
{
   uint32_t *p = words;
   while (copy.left) {
      uint32_t *const end = launch_next(p, &copy, COPY_ANYTIME);
      if (end - p > ptrdiff_t(Copy::WORDS))
         abort(); /* It may not have had room for that */
      p = end;
   }
   return p - words;
}

uint32_t
tgd3d_copy_bytes(uint32_t *words, uint64_t to, uint64_t from, uint64_t bytes)
{
   return all(words, CopyBytes{to, from, bytes});
}

uint32_t
tgd3d_fill_words(uint32_t *words, uint64_t to, uint64_t count, uint32_t value)
{
   return all(words, FillWords{to, count, value});
}

uint32_t
tgd3d_copy_rows(uint32_t *words, const nvk_tgd3d_native_level *level, uint64_t buffer, const VkBufferImageCopy *region,
                bool upload)
{
   return all(words, copy_rows(*level, buffer, *region, upload));
}

uint32_t
tgd3d_copy_levels(uint32_t *words, const nvk_tgd3d_native_level *to, const nvk_tgd3d_native_level *from,
                  const VkImageCopy *region)
{
   return all(words, copy_levels(*to, *from, *region));
}

uint32_t
tgd3d_copies_done(uint32_t *words)
{
   std::copy(std::begin(COPIES_DONE), std::end(COPIES_DONE), words);
   return std::size(COPIES_DONE);
}
