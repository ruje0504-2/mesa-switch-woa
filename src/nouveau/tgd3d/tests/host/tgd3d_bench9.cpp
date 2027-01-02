/* SPDX-License-Identifier: MIT
 *
 * CPU cost of the Direct3D 9 path: device function table -> tgd3d -> NVK, all
 * of it the production code of one tree.
 *
 * Usage: tgd3d-bench9 <libvulkan_nouveau.so> [case] [--calls]
 * host_bench.h says what the numbers are and what they are not.
 */
#include "host_bench.h"
#include "host_d3d9.h"

#include <deque>

using namespace host;

namespace {

enum : unsigned {
   TARGETS = 2, TEXTURES = 32, MESHES = 32, SHADERS = 8, FRAMES = 3, QUERIES = 64,
   BATCH = 24,                     /* vertices an append adds */
   RING_VERTICES = 40000, RING_INDICES = 60000, SMALL_VERTICES = 170,
   PIECES = 256, PIECE = 256,      /* meshes in one pair of buffers, and the vertices of each */
};

/* The objects of a small game of the time: textured meshes, geometry which is
 * streamed through dynamic buffers, and shaders with their constants. */
struct Scene : Device9 {
   HANDLE colors[TARGETS], depth, textures[TEXTURES];
   HANDLE vertices[MESHES], mesh_indices[MESHES], big_vertices;
   HANDLE ring, ring_indices, small;
   HANDLE decl, vs[SHADERS], ps[SHADERS], queries[FRAMES][QUERIES];
   std::vector<Vertex9> batch;
   std::vector<uint16_t> batch_indices;
   unsigned ring_at = 0, index_at = 0, frame = 0, salt = SHADERS;
   HANDLE newest[2] = {};
   HANDLE pictures[2], translucent, painted, video, system; /* render targets to sample, a picture which the CPU changes */
   std::vector<UINT> image = std::vector<UINT>(256 * 256 * 2, 0x80402010);
   std::deque<HANDLE> level;                     /* what an application loads and drops at once */
   HANDLE pool = nullptr, pool_indices = nullptr; /* the geometry of a whole level */
   std::vector<Vertex9> geometry;

