/* SPDX-License-Identifier: MIT */
#include "tgd3d_gm20b_shader.h"
#include "fixtures.h"
#include "test_folding.h"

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
   // Exercise the exact pixel programs used in the hardware readback test.
   // These assertions cover acceptance and linkage, not GPU arithmetic.
   for (const auto &pixel : {exercise(folding_ps), exercise(strict_ps),
                             exercise(constants_ps), exercise(constant_input_ps),
                             exercise(range_ps)}) {
      assert(pixel.inputs == 2 && pixel.input_mask[1] == 3);
      assert(pixel.outputs == 1 && pixel.output_mask[0] == 15);
      assert(!pixel.images && !pixel.samplers);
   }
   // VS with SV_VertexID, one integer input, b0 and two dynamically
   // indexed buffers. b2[1+vertex_id] is the triangle position, b13[r0.x]
   // the color. The address for the latter adds the input to b0[0].x.
   uint32_t cb_vs[] = {
      0x00010040u, 0x0000003cu,
      0x04000059u, 0x00208e46u, 0, 1,
      0x04000859u, 0x00208e46u, 2, 4,
      0x04000859u, 0x00208e46u, 13, 0x00000010u,
      0x04000060u, 0x00101012u, 0, 6,
      0x0300005fu, 0x00101012u, 1,
      0x04000067u, 0x001020f2u, 0, 1,
      0x03000065u, 0x001020f2u, 1,
      0x02000068u, 1,
      0x08000036u, 0x001020f2u, 0, 0x06208e46u, 2, 1, 0x0010100au, 0,
      0x0800001eu, 0x00100012u, 0, 0x0020800au, 0, 0, 0x0010100au, 1,
      0x07000036u, 0x00102072u, 1, 0x04208e46u, 13, 0x0010000au, 0,
      0x0600002bu, 0x00102082u, 1, 0x0020801au, 0, 0,
      0x0100003eu,
   };
   auto dynamic = exercise(cb_vs);
   assert(dynamic.vertex_id == 1 && dynamic.input_mask[1] == 1);
   assert(dynamic.cb_vectors[0] == 1 && dynamic.cb_vectors[2] == 4 && dynamic.cb_vectors[13] == 16);
   auto reject_cb = [&](unsigned i, unsigned change) {
      auto original = cb_vs[i];
      cb_vs[i] = change;
      miss(cb_vs, cb_vs[1], true);
      cb_vs[i] = original;
   };
   reject_cb(6, 0x04000059u);    // Relative use of a static declaration.
   reject_cb(10, 0x04001059u);   // Unknown access mode.
   reject_cb(12, 14);            // Unknown slot.
   reject_cb(13, 0);
   reject_cb(13, 4097);
   reject_cb(33, 0x02208e46u);   // Immediate64.
   reject_cb(33, 0x06608e46u);   // Non-immediate slot.
   reject_cb(36, 0x0010101au);   // v0.y is not part of SV_VertexID.
   reject_cb(51, 0x0010001au);   // r0.y is not initialized.
   reject_cb(51, 0x00100006u);   // Must select one index lane.
   reject_cb(51, 0x8010000au);   // Extended index.
   reject_cb(52, 1);
   reject_cb(52, UINT32_MAX);
   cb_vs[13] = 4096;
   exercise(cb_vs);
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

   // The same varying must select a different interpolation mode in
   // both TGSI and the two-bit per-component Maxwell pixel input map.
   assert((sample.sph[6] & 255) == 0x0a);
   memcpy(other, tex_ps, sizeof(other));
   other[10] = 0x03002062u; // linear noperspective
   assert((exercise(other).sph[6] & 255) == 0x0f);
   other[12] = other[22] = 15;
   auto sparse = exercise(other);
   assert(sparse.inputs == (1u << 15) && (sparse.sph[9] >> 24) == 0x0f);
   other[10] = 0x03000862u; // nointerpolation
   assert((exercise(other).sph[9] >> 24) == 0x05);
   for (unsigned mode : {0u, 3u, 5u, 6u, 7u, 8u}) {
      other[10] = 0x03000062u | (mode << 11);
      miss(other, other[1], false);
   }

   // Input, output, destination and source use minimum precision.
   uint32_t small[] = {
      0x50, 19, 0x0101086a,
      0x04002062, 0x801010f2, 0x4001, 3,
      0x04000065, 0x801020f2, 0x4001, 0,
      0x07000036, 0x801020f2, 0x4001, 0, 0x80101e46, 0x4001, 3,
      0x0100003e
   };
   for (unsigned prec : {0x4001u, 0x8001u}) {
      small[5] = small[9] = small[13] = prec;
      for (unsigned mod : {0u, 0x40u, 0x80u, 0xc0u}) {
         small[16] = prec | mod;
         auto s = exercise(small);
         assert(s.inputs == 8 && s.input_mask[3] == 15 && s.outputs == 1);
      }
      for (unsigned i : {5u, 9u, 13u, 16u}) {
         for (unsigned bad : {0u, 1u, 0x4002u, 0x4101u, 0x10001u, 0x14001u, 0x80004001u}) {
            small[i] = bad;
            miss(small, small[1], false);
         }
         if (i != 16) {
            small[i] = prec | 0x40;
            miss(small, small[1], false);
         }
         small[i] = prec;
      }
   }
   small[2] = 0x0100086a; // Missing minimum precision permission.
   miss(small, small[1], false);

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
   // Window coordinates can also consume z and the reciprocal of interpolated 1/w.
   // GE and NE produce uint masks even though their sources are float.
   uint32_t ps[] = {
      0x00000050u, 18, 0x0101086au,
      0x04002064u, 0x001010f2u, 0, 1,
      0x03000065u, 0x001020f2u, 0,
      0x0700000eu, 0x001020f2u, 0, 0x00101e46u, 0, 0x0010103au, 0,
      0x0100003eu
   };
   for (uint32_t flags : {0u, 0x800u, 0x10000u, 0x10800u}) {
      ps[2] = 0x0100006au | flags;
      for (unsigned op : {14u, 29u, 57u}) {
         ps[10] = 0x07000000u | op;
         auto result = exercise(ps);
         assert(result.position == 1 && result.input_mask[0] == 15);
         assert((result.sph[5] >> 28) == 15);
         ps[10] |= 1u << 13;
         if (op == 14) exercise(ps);
         else miss(ps, ps[1], false);
      }
   }
   ps[10] = 0x0700000eu;
   for (uint32_t extra : {0x1000u, 0x2000u, 0x4000u, 0x8000u, 0x20000u, 0x80000000u}) {
      ps[2] = 0x0101086au | extra;
      miss(ps, ps[1], false);
   }
   ps[2] = 0x0101086au;
   for (uint32_t mask : {0u, 1u, 3u, 7u, 8u, 14u}) {
      ps[4] = 0x00101002u | (mask << 4);
      miss(ps, ps[1], false);
   }
   ps[4] = 0x00101082u;
   ps[13] = 0x0010103au;
   auto w = exercise(ps);
   assert(w.input_mask[0] == 8 && (w.sph[5] >> 28) == 8);
   ps[4] = 0x00101042u;
   ps[13] = ps[15] = 0x0010102au;
   auto z = exercise(ps);
   assert(z.input_mask[0] == 4 && (z.sph[5] >> 28) == 12);
   ps[4] = 0x00101082u;
   ps[13] = ps[15] = 0x0010103au;
   ps[3] = 0x04002864u; // centroid
   miss(ps, ps[1], false);
   ps[3] = 0x04002064u;
   ps[4] |= 0x80000000u; // extended operand
   miss(ps, ps[1], false);

   // Different source swizzles for xy and zw, then consume the masks.
   const uint32_t compare[] = {
      0x40, 36, 0x04002064, 0x00101032, 0, 1, 0x03000065, 0x001020f2, 0,
      0x02000068, 1,
      0x0700001d, 0x00100032, 0, 0x00101046, 0, 0x4001, 0x41840000,
      0x07000039, 0x001000c2, 0, 0x00101446, 0, 0x00101116, 0,
      0x0a000001, 0x001020f2, 0, 0x00100e46, 0, 0x4002,
      0x3b808081, 0x3b808081, 0x3b808081, 0, 0x0100003e
   };
   assert(exercise(compare).input_mask[0] == 3);

   uint32_t copy[sizeof(cb_ps)/sizeof(*cb_ps)];
   memcpy(copy, cb_ps, sizeof(cb_ps));
   copy[5] = 14; /* binding out of range */
   miss(copy, cb_ps[1], false);
   memcpy(copy, cb_ps, sizeof(cb_ps));
   copy[cb_ps[1]-2] = 1; /* b0 contains only vector zero */
   miss(copy, cb_ps[1], false);
   puts("PASS GM20B DXBC input, reflection, limits, fallbacks");
}
