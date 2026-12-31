/* SPDX-License-Identifier: MIT */
#include "tgd3d_gm20b_shader.h"
#include "fixtures.h"

#include <cassert>
#include <cstdio>
#include <cstring>

static void miss(const uint32_t *tokens, uint32_t n, bool vs)
{
   tgd3d_gm20b_program p, before;
   memset(&p, 0xa5, sizeof(p));
   memcpy(&before, &p, sizeof(p));
   assert(!tgd3d_gm20b_compile_dxbc(tokens, n, vs, &p));
   assert(!memcmp(&p, &before, sizeof(p)));
}

template<size_t N>
static tgd3d_gm20b_program exercise(const uint32_t (&tokens)[N])
{
   const bool vs = (tokens[0] >> 16) != 0;
   assert(tokens[1] == N);
   miss(nullptr, N, vs);
   miss(tokens, N, !vs);
   uint32_t cut[N];
   memcpy(cut, tokens, sizeof(cut));
   for (uint32_t n = 0; n < N; ++n) {
      cut[1] = n;
      miss(cut, n, vs);
   }
   tgd3d_gm20b_program p{};
   assert(tgd3d_gm20b_compile_dxbc(tokens, N, vs, &p));
   assert(p.vertex == unsigned(vs) && p.instructions && p.gprs >= 4 && p.gprs <= 255);
   assert(p.code_bytes && !(p.code_bytes % 64) && p.code_bytes <= sizeof(p.code));
   assert(p.sph[0] == (vs ? 0x00060461u : 0x00065462u));
   assert(!p.reserved);
   return p;
}

int main()
{
   auto v = exercise(rect_vs);
   assert(!v.inputs && v.vertex_id == 1 && v.position == 1 && v.output_mask[0] == 15);
   auto p = exercise(rect_ps);
   assert(!p.inputs && p.outputs == 1 && p.output_mask[0] == 15 && p.sph[18] == 15);
   auto c = exercise(cb_ps);
   assert(c.cb_vectors[0] == 1 && c.inputs == 1 && c.input_mask[0] == 15);
   assert(exercise(cb13_3).cb_vectors[13] == 4);
   auto uv = exercise(uv_vs);
   assert(uv.vertex && uv.output_mask[1] == 3);
   miss(tex_ps, tex_ps[1], false);
   uint32_t copy[sizeof(cb_ps)/sizeof(*cb_ps)];
   memcpy(copy, cb_ps, sizeof(cb_ps));
   copy[5] = 14; /* binding out of range */
   miss(copy, cb_ps[1], false);
   memcpy(copy, cb_ps, sizeof(cb_ps));
   copy[cb_ps[1]-2] = 1; /* b0 contains only vector zero */
   miss(copy, cb_ps[1], false);
   puts("PASS GM20B DXBC input, reflection, limits, fallbacks");
}
