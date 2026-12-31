/* SPDX-License-Identifier: MIT */
#include "cache.h"
#include <cassert>
#include <cstdio>
using namespace tgd3d;

int main()
{
   GmCache cache;
   unsigned calls = 0;
   auto fake = [&](const uint32_t *words, uint32_t count, bool vs, tgd3d_gm20b_program *out) {
      ++calls;
      assert(count == 3 && vs);
      switch (words[2]) {
      case 0: return GmResult::Failed;
      case 1: return GmResult::Unsupported;
      case 2: return GmResult::Compiled; // No code.
      default: break;
      }
      out->gprs = 4;
      out->vertex = 1;
      out->code_bytes = 64;
      out->code[0] = words[2];
      return GmResult::Compiled;
   };
   uint32_t words[] = {0x10050u, 3, 3};
   tgd3d_gm20b_program p{};
   auto test = [&](uint32_t arg, GmResult status, unsigned expected) {
      words[2] = arg;
      p.code[0] = 0;
      assert(cache.get(words, 3, true, p, fake) == status);
      assert(calls == expected);
      assert(p.code[0] == (status == GmResult::Cached || status == GmResult::Compiled ? arg : 0));
   };
   assert(cache.get(nullptr, 3, true, p, fake) == GmResult::Unsupported);
   assert(cache.get(words, 257, true, p, fake) == GmResult::Unsupported);
   assert(cache.get(words, 3, false, p, fake) == GmResult::Unsupported);
   assert(cache.get(words, 2, true, p, fake) == GmResult::Unsupported);
   test(3, GmResult::Compiled, 1);
   test(3, GmResult::Cached, 1);
   test(131, GmResult::Compiled, 2); /* Same cache bucket. */
   test(3, GmResult::Compiled, 3);
   test(1, GmResult::Unsupported, 4);
   test(1, GmResult::Unsupported, 4);
   test(0, GmResult::Failed, 5);
   test(0, GmResult::Failed, 6);
   test(2, GmResult::Failed, 7);
   test(2, GmResult::Failed, 8);
   test(3, GmResult::Cached, 8);
   puts("PASS GM20B program cache");
}
