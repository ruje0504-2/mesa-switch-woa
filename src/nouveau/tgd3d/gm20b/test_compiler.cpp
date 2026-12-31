/* SPDX-License-Identifier: MIT */
#include "tgd3d_gm20b_shader.h"
#include "fixtures.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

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
   assert(bool(p.images) == bool(p.samplers));
   assert(!vs || !p.images);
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
   auto sample = exercise(tex_ps);
   assert(sample.images == 1 && sample.samplers == 1 && sample.inputs == 1);
   uint32_t other[sizeof(tex_ps) / sizeof(uint32_t)];
   memcpy(other, tex_ps, sizeof(other));
   other[5] = other[26] = 15; // s15
   other[8] = other[24] = 7;  // t7
   auto slots = exercise(other);
   assert(slots.images == (1 << 7) && slots.samplers == (1 << 15));
   for (unsigned word : { 3u, 5u, 6u, 7u, 8u, 9u, 17u, 18u, 23u, 24u, 25u, 26u }) {
      memcpy(other, tex_ps, sizeof(other));
      other[word] ^= 0x800;
      miss(other, other[1], false);
   }

   // Reject unsupported flags, extensions, masks and undeclared in-range
   // handles without leaving partial output in the caller's program.
   auto reject_sample = [&](unsigned word, uint32_t value) {
      memcpy(other, tex_ps, sizeof(other));
      other[word] = value;
      miss(other, other[1], false);
   };
   reject_sample(16, tex_ps[16] | (1u << 13)); // sample_sat
   reject_sample(17, 0x80000201u);              // sample offset
   reject_sample(19, 0x00102032u);              // partial result
   reject_sample(24, 1);                        // t1, only t0 declared
   reject_sample(26, 1);                        // s1, only s0 declared
   reject_sample(24, 16);                       // outside the direct image table
   reject_sample(26, 16);                       // outside the sampler table

   // SM4, window-space xy and an unextended sample.
   static const uint32_t screen[] = {
      0x00000040u, 26, 0x0300005au, 0x00106000u, 0,
      0x04001858u, 0x00107000u, 0, 0x5555,
      0x04002064u, 0x00101032u, 0, 1,
      0x03000065u, 0x001020f2u, 0,
      0x09000045u, 0x001020f2u, 0, 0x00101046u, 0, 0x00107e46u, 0, 0x00106000u, 0,
      0x0100003eu
   };
   auto xy = exercise(screen);
   assert(xy.inputs == 1 && xy.position == 1 && xy.input_mask[0] == 3 && xy.images == 1);
   assert((xy.sph[5] >> 28 & 3) == 3);
   uint32_t copy[sizeof(cb_ps)/sizeof(*cb_ps)];
   memcpy(copy, cb_ps, sizeof(cb_ps));
   copy[5] = 14; /* binding out of range */
   miss(copy, cb_ps[1], false);
   memcpy(copy, cb_ps, sizeof(cb_ps));
   copy[cb_ps[1]-2] = 1; /* b0 contains only vector zero */
   miss(copy, cb_ps[1], false);
   puts("PASS GM20B DXBC input, reflection, limits, fallbacks");
}