   explicit Scene(Adapter &adapter) : Device9(adapter)
   {
      for (auto &c : colors) c = surface(1280, 720, D3DDDIFMT_X8R8G8B8, true);
      depth = surface(1280, 720, D3DDDIFMT_D24S8, false);
      std::vector<UINT> texels(64 * 64, 0x80402010);
      for (auto &t : textures) t = texture(64, 64, 7, D3DDDIFMT_A8R8G8B8, texels.data());
      const std::vector<Vertex9> mesh(1024, Vertex9{1, 2, 3, 0xffffffff, 0, 0});
      std::vector<uint16_t> order(3072);
      for (size_t i = 0; i < order.size(); i++) order[i] = i % 24;
      for (unsigned i = 0; i < MESHES; i++) {
         vertices[i] = vertex_buffer(mesh.size() * sizeof(Vertex9), false, mesh.data());
         mesh_indices[i] = index_buffer(order.size() * 2, false, order.data());
      }
      big_vertices = vertex_buffer(1 << 20, false);
      ring = vertex_buffer(RING_VERTICES * sizeof(Vertex9), true);
      ring_indices = index_buffer(RING_INDICES * 2, true);
      small = vertex_buffer(SMALL_VERTICES * sizeof(Vertex9), true);
      decl = declaration({{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
                          {0, 12, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
                          {0, 16, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0}});
      for (unsigned i = 0; i < SHADERS; i++) {
         vs[i] = vertex_shader(assemble9_vertex({16, 0, i}));
         ps[i] = pixel_shader(assemble9_pixel({4, 2, i}));
      }
      for (auto &row : queries)
         for (auto &q : row) q = occlusion_query();
      for (auto &p : pictures) p = target_texture(640, 360, D3DDDIFMT_X8R8G8B8);
      translucent = target_texture(640, 360, D3DDDIFMT_A8R8G8B8);
      painted = texture(256, 256, 1, D3DDDIFMT_A8R8G8B8, image.data());
      video = texture(256, 256, 9, D3DDDIFMT_A8R8G8B8, image.data());
      system = system_texture(256, 256, 9, D3DDDIFMT_A8R8G8B8, image.data());
      batch.assign(BATCH, Vertex9{4, 5, 6, 0xff00ff00, 1, 1});
      for (unsigned i = 0; i < 36; i++) batch_indices.push_back(i % BATCH);
   }

   void destroy(HANDLE resource) { check(ddi.pfnDestroyResource(handle, resource), "DestroyResource"); }
   void mesh(unsigned i)
   {
      stream(0, vertices[i % MESHES], 0, sizeof(Vertex9));
      indices(mesh_indices[i % MESHES]);
   }
   void shaders(unsigned i)
   {
      check(ddi.pfnSetVertexShaderFunc(handle, vs[i % SHADERS]), "SetVertexShaderFunc");
      check(ddi.pfnSetPixelShader(handle, ps[i % SHADERS]), "SetPixelShader");
   }
   /* Two which nobody has seen before, in place of the previous ones. */
   void new_shaders()
   {
      const HANDLE old[2] = {newest[0], newest[1]};
      newest[0] = vertex_shader(assemble9_vertex({16, 0, ++salt}));
      newest[1] = pixel_shader(assemble9_pixel({4, 2, salt}));
      check(ddi.pfnSetVertexShaderFunc(handle, newest[0]), "SetVertexShaderFunc");
      check(ddi.pfnSetPixelShader(handle, newest[1]), "SetPixelShader");
      if (!old[0]) return;
      check(ddi.pfnDeleteVertexShaderFunc(handle, old[0]), "DeleteVertexShaderFunc");
      check(ddi.pfnDeletePixelShader(handle, old[1]), "DeletePixelShader");
   }
   void matrix(unsigned i)
   {
      const float value = i + 1;
      const float m[16] = {value, 0, 0, 0, 0, value, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
      vs_constants(0, 4, m);
   }
   void clear_part(const RECT &rect, UINT color)
   {
      const D3DDDIARG_CLEAR d = {D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, color, 1.0f, 0};
      check(without_late(ddi.pfnClear(handle, &d, 1, &rect)), "Clear");
   }
   void draw_mesh() { draw_indexed(0, 0, 24, 0, 12); }

   /* Three quarters of the meshes are in view, in an order of their own. */
   static unsigned piece(unsigned i) { return i * 76 % PIECES / 4 * 4 + i % 3; }
   void draw_piece(unsigned i)
   {
      const unsigned n = piece(i);
      if (!i) { stream(0, pool, 0, sizeof(Vertex9)); indices(pool_indices); }
      draw_indexed(n * PIECE, 0, PIECE, n * PIECE, PIECE / 3);
   }
   void write_pieces(unsigned first, unsigned count, Lock how)
   {
      const UINT bytes = count * PIECE * sizeof(Vertex9);
      memcpy(lock(pool, first * PIECE * sizeof(Vertex9), bytes, how), geometry.data(), bytes);
      unlock(pool);
   }
   /* As games find out what is hidden: a count for each of some objects, and
    * a look at the one of an earlier frame. The last one ends the frame. */
   void count(unsigned i)
   {
      const HANDLE q = queries[frame % FRAMES][i % QUERIES];
      UINT samples;
      result(q, &samples);
      issue(q, true);
      draw_mesh();
      issue(q, false);
      if (i % QUERIES == QUERIES - 1) { flush(); frame++; }
   }

   /* Streamed geometry: append without overwriting, start over when full. */
   unsigned append_vertices()
   {
      const bool wrap = ring_at + BATCH > RING_VERTICES;
      if (wrap) ring_at = 0;
      const unsigned first = ring_at;
      memcpy(lock(ring, first * sizeof(Vertex9), BATCH * sizeof(Vertex9), wrap ? Discard : NoOverwrite), batch.data(),
             BATCH * sizeof(Vertex9));
      unlock(ring);
      ring_at += BATCH;
      return first;
   }
   unsigned append_indices()
   {
      const bool wrap = index_at + 36 > RING_INDICES;
      if (wrap) index_at = 0;
      const unsigned first = index_at;
      memcpy(lock(ring_indices, first * 2, 36 * 2, wrap ? Discard : NoOverwrite), batch_indices.data(), 36 * 2);
      unlock(ring_indices);
      index_at += 36;
      return first;
   }

   void begin()
   {
      target(colors[0], depth);
      viewport(1280, 720);
      clear(0xff000000, true);
      check(ddi.pfnSetVertexShaderDecl(handle, decl), "SetVertexShaderDecl");
      shaders(0);
      mesh(0);
      for (unsigned i = 0; i < 2; i++) bind_texture(i, textures[i]);
      state(D3DRS_ALPHABLENDENABLE, FALSE);
      state(D3DRS_ALPHATESTENABLE, FALSE);
      state(D3DRS_ZWRITEENABLE, TRUE);
      state(D3DRS_CULLMODE, D3DCULL_CCW);
      state(D3DRS_SCISSORTESTENABLE, FALSE);
      const float ones[64] = {1, 1, 1, 1, 1, 1, 1, 1};
      vs_constants(0, 16, ones);
      ps_constants(0, 4, ones);
      draw_mesh();
   }
   void end() { flush(); }
   void prepare(const char *name)
   {
      if (!strcmp(name, "9_query"))
         hooks.accepted = [this](uint64_t) { answer_queries(state(), 0); };
      else
         hooks.accepted = nullptr;
      if (!strcmp(name, "9_new_texture_2000") && level.empty())
         for (unsigned i = 0; i < 2000; i++) level.push_back(texture(4, 4, 1, D3DDDIFMT_A8R8G8B8, image.data()));
      if (!strncmp(name, "9_pool", 6) && !pool) {
         geometry.assign(PIECES * PIECE, Vertex9{1, 2, 3, 0xffffffff, 0, 0});
         std::vector<uint16_t> order(PIECES * PIECE);
         for (size_t i = 0; i < order.size(); i++) order[i] = i % PIECE;
         pool = vertex_buffer(geometry.size() * sizeof(Vertex9), true, geometry.data());
         pool_indices = index_buffer(order.size() * 2, false, order.data());
      }
   }
};

const BenchCase<Scene> cases[] = {
   {"9_draw", [](Scene &s, unsigned) { s.draw_mesh(); }, 1000, "nothing changes"},
   {"9_matrix", [](Scene &s, unsigned i) { s.matrix(i); s.draw_mesh(); }, 1000, "four vertex shader constants"},
   {"9_constants", [](Scene &s, unsigned i) {
       const float v[32] = {float(i), 1, 2, 3};
       s.vs_constants(4, 8, v); s.ps_constants(0, 2, v); s.draw_mesh(); }, 1000, "eight vertex and two pixel constants"},
   {"9_constants_same", [](Scene &s, unsigned) {
       const float v[32] = {7, 1, 2, 3};
       s.vs_constants(4, 8, v); s.ps_constants(0, 2, v); s.draw_mesh(); }, 1000, "the same constants again"},
   {"9_texture", [](Scene &s, unsigned i) { s.bind_texture(0, s.textures[i % TEXTURES]); s.draw_mesh(); }, 1000,
    "another texture"},
   {"9_filter", [](Scene &s, unsigned i) {
       s.stage(0, D3DDDITSS_MIPFILTER, i & 1 ? D3DTEXF_LINEAR : D3DTEXF_POINT); s.draw_mesh(); }, 1000, "another texture filter"},
   {"9_blend", [](Scene &s, unsigned i) {
       s.state(D3DRS_ALPHABLENDENABLE, i & 1);
       s.state(D3DRS_SRCBLEND, i & 1 ? D3DBLEND_SRCALPHA : D3DBLEND_ONE);
       s.state(D3DRS_DESTBLEND, i & 1 ? D3DBLEND_INVSRCALPHA : D3DBLEND_ZERO);
       s.draw_mesh(); }, 1000, "blending on and off"},
   {"9_depth", [](Scene &s, unsigned i) { s.state(D3DRS_ZWRITEENABLE, i & 1); s.draw_mesh(); }, 1000, "depth writes on and off"},
   {"9_cull", [](Scene &s, unsigned i) { s.state(D3DRS_CULLMODE, 1 + i % 3); s.draw_mesh(); }, 1000, "another cull mode"},
   {"9_alpha_test", [](Scene &s, unsigned i) {
       s.state(D3DRS_ALPHATESTENABLE, i & 1); s.state(D3DRS_ALPHAFUNC, D3DCMP_GREATER); s.state(D3DRS_ALPHAREF, 128);
       s.draw_mesh(); }, 1000, "alpha test on and off"},
   {"9_states_same", [](Scene &s, unsigned) {
       s.state(D3DRS_ALPHABLENDENABLE, FALSE); s.state(D3DRS_ZWRITEENABLE, TRUE); s.state(D3DRS_CULLMODE, D3DCULL_CCW);
       s.state(D3DRS_ZENABLE, TRUE); s.state(D3DRS_ALPHATESTENABLE, FALSE); s.state(D3DRS_SCISSORTESTENABLE, FALSE);
       s.stage(0, D3DDDITSS_ADDRESSU, D3DTADDRESS_WRAP); s.bind_texture(0, s.textures[0]);
       s.draw_mesh(); }, 1000, "eight states set to what they are"},
   {"9_viewport", [](Scene &s, unsigned i) { s.viewport(1280, 720 - i % 2 * 100); s.draw_mesh(); }, 1000, "another viewport"},
   {"9_scissor", [](Scene &s, unsigned i) {
       s.state(D3DRS_SCISSORTESTENABLE, TRUE); s.scissor(i % 64, 0, 640, 480); s.draw_mesh(); }, 1000, "another scissor rectangle"},
   {"9_query", [](Scene &s, unsigned i) { s.count(i); }, 1024,
    "a count of the samples which pass, 64 for a submission, and a look at an earlier one"},
   {"9_mesh", [](Scene &s, unsigned i) { s.mesh(i); s.draw_mesh(); }, 1000, "another vertex and index buffer"},
   {"9_mesh_part", [](Scene &s, unsigned i) { s.draw_indexed(i % 32 * 24, 0, 24, i % 32 * 36, 12); }, 1000,
    "another part of the same buffers"},
   {"9_pool", [](Scene &s, unsigned i) { s.draw_piece(i); }, 1000, "one of 192 meshes in the same buffers"},
   {"9_pool_changed", [](Scene &s, unsigned i) {
       if (i == 500) s.write_pieces(Scene::piece(i), 1, Device9::Plain);
       s.draw_piece(i); }, 1000, "the same, one of them changes once in 1000 draws"},
   {"9_pool_written", [](Scene &s, unsigned i) {
       if (i % 50 == 0) s.write_pieces(Scene::piece(i), 1, Device9::Plain);
       s.draw_piece(i); }, 1000, "the same, one changes in every 50 draws"},
   {"9_pool_filled", [](Scene &s, unsigned i) {
       if (!i) s.write_pieces(0, PIECES, Device9::Discard);
       s.draw_piece(i); }, 1000, "the same, all of them are replaced once in 1000 draws"},
   {"9_append", [](Scene &s, unsigned) {
       const unsigned first = s.append_vertices();
       s.stream(0, s.ring, 0, sizeof(Vertex9)); s.draw(first, BATCH / 3); }, 1000,
    "append 24 vertices to a 1 MB dynamic buffer"},
   {"9_append_indexed", [](Scene &s, unsigned) {
       const unsigned base = s.append_vertices(), first = s.append_indices();
       s.stream(0, s.ring, 0, sizeof(Vertex9)); s.indices(s.ring_indices); s.draw_indexed(base, 0, BATCH, first, 12); }, 1000,
    "the same with 36 indices"},
   {"9_discard", [](Scene &s, unsigned) {
       memcpy(s.lock(s.small, 0, 0, Device9::Discard), s.batch.data(), BATCH * sizeof(Vertex9));
       s.unlock(s.small);
       s.stream(0, s.small, 0, sizeof(Vertex9)); s.draw(0, BATCH / 3); }, 1000, "discard a 4 KB dynamic buffer"},
   {"9_rewrite", [](Scene &s, unsigned i) {
       const UINT offset = i % 1024 * 768;
       memcpy(s.lock(s.big_vertices, offset, 576, Device9::Plain), s.batch.data(), 576);
       s.unlock(s.big_vertices);
       s.stream(0, s.big_vertices, offset, sizeof(Vertex9)); s.draw(0, BATCH / 3); }, 1000,
    "change 24 vertices of a 1 MB static buffer"},
   {"9_draw_up", [](Scene &s, unsigned) {
       const D3DDDIARG_SETSTREAMSOURCEUM u = {0, sizeof(Vertex9)};
       s.check(s.ddi.pfnSetStreamSourceUm(s.handle, &u, s.batch.data()), "SetStreamSourceUm");
       const D3DDDIARG_DRAWPRIMITIVE2 d = {D3DPT_TRIANGLELIST, 0, BATCH / 3};
       s.check(s.ddi.pfnDrawPrimitive2(s.handle, &d), "DrawPrimitive2"); }, 1000, "24 vertices from user memory"},
   {"9_draw_indexed_up", [](Scene &s, unsigned) {
       const D3DDDIARG_SETSTREAMSOURCEUM u = {0, sizeof(Vertex9)};
       s.check(s.ddi.pfnSetStreamSourceUm(s.handle, &u, s.batch.data()), "SetStreamSourceUm");
       const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 d = {D3DPT_TRIANGLELIST, 0, 0, BATCH, 0, 12};
       s.check(s.ddi.pfnDrawIndexedPrimitive2(s.handle, &d, 2, s.batch_indices.data(), nullptr), "DrawIndexedPrimitive2"); }, 1000,
    "24 vertices and 36 indices from user memory"},
   {"9_shader", [](Scene &s, unsigned i) { s.shaders(i); s.draw_mesh(); }, 1000, "another vertex and pixel shader"},
   {"9_new_shaders", [](Scene &s, unsigned) { s.new_shaders(); s.draw_mesh(); }, 16,
    "create a vertex and a pixel shader and use them"},
   {"9_fixed", [](Scene &s, unsigned) {
       s.check(s.ddi.pfnSetPixelShader(s.handle, nullptr), "SetPixelShader"); s.draw_mesh(); }, 1000,
    "fixed-function pixel stages, nothing changes"},
   {"9_fixed_stage", [](Scene &s, unsigned i) {
       s.check(s.ddi.pfnSetPixelShader(s.handle, nullptr), "SetPixelShader");
       s.stage(0, D3DDDITSS_COLOROP, i & 1 ? D3DTOP_MODULATE : D3DTOP_SELECTARG1); s.draw_mesh(); }, 1000,
    "another fixed-function combiner"},
   {"9_material", [](Scene &s, unsigned i) {
       /* What a game does per object, with materials in runs of 4 */
       s.matrix(i);
       if (i % 4 == 0) {
          const float v[4] = {float(i), 1, 2, 3};
          s.ps_constants(0, 1, v);
          s.bind_texture(0, s.textures[i / 4 % TEXTURES]);
          s.bind_texture(1, s.textures[(i / 4 + 1) % TEXTURES]);
          s.state(D3DRS_ALPHABLENDENABLE, i / 16 % 2);
          s.state(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
          s.state(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
          s.state(D3DRS_CULLMODE, i / 32 % 2 ? D3DCULL_NONE : D3DCULL_CCW);
       }
       if (i % 2 == 0) s.mesh(i / 2);
       if (i % 16 == 0) s.shaders(i / 16);
       s.draw_mesh(); }, 1000, "a typical mixture"},
   {"9_target", [](Scene &s, unsigned i) {
       s.target(s.colors[i % TARGETS], s.depth); s.viewport(1280, 720); s.draw_mesh(); }, 200, "another render target"},
   {"9_picture", [](Scene &s, unsigned i) {
       s.target(s.pictures[i & 1], nullptr); s.viewport(640, 360); s.bind_texture(0, s.pictures[~i & 1]); s.draw_mesh(); }, 200,
    "draw into a texture which the next draw samples, as post-processing does"},
   {"9_clear", [](Scene &s, unsigned i) { s.clear(i, true); s.draw_mesh(); }, 200, "clear color and depth, then a draw"},
   {"9_clear_part", [](Scene &s, unsigned i) {
       const LONG x = i % 16 * 32; s.clear_part({x, 0, x + 32, 32}, i); s.draw_mesh(); }, 200, "clear a part of color and depth"},
   {"9_fill", [](Scene &s, unsigned i) {
       const LONG x = i % 16 * 32; s.fill(s.colors[0], {x, 0, x + 32, 32}, i); s.draw_mesh(); }, 200, "fill a part of the target"},
   {"9_copy", [](Scene &s, unsigned) { s.stretch(s.pictures[0], s.pictures[1], {0, 0, 640, 360}); s.draw_mesh(); }, 200,
    "copy one render target to another"},
   {"9_copy_alpha", [](Scene &s, unsigned) { s.stretch(s.translucent, s.pictures[1], {0, 0, 640, 360}); s.draw_mesh(); }, 200,
    "copy a render target without alpha to one which has it"},
   {"9_paint", [](Scene &s, unsigned i) {
       const LONG x = i % 8 * 32, y = i / 8 % 8 * 32;
       UINT pitch;
       auto *to = static_cast<uint8_t *>(s.lock_texture(s.painted, {x, y, x + 32, y + 32}, &pitch));
       for (unsigned row = 0; row < 32; row++) memcpy(to + row * pitch, s.image.data(), 32 * 4);
       s.unlock(s.painted); s.bind_texture(0, s.painted); s.draw_mesh(); }, 200,
    "change 32 x 32 texels of a texture and draw with it"},
   {"9_update_texture", [](Scene &s, unsigned) {
       s.update_texture(s.video, s.system, {0, 0, 256, 256}); s.bind_texture(0, s.video); s.draw_mesh(); }, 64,
    "replace all nine levels of a texture and draw with it"},
   {"9_points", [](Scene &s, unsigned) {
       s.user_stream(0, s.batch.data(), sizeof(Vertex9));
       const D3DDDIARG_DRAWPRIMITIVE2 d = {D3DPT_POINTLIST, 0, BATCH};
       s.check(s.ddi.pfnDrawPrimitive2(s.handle, &d), "DrawPrimitive2"); }, 1000, "24 points from user memory"},
   {"9_lines", [](Scene &s, unsigned) {
       s.user_stream(0, s.batch.data(), sizeof(Vertex9));
       const D3DDDIARG_DRAWPRIMITIVE2 d = {D3DPT_LINELIST, 0, BATCH / 2};
       s.check(s.ddi.pfnDrawPrimitive2(s.handle, &d), "DrawPrimitive2"); }, 1000, "12 lines from user memory"},
   {"9_new_texture", [](Scene &s, unsigned) {
       const HANDLE t = s.texture(64, 64, 1, D3DDDIFMT_A8R8G8B8, s.image.data());
       s.bind_texture(0, t); s.draw_mesh(); s.destroy(t); }, 100, "create, use and destroy a texture"},
   {"9_new_texture_2000", [](Scene &s, unsigned) {
       s.level.push_back(s.texture(4, 4, 1, D3DDDIFMT_A8R8G8B8, s.image.data()));
       s.destroy(s.level.front()); s.level.pop_front(); }, 100, "create a texture and destroy the oldest of 2000"},
   {"9_flush", [](Scene &s, unsigned i) { s.matrix(i); s.draw_mesh(); s.flush(); }, 100,
    "four constants, one draw, one submission"},
};

}

int main(int argc, char **argv)
{
   const BenchOptions options(argc, argv);
   host::Adapter adapter;
   {
      Scene scene(adapter);
      bench_run(scene, cases, options);
   }
   return 0;
}
