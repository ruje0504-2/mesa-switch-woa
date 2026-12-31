/* SPDX-License-Identifier: MIT */
#ifndef TGD3D_GM20B_CACHE_H
#define TGD3D_GM20B_CACHE_H

#include "tgd3d_gm20b_shader.h"
#include <cstring>
#include <memory>
#include <new>

namespace tgd3d {

enum class GmResult { Failed, Unsupported, Compiled, Cached };

/* The cache stores immutable, relocatable programs, never device-owned handles.
 * One caller at a time. A hash collision can only evict an entry. */
class GmCache {
   struct Entry {
      uint32_t count, tokens[256];
      tgd3d_gm20b_program program;
   };
   std::unique_ptr<Entry> slots[128];

public:
   template<typename F>
   GmResult get(const uint32_t *tokens, size_t count, bool vertex,
                tgd3d_gm20b_program &out, F compile)
   {
      if (!tokens || count < 3 || count > 256 || tokens[1] != count ||
          (tokens[0] >> 16) != unsigned(vertex))
         return GmResult::Unsupported;
      uint32_t h = 2166136261u;
      for (size_t i = 0; i < count; ++i)
         h = (h ^ tokens[i]) * 16777619u;
      auto &entry = slots[h & 127];
      if (entry && entry->count == count &&
          !memcmp(tokens, entry->tokens, count * sizeof(*tokens))) {
         if (!entry->program.code_bytes)
            return GmResult::Unsupported;
         out = entry->program;
         return GmResult::Cached;
      }

      tgd3d_gm20b_program p = {};
      GmResult result = compile(tokens, uint32_t(count), vertex, &p);
      if (result == GmResult::Failed)
         return result;
      if (result == GmResult::Compiled) {
         if (p.vertex != unsigned(vertex) || !p.code_bytes || (p.code_bytes & 63) ||
             p.code_bytes > sizeof(p.code) || p.gprs < 4 || p.gprs > 255)
            return GmResult::Failed;
         out = p;
      } else {
         p.code_bytes = 0;
      }

      if (!entry)
         entry.reset(new (std::nothrow) Entry);
      if (entry) {
         entry->count = uint32_t(count);
         memcpy(entry->tokens, tokens, count * sizeof(*tokens));
         entry->program = p;
      }
      return result;
   }
};

} // namespace tgd3d
#endif
