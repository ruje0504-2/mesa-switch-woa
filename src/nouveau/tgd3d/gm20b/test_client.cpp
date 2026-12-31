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
      switch (tg_request(&worker, words, n, p, &ticks)) {
      case TG_ANSWER_PROGRAM: return GmResult::Compiled;
      case TG_ANSWER_UNSUPPORTED: return GmResult::Unsupported;
      default: return GmResult::Failed;
      }
   };
   if (tg_open(&worker) != TG_ANSWER_PROGRAM) {
      tg_close(&worker);
      std::fprintf(stderr, "Could not start ARM64 compiler\n");
      return 1;
   }
   tgd3d_gm20b_program p{};
   bool valid = true;
   uint32_t shadow[sizeof(tex_ps) / sizeof(uint32_t)];
   memcpy(shadow, tex_ps, sizeof(shadow));
   shadow[3] |= 1u << 11; // comparison samplers use the regular path
   for (auto code : { rect_vs, rect_ps, cb_ps, cb13_3, uv_vs, tex_ps, (const uint32_t *)shadow }) {
      bool vertex = (code[0] >> 16) != 0;
      bool unsupported = code == shadow;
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
   HANDLE process;
   if (!DuplicateHandle(GetCurrentProcess(), worker.process, GetCurrentProcess(), &process, SYNCHRONIZE, FALSE, 0))
      return 2;
   tg_close(&worker);
   const bool ended = WaitForSingleObject(process, 2500) == WAIT_OBJECT_0;
   CloseHandle(process);
   if (!ended) return 2;
   if (!valid) return 3;
   std::printf("PASS ARM64 compiler requests=%u cache=448 fallback=1\n", requests);
}
