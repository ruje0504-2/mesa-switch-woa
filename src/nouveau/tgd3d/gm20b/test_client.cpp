/* SPDX-License-Identifier: MIT */
#include "client.h"
#include "cache.h"
#include "fixtures.h"

#include <initializer_list>
#include <cstdio>

using namespace tgd3d;

int main()
{
   tg_worker worker{};
   GmCache cache;
   unsigned requests = 0;
   uint64_t ticks = 0;
   auto compile = [&](const uint32_t *words, uint32_t n, bool, tgd3d_gm20b_program *p) {
      ++requests;
      bool miss = false;
      if (tg_request(&worker, words, n, p, &ticks, &miss))
         return GmResult::Compiled;
      return miss ? GmResult::Unsupported : GmResult::Failed;
   };
   if (!tg_open(&worker)) {
      tg_close(&worker, true);
      std::fprintf(stderr, "Could not start ARM64 compiler\n");
      return 1;
   }
   tgd3d_gm20b_program p{};
   bool valid = true;
   for (auto code : { rect_vs, rect_ps, cb_ps, cb13_3, uv_vs, tex_ps }) {
      bool vertex = (code[0] >> 16) != 0;
      bool unsupported = code == tex_ps;
      unsigned before = requests;
      auto first = cache.get(code, code[1], vertex, p, compile);
      if (first != (unsupported ? GmResult::Unsupported : GmResult::Compiled)) {
         valid = false;
         break;
      }
      for (unsigned i = 0; i < 64; ++i) {
         auto next = cache.get(code, code[1], vertex, p, compile);
         if (next != (unsupported ? GmResult::Unsupported : GmResult::Cached))
            valid = false;
      }
      if (requests != before + 1) valid = false;
   }
   if (!tg_close(&worker, true)) return 2;
   if (!valid) return 3;
   std::printf("PASS ARM64 compiler requests=%u cache=384 fallback=1\n", requests);
}
