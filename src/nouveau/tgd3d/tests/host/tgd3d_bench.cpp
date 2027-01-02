/* SPDX-License-Identifier: MIT
 *
 * CPU cost of the Direct3D 11 path: device function table -> tgd3d -> NVK,
 * all of it the production code of one tree.
 *
 * Usage: tgd3d-bench <libvulkan_nouveau.so> [case] [--calls]
 * host_bench.h says what the numbers are and what they are not.
 */
#include "host_bench.h"
#include "host_d3d.h"
#ifdef TGD3D_GM20B_TEST_BACKEND
#include "../../gm20b/tgd3d_gm20b_shader.h"
#include "../../gm20b/fixtures.h"
#endif

using namespace host;
using namespace tgd3d;

namespace {

enum : unsigned { TARGETS = 2, TEXTURES = 32, CONSTANTS = 64, MESHES = 32, SHADERS = 8, STATES = 4, FRAMES = 3, QUERIES = 64 };

/* The objects of a small game: a few materials, meshes and shaders. */
struct Scene : D3D {
   TextureDesc colorDesc, depthDesc, textureDesc;
   Texture color[TARGETS], depth, sampledDepth, textures[TEXTURES];
   RenderTargetView colorView[TARGETS];
   DepthStencilView depthView, readOnlyDepthView;
   ShaderResourceView textureView[TEXTURES], tableView, depthTextureView, bonesView, streamedView, mippedView;
   Texture streamed, mipped, window, portrait; /* the last two are what DXGI puts a picture on */
   TextureDesc mippedDesc;
   SamplerState samplers[2];
   Buffer frameConstants, objectConstants, materialConstants[CONSTANTS], bigConstants, defaultConstants;
   Buffer vertices[MESHES], indices[MESHES], dynamicVertices, dynamicIndices, table, bones;
   ShaderObject vs[SHADERS], ps[SHADERS], bufferPs, newest[2];
   BlendObject blends[STATES];
   DepthObject depths[STATES];
   RasterObject rasters[STATES];
   LayoutObject layouts[3];
   Texture manySamples[2];
   RenderTargetView manySamplesView;
   DepthStencilView manySamplesDepthView;
   uint32_t salt = SHADERS;
   QueryObject queries[FRAMES][QUERIES];
   unsigned frame = 0;
   std::vector<Buffer> idle; /* resources a game keeps but does not use in this frame */
   std::vector<Texture> idleTextures;
   std::vector<ShaderResourceView> idleViews;

   explicit Scene(Device11 &device) : D3D(device)
   {
      colorDesc = {1280, 720, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE};
      depthDesc = {1280, 720, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D10_DDI_BIND_DEPTH_STENCIL};
      textureDesc = {64, 64, 7, 1};
      for (unsigned i = 0; i < TARGETS; i++) {
         color[i] = texture(colorDesc);
         colorView[i] = rtv(color[i], colorDesc);
      }
      depth = texture(depthDesc);
      depthView = dsv(depth, depthDesc);
      TextureDesc both = depthDesc;
      both.format = DXGI_FORMAT_R24G8_TYPELESS;
      both.bind |= D3D10_DDI_BIND_SHADER_RESOURCE;
      sampledDepth = texture(both);
      readOnlyDepthView = dsv(sampledDepth, depthDesc, D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH | D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL);
      both.format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
      depthTextureView = srv(sampledDepth, both);
      for (unsigned i = 0; i < TEXTURES; i++) {
         textures[i] = texture(textureDesc);
         textureView[i] = srv(textures[i], textureDesc);
      }
      samplers[0] = sampler();
      samplers[1] = sampler(1000.0f, D3D10_DDI_FILTER_MIN_MAG_MIP_POINT);
      frameConstants = buffer(1024, D3D10_DDI_BIND_CONSTANT_BUFFER);
      objectConstants = buffer(256, D3D10_DDI_BIND_CONSTANT_BUFFER);
      for (auto &b : materialConstants) b = buffer(256, D3D10_DDI_BIND_CONSTANT_BUFFER);
      bigConstants = buffer(65536, D3D10_DDI_BIND_CONSTANT_BUFFER);
      defaultConstants = buffer(256, D3D10_DDI_BIND_CONSTANT_BUFFER, D3D10_DDI_USAGE_DEFAULT);
      std::vector<float> data(16384, 1.0f);
      for (unsigned i = 0; i < MESHES; i++) {
         vertices[i] = buffer(32768, D3D10_DDI_BIND_VERTEX_BUFFER, D3D10_DDI_USAGE_DEFAULT, data.data());
         indices[i] = buffer(8192, D3D10_DDI_BIND_INDEX_BUFFER, D3D10_DDI_USAGE_DEFAULT, data.data());
      }
      dynamicVertices = buffer(1 << 20, D3D10_DDI_BIND_VERTEX_BUFFER);
      dynamicIndices = buffer(1 << 18, D3D10_DDI_BIND_INDEX_BUFFER);
      table = buffer(65536, D3D10_DDI_BIND_SHADER_RESOURCE);
      tableView = buffer_srv(table, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 4096);
      bones = buffer(4096, D3D10_DDI_BIND_SHADER_RESOURCE);
      bonesView = buffer_srv(bones, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 256);
      TextureDesc dynamic = {64, 64, 1, 1};
      dynamic.usage = D3D10_DDI_USAGE_DYNAMIC;
      streamed = texture(dynamic);
      streamedView = srv(streamed, dynamic);
      mippedDesc = textureDesc;
      mippedDesc.bind |= D3D10_DDI_BIND_RENDER_TARGET;
      mippedDesc.misc = D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP;
      mipped = texture(mippedDesc);
      mippedView = srv(mipped, mippedDesc);
      TextureDesc screen = colorDesc;
      screen.width = 960; screen.height = 540;
      window = texture(screen);
      screen.width = 720; screen.height = 1280;
      portrait = texture(screen);

      ShaderDesc v, p;
      v.constant_buffers = 3;
      v.constant_rows = 16;
      v.inputs = 3;
      p.constant_buffers = 3;
      p.constant_rows = 16;
      p.textures = 15;
      p.samplers = 2;
      for (unsigned i = 0; i < SHADERS; i++) {
         v.salt = p.salt = i;
         vs[i] = shader(STAGE_VS, v);
         ps[i] = shader(STAGE_PS, p);
      }
      p.texel_buffers = 1u << 4;
      bufferPs = shader(STAGE_PS, p);

      blends[0] = blend(false);
      blends[1] = blend(true);
      blends[2] = blend(true, 15, D3D10_DDI_BLEND_ONE);
      blends[3] = blend(false, 7);
      depths[0] = D3D::depth(true, true);
      depths[1] = D3D::depth(true, false);
      depths[2] = D3D::depth(true, false, D3D10_DDI_COMPARISON_EQUAL);
      depths[3] = D3D::depth(false, false);
      rasters[0] = raster(D3D10_DDI_CULL_BACK);
      rasters[1] = raster(D3D10_DDI_CULL_NONE);
      rasters[2] = raster(D3D10_DDI_CULL_FRONT);
      rasters[3] = raster(D3D10_DDI_CULL_BACK, false, 100);
      layouts[0] = layout({{0, 0, DXGI_FORMAT_R32G32B32_FLOAT, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, 0},
                           {0, 12, DXGI_FORMAT_R32G32B32_FLOAT, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, 1},
                           {0, 24, DXGI_FORMAT_R32G32_FLOAT, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, 2}});
      layouts[1] = layout({{0, 0, DXGI_FORMAT_R32G32B32_FLOAT, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, 0},
                           {0, 12, DXGI_FORMAT_R8G8B8A8_UNORM, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, 1},
                           {0, 16, DXGI_FORMAT_R16G16_FLOAT, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, 2}});
      layouts[2] = layout({{0, 0, DXGI_FORMAT_R32G32B32_FLOAT, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, 0},
                           {0, 12, DXGI_FORMAT_R8G8B8A8_UINT, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, 1},
                           {0, 16, DXGI_FORMAT_R16G16_FLOAT, D3D10_DDI_INPUT_PER_VERTEX_DATA, 0, 2}});
      for (auto &row : queries)
         for (auto &q : row) q = query(D3D10DDI_QUERY_OCCLUSION);
      TextureDesc four[2] = {colorDesc, depthDesc};
      four[0].bind = D3D10_DDI_BIND_RENDER_TARGET;
      four[0].samples = four[1].samples = 4;
      for (unsigned i = 0; i < 2; i++) manySamples[i] = texture(four[i]);
      manySamplesView = rtv(manySamples[0], four[0]);
      manySamplesDepthView = dsv(manySamples[1], four[1]);
   }
   /* The runtime destroys every object before the device. */
   ~Scene()
   {
      const auto all = [this](auto destroy, auto &...objects) { (remove(destroy, objects), ...); };
      all(ddi.pfnDestroyQuery, queries);
      all(ddi.pfnDestroyShaderResourceView, textureView, tableView, depthTextureView, bonesView, streamedView, mippedView, idleViews);
      all(ddi.pfnDestroyRenderTargetView, colorView, manySamplesView);
      all(ddi.pfnDestroyDepthStencilView, depthView, readOnlyDepthView, manySamplesDepthView);
      all(ddi.pfnDestroyResource, color, depth, sampledDepth, textures, streamed, mipped, window, portrait, manySamples, idleTextures);
      all(ddi.pfnDestroyResource, frameConstants, objectConstants, materialConstants, bigConstants, defaultConstants, vertices, indices,
          dynamicVertices, dynamicIndices, table, bones, idle);
      all(ddi.pfnDestroySampler, samplers);
      all(ddi.pfnDestroyShader, vs, ps, bufferPs, newest);
      all(ddi.pfnDestroyBlendState, blends);
      all(ddi.pfnDestroyDepthStencilState, depths);
      all(ddi.pfnDestroyRasterizerState, rasters);
      all(ddi.pfnDestroyElementLayout, layouts);
   }

   template<typename Destroy, typename Handle> void remove(Destroy destroy, Object<Handle> &object)
   {
      if (object) destroy(h, object.handle);
   }
   template<typename Destroy, typename List> void remove(Destroy destroy, List &list)
   {
      for (auto &object : list) remove(destroy, object);
   }

   void cb(Stage stage, UINT slot, const Buffer &b, UINT first = 0, UINT count = 4096)
   {
      auto set = stage == STAGE_VS ? ddi.pfnVsSetConstantBuffers : ddi.pfnPsSetConstantBuffers;
      set(h, slot, 1, &b.handle, &first, &count);
   }
   void tex(UINT slot, unsigned i) { ddi.pfnPsSetShaderResources(h, slot, 1, &textureView[i % TEXTURES].handle); }
   void mesh(unsigned i)
   {
      const UINT stride = 32, offset = 0;
      ddi.pfnIaSetVertexBuffers(h, 0, 1, &vertices[i % MESHES].handle, &stride, &offset);
      ddi.pfnIaSetIndexBuffer(h, indices[i % MESHES].handle, DXGI_FORMAT_R16_UINT, 0);
   }
   void targets(unsigned i) { set_target(&colorView[i % TARGETS], &depthView); }
   /* As for soft particles or decals: test against the depth buffer and read
    * it in the pixel shader. */
   void read_depth()
   {
      set_target(&colorView[0], &readOnlyDepthView);
      states(1, 1, 0);
      ddi.pfnPsSetShaderResources(h, 0, 1, &depthTextureView.handle);
   }
   void clear()
   {
      FLOAT c[4] = {0, 0, 0, 1};
      ddi.pfnClearRenderTargetView(h, colorView[0].handle, c);
      ddi.pfnClearDepthStencilView(h, depthView.handle, D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL, 1.0f, 0);
   }
   void clear_parts(unsigned i)
   {
      const FLOAT c[4] = {0, 0, 0, 1};
      const LONG x = i % 16 * 32;
      const RECT parts[2] = {{x, 0, x + 32, 32}, {x, 64, x + 32, 96}};
      ddi.pfnClearView(h, D3D10DDI_HT_RENDERTARGETVIEW, colorView[0].handle.pDrvPrivate, c, parts, 2);
   }
   /* What DXGI asks for to show a picture which has another size than the
    * window, or on a display which has been turned. */
   void blt(const Texture &to, UINT width, UINT height, DXGI_DDI_MODE_ROTATION rotation)
   {
      DXGI_DDI_ARG_BLT args = {};
      args.hDevice = DXGI_DDI_HDEVICE(h.pDrvPrivate);
      args.hSrcResource = DXGI_DDI_HRESOURCE(color[1].handle.pDrvPrivate);
      args.hDstResource = DXGI_DDI_HRESOURCE(to.handle.pDrvPrivate);
      args.DstRight = width; args.DstBottom = height;
      args.Rotate = rotation;
      HOST_CHECK(SUCCEEDED(dev.dxgi.pfnBlt(&args)));
   }
   void states(unsigned blendIndex, unsigned depthIndex, unsigned rasterIndex)
   {
      const FLOAT factor[4] = {1, 1, 1, 1};
      ddi.pfnSetBlendState(h, blends[blendIndex].handle, factor, 0xffffffff);
      ddi.pfnSetDepthStencilState(h, depths[depthIndex].handle, 0);
      ddi.pfnSetRasterizerState(h, rasters[rasterIndex].handle);
   }
   void update(const Buffer &b, UINT bytes, unsigned i)
   {
      auto *p = static_cast<uint32_t *>(map_discard(b));
      for (unsigned w = 0; w < bytes / 4; w += 4) p[w] = i;
      unmap(b);
   }
   void draw() { ddi.pfnDrawIndexed(h, 36, 0, 0); }
   /* Two which nobody has seen before, in place of the previous ones. With
    * bones the vertex shader has their indices for an attribute. */
   void new_shaders(bool bones)
   {
      ShaderDesc v, p;
      v.constant_buffers = p.constant_buffers = 3;
      v.constant_rows = p.constant_rows = 16;
      v.inputs = 3;
      v.types = bones ? 1u << 2 : 0;
      p.textures = 15;
      p.samplers = 2;
      v.salt = p.salt = salt++;
      ShaderObject next[2] = {shader(STAGE_VS, v), shader(STAGE_PS, p)};
      set_vs(next[0]);
      set_ps(next[1]);
      for (unsigned i = 0; i < 2; i++) {
         if (newest[i]) ddi.pfnDestroyShader(h, newest[i].handle);
         newest[i] = std::move(next[i]);
      }
   }
   /* A part of a buffer or texture which earlier draws read. */
   void change(const Buffer &b, UINT offset)
   {
      const uint32_t data[64] = {offset};
      const D3D10_DDI_BOX box = {LONG(offset), 0, 0, LONG(offset + 256), 1, 1};
      ddi.pfnResourceUpdateSubresourceUP(h, b.handle, 0, &box, data, 256, 256, 0);
   }
   void change(const Texture &t, UINT x, UINT y)
   {
      const uint32_t data[256] = {x};
      const D3D10_DDI_BOX box = {LONG(x), LONG(y), 0, LONG(x + 16), LONG(y + 16), 1};
      ddi.pfnResourceUpdateSubresourceUP(h, t.handle, 0, &box, data, 64, 1024, 0);
   }
   /* As games find out what is hidden: a count for each of some objects, and
    * a look at the one of an earlier frame. The last one ends the frame. */
   void count(unsigned i)
   {
      const D3D10DDI_HQUERY q = queries[frame % FRAMES][i % QUERIES].handle;
      UINT64 samples;
      if (frame >= FRAMES)
         ddi.pfnQueryGetData(h, q, &samples, sizeof(samples), D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
      ddi.pfnQueryBegin(h, q);
      draw();
      ddi.pfnQueryEnd(h, q);
      if (i % QUERIES == QUERIES - 1) { end(); frame++; }
   }

   /* State at the start of every pass. */
   void begin()
   {
      targets(0);
      const D3D10_DDI_VIEWPORT viewport = {0, 0, 1280, 720, 0, 1};
      ddi.pfnSetViewports(h, 1, 0, &viewport);
      states(0, 0, 0);
      ddi.pfnIaSetInputLayout(h, layouts[0].handle);
      ddi.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      mesh(0);
      set_vs(vs[0]);
      set_ps(ps[0]);
      cb(STAGE_VS, 0, frameConstants);
      cb(STAGE_VS, 1, objectConstants);
      cb(STAGE_PS, 0, frameConstants);
      cb(STAGE_PS, 1, materialConstants[0]);
      for (unsigned i = 0; i < 4; i++) tex(i, i);
      ddi.pfnPsSetShaderResources(h, 4, 1, &tableView.handle);
      const D3D10DDI_HSAMPLER s[2] = {samplers[0].handle, samplers[1].handle};
      ddi.pfnPsSetSamplers(h, 0, 2, s);
      update(frameConstants, 1024, 0);
      update(objectConstants, 256, 0);
      clear();
      draw();
   }
   void end()
   {
      ddi.pfnFlush(h, 0);
      HOST_CHECK(!dev.errors);
   }
   void prepare(const char *name)
   {
      if (!strcmp(name, "query"))
         hooks.accepted = [this](uint64_t) { answer_queries(dev.state(), 0); };
      else
         hooks.accepted = nullptr;
      if (!strcmp(name, "flush_2000") && idle.empty())
         for (unsigned i = 0; i < 2000; i++) idle.push_back(buffer(256, D3D10_DDI_BIND_VERTEX_BUFFER, D3D10_DDI_USAGE_DEFAULT));
      if (!strcmp(name, "new_texture_2000") && idleTextures.empty())
         for (unsigned i = 0; i < 2000; i++) {
            idleTextures.push_back(texture({4, 4, 1, 1}));
            idleViews.push_back(srv(idleTextures.back(), {4, 4, 1, 1}));
         }
   }
};

#ifdef TGD3D_GM20B_TEST_BACKEND
/* Optional CPU-side adapter exercise, using the real DDI and the model ICD.
 * Count native imports instead of inferring the selected path from timing. */
static void exercise_native(Scene &s)
{
   auto *dev = tgd3d::D(s.h);
   static PFN_nvk_tgd3d_gm20b_shader upload;
   static unsigned attempts, successes;
   static bool reject;
   upload = dev->vk.GmShader.upload;
   std::printf("GM20B negotiated=%u cbSlots=%u bindings=%u\n", upload != nullptr, dev->caps->cbSlots, dev->vk.Binding.owner != nullptr);
   std::fflush(stdout);
   HOST_CHECK(upload && dev->vk.GmShader.owner == dev->vkdev);
   dev->vk.GmShader.upload = [](VkDevice d, const tgd3d_gm20b_program *p, VkShaderEXT *out) VKAPI_CALL -> VkResult {
      ++attempts;
      if (reject) return VK_ERROR_INCOMPATIBLE_SHADER_BINARY_EXT;
      VkResult r = upload(d, p, out);
      if (r == VK_SUCCESS && *out) ++successes;
      return r;
   };
   auto create = [&](bool vs, const UINT *tokens, bool vid, bool input) {
      ShaderObject obj;
      D3D11_1DDIARG_SIGNATURE_ENTRY2 in = {vid ? D3D10_SB_NAME_VERTEX_ID : D3D10_SB_NAME_UNDEFINED, 0,
                                          (BYTE)(vid ? 1 : 15), 0, (UINT)(vid ? 1 : 3), 0};
      D3D11_1DDIARG_SIGNATURE_ENTRY2 out = {vs ? D3D10_SB_NAME_POSITION : D3D10_SB_NAME_UNDEFINED, 0, 15, 0, 3, 0};
      const D3D11_1DDIARG_STAGE_IO_SIGNATURES io = {input ? &in : nullptr, input ? 1u : 0u, &out, 1};
      obj.reset(s.ddi.pfnCalcPrivateShaderSize(s.h, tokens, &io));
      auto fn = vs ? s.ddi.pfnCreateVertexShader : s.ddi.pfnCreatePixelShader;
      fn(s.h, tokens, obj.handle, {obj.memory.get()}, &io);
      HOST_CHECK(!s.dev.errors);
      const Shader *actual = static_cast<Shader *>(obj.handle.pDrvPrivate);
      HOST_CHECK(actual->reflected && actual->variants.size() == 1);
      return obj;
   };
   s.begin();
   auto vs = create(true, rect_vs, true, true);
   auto ps = create(false, rect_ps, false, false);
   auto ps2 = create(false, rect_ps, false, false);
   HOST_CHECK(successes == 3);
   auto *a = static_cast<Shader *>(ps.handle.pDrvPrivate);
   auto *b = static_cast<Shader *>(ps2.handle.pDrvPrivate);
   HOST_CHECK(a->outputRegisters == 1 && !a->variants[0].program &&
              a->variants[0].shader && a->variants[0].shader != b->variants[0].shader);
   auto cb = create(false, cb_ps, false, true);
   HOST_CHECK(successes == 4 && static_cast<Shader *>(cb.handle.pDrvPrivate)->cbMask == 1);
   auto high = create(false, cb13_3, false, true);
   HOST_CHECK(successes == 5 && static_cast<Shader *>(high.handle.pDrvPrivate)->cbMask == 8192);
   // Numeric classes are compiled on demand on the regular path.
   HOST_CHECK(shader_variant(a, 1));
   HOST_CHECK(attempts == 5);
   reject = true;
   auto retry = create(false, rect_ps, false, false);
   reject = false;
   HOST_CHECK(attempts == 6 && successes == 5);
   auto foreign = dev->vk.GmShader.owner;
   dev->vk.GmShader.owner = VK_NULL_HANDLE;
   auto fallback = create(false, rect_ps, false, false);
   dev->vk.GmShader.owner = foreign;
   HOST_CHECK(attempts == 6);
   for (unsigned i = 0; i < 32; ++i) {
      s.set_vs(vs); s.set_ps(i & 1 ? ps : ps2);
      s.ddi.pfnDraw(s.h, 3, 0);
      s.set_vs(s.vs[0]); s.set_ps(s.ps[0]); s.draw();
      s.set_vs(vs); s.set_ps(i & 1 ? retry : fallback); s.ddi.pfnDraw(s.h, 3, 0);
   }
   s.end();
   for (const auto *obj : { &vs, &ps, &ps2, &cb, &high, &retry, &fallback })
      s.ddi.pfnDestroyShader(s.h, obj->handle);
   s.end();
   dev->vk.GmShader.upload = upload;
   HOST_CHECK(!s.dev.errors && successes == 5 && attempts == 6);
   std::printf("PASS DDI native=%u rejected=%u alternating draws=96\n", successes, attempts-successes);
}
#endif

const BenchCase<Scene> cases[] = {
   {"draw", [](Scene &s, unsigned) { s.draw(); }, 1000, "nothing changes"},
   {"desktop_tiles", [](Scene &s, unsigned i) {
       if (i % 40 == 0 || i % 40 == 14 || i % 40 == 28) s.targets(i / 40 + i % 40 / 14);
       if (i % 4 == 0) s.tex(0, i / 4);
       s.ddi.pfnDraw(s.h, 6, 0);
    }, 1000, "40 quad draws in three passes, new source every four draws"},
   {"desktop_layers", [](Scene &s, unsigned i) {
       s.tex(0, i);
       s.ddi.pfnDraw(s.h, 6, 0);
    }, 1000, "quad draws with a different source on each draw"},
   {"draw_plain", [](Scene &s, unsigned i) { s.ddi.pfnDraw(s.h, 6, i % 32); }, 1000,
    "non-indexed, changing first vertex"},
   {"draw_instanced", [](Scene &s, unsigned i) { s.ddi.pfnDrawInstanced(s.h, 6, 3, i % 32, 9); }, 1000,
    "non-indexed with three instances"},
   {"draw_indexed_instanced", [](Scene &s, unsigned i) {
       s.ddi.pfnDrawIndexedInstanced(s.h, 36, 3, i % 32, 2, 9); }, 1000,
    "indexed with three instances"},
   {"draw_mixed", [](Scene &s, unsigned i) {
       if (!(i % 64)) s.mesh(i / 64);
       if (i & 1) s.draw();
       else s.ddi.pfnDraw(s.h, 6, i % 32); }, 8192,
    "alternate indexed and plain draws across push buffer boundaries"},
   {"cb_discard", [](Scene &s, unsigned i) { s.update(s.objectConstants, 256, i); s.draw(); }, 1000,
    "map-discard one 256 byte constant buffer"},
   {"cb_discard2", [](Scene &s, unsigned i) {
       s.update(s.objectConstants, 256, i); s.update(s.materialConstants[0], 256, i); s.draw(); }, 1000,
    "map-discard a vertex and a pixel constant buffer"},
   {"cb_default", [](Scene &s, unsigned i) {
       uint32_t data[64] = {i};
       s.cb(STAGE_VS, 1, s.defaultConstants);
       s.ddi.pfnDefaultConstantBufferUpdateSubresourceUP(s.h, s.defaultConstants.handle, 0, nullptr, data, 256, 256, 0);
       s.draw(); }, 1000, "UpdateSubresource of a default constant buffer"},
   {"cb_switch", [](Scene &s, unsigned i) { s.cb(STAGE_PS, 1, s.materialConstants[i % CONSTANTS]); s.draw(); }, 1000,
    "bind another constant buffer"},
   {"cb_offset", [](Scene &s, unsigned i) { s.cb(STAGE_VS, 1, s.bigConstants, (i % 256) * 16, 16); s.draw(); }, 1000,
    "bind a constant buffer at another offset"},
   {"texture", [](Scene &s, unsigned i) { s.tex(0, i); s.draw(); }, 1000, "bind another texture"},
   {"texture4", [](Scene &s, unsigned i) { for (unsigned t = 0; t < 4; t++) s.tex(t, i * 4 + t); s.draw(); }, 1000,
    "bind four other textures"},
   {"texture_unused", [](Scene &s, unsigned i) { s.tex(9, i); s.draw(); }, 1000, "bind a texture no shader reads"},
   {"mesh", [](Scene &s, unsigned i) { s.mesh(i); s.draw(); }, 1000, "bind another vertex and index buffer"},
   {"mesh_same", [](Scene &s, unsigned) { s.mesh(0); s.draw(); }, 1000, "bind the same vertex and index buffer"},
   {"vb_nooverwrite", [](Scene &s, unsigned i) {
       D3D10DDI_MAPPED_SUBRESOURCE m = {};
       s.ddi.pfnDynamicIABufferMapNoOverwrite(s.h, s.dynamicVertices.handle, 0, D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &m);
       static_cast<uint32_t *>(m.pData)[(i * 128) % (1 << 18)] = i;
       s.ddi.pfnDynamicIABufferUnmap(s.h, s.dynamicVertices.handle, 0);
       const UINT stride = 32, offset = (i * 512) % (1 << 20);
       s.ddi.pfnIaSetVertexBuffers(s.h, 0, 1, &s.dynamicVertices.handle, &stride, &offset);
       s.draw(); }, 1000, "append to a dynamic vertex buffer"},
   {"blend", [](Scene &s, unsigned i) {
       const FLOAT f[4] = {1, 1, 1, 1};
       s.ddi.pfnSetBlendState(s.h, s.blends[i % STATES].handle, f, 0xffffffff); s.draw(); }, 1000, "another blend state"},
   {"depth", [](Scene &s, unsigned i) {
       s.ddi.pfnSetDepthStencilState(s.h, s.depths[i % STATES].handle, 0); s.draw(); }, 1000, "another depth state"},
   {"raster", [](Scene &s, unsigned i) {
       s.ddi.pfnSetRasterizerState(s.h, s.rasters[i % STATES].handle); s.draw(); }, 1000, "another rasterizer state"},
   {"layout", [](Scene &s, unsigned i) {
       s.ddi.pfnIaSetInputLayout(s.h, s.layouts[i % 2].handle); s.draw(); }, 1000, "another input layout"},
   {"shader", [](Scene &s, unsigned i) {
       s.set_vs(s.vs[i % SHADERS]); s.set_ps(s.ps[i % SHADERS]); s.draw(); }, 1000, "another vertex and pixel shader"},
   {"new_shaders", [](Scene &s, unsigned i) {
       if (!i) s.ddi.pfnIaSetInputLayout(s.h, s.layouts[2].handle);
       s.new_shaders(true); s.draw(); }, 16, "create a vertex shader for bones and a pixel shader and use them"},
   {"new_shaders_4x", [](Scene &s, unsigned i) {
       if (!i) s.set_target(&s.manySamplesView, &s.manySamplesDepthView);
       s.new_shaders(false); s.draw(); }, 16, "the same without bones, for a target with four samples"},
   {"viewport", [](Scene &s, unsigned i) {
       const D3D10_DDI_VIEWPORT v = {0, 0, 1280.0f - (i & 1), 720, 0, 1};
       s.ddi.pfnSetViewports(s.h, 1, 0, &v); s.draw(); }, 1000, "another viewport"},
   {"material", [](Scene &s, unsigned i) {
       /* What a forward pass does per object, with materials in runs of 4 */
       s.update(s.objectConstants, 256, i);
       if (i % 4 == 0) {
          s.cb(STAGE_PS, 1, s.materialConstants[(i / 4) % CONSTANTS]);
          for (unsigned t = 0; t < 3; t++) s.tex(t, i + t);
       }
       if (i % 2 == 0) s.mesh(i / 2);
       if (i % 16 == 0) { s.set_vs(s.vs[(i / 16) % SHADERS]); s.set_ps(s.ps[(i / 16) % SHADERS]); }
       if (i % 32 == 0) s.states((i / 32) % 2, (i / 32) % 2, (i / 64) % 2);
       s.draw(); }, 1000, "a typical mixture"},
   {"vb_part", [](Scene &s, unsigned i) { s.change(s.vertices[0], i % 32 * 256); s.draw(); }, 200,
    "change 256 bytes of a 32 KB vertex buffer"},
   {"vb_parts", [](Scene &s, unsigned i) {
       for (unsigned n = 0; n < 8; n++) s.change(s.vertices[n % 2], (i + n) % 32 * 256);
       s.draw(); }, 100, "the same for eight parts of two buffers"},
   {"typed_discard", [](Scene &s, unsigned i) {
       if (!i) { s.set_ps(s.bufferPs); s.ddi.pfnPsSetShaderResources(s.h, 4, 1, &s.bonesView.handle); }
       D3D10DDI_MAPPED_SUBRESOURCE m = {};
       s.ddi.pfnDynamicResourceMapDiscard(s.h, s.bones.handle, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &m);
       static_cast<uint32_t *>(m.pData)[i % 1024] = i;
       s.ddi.pfnDynamicResourceUnmap(s.h, s.bones.handle, 0);
       s.draw(); }, 1000, "map-discard a typed buffer which the shader reads"},
   {"texture_part", [](Scene &s, unsigned i) { s.change(s.textures[0], i % 4 * 16, i / 4 % 4 * 16); s.draw(); }, 200,
    "change 16 x 16 texels of a texture"},
   {"texture_parts", [](Scene &s, unsigned i) {
       for (unsigned n = 0; n < 8; n++) s.change(s.textures[0], (i + n) % 4 * 16, (i + n) / 4 % 4 * 16);
       s.draw(); }, 100, "the same for eight parts, like a glyph cache"},
   {"texture_discard", [](Scene &s, unsigned i) {
       if (!i) s.ddi.pfnPsSetShaderResources(s.h, 0, 1, &s.streamedView.handle);
       D3D10DDI_MAPPED_SUBRESOURCE m = {};
       s.ddi.pfnDynamicResourceMapDiscard(s.h, s.streamed.handle, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &m);
       static_cast<uint32_t *>(m.pData)[i % 4096] = i;
       s.ddi.pfnDynamicResourceUnmap(s.h, s.streamed.handle, 0);
       s.draw(); }, 200, "map-discard a texture"},
   {"copy_texture", [](Scene &s, unsigned i) {
       s.ddi.pfnResourceCopy(s.h, s.textures[8 + i % 8].handle, s.textures[i % 8].handle); s.draw(); }, 200,
    "copy a texture with seven levels"},
   {"mips", [](Scene &s, unsigned) { s.ddi.pfnGenMips(s.h, s.mippedView.handle); s.draw(); }, 100,
    "make six levels of a texture"},
   {"blt", [](Scene &s, unsigned) { s.blt(s.window, 960, 540, DXGI_DDI_MODE_ROTATION_IDENTITY); s.draw(); }, 200,
    "scale a picture to the size of a window"},
   {"blt_turned", [](Scene &s, unsigned) { s.blt(s.portrait, 720, 1280, DXGI_DDI_MODE_ROTATION_ROTATE90); s.draw(); }, 200,
    "turn a picture for a display in portrait"},
   {"clear", [](Scene &s, unsigned) { s.clear(); s.draw(); }, 200, "clear color and depth"},
   {"clear_parts", [](Scene &s, unsigned i) { s.clear_parts(i); s.draw(); }, 200, "clear two rectangles of the target"},
   {"new_buffer", [](Scene &s, unsigned i) {
       const uint32_t data[256] = {i};
       const Buffer b = s.buffer(1024, D3D10_DDI_BIND_VERTEX_BUFFER, D3D10_DDI_USAGE_IMMUTABLE, data);
       const UINT stride = 32, offset = 0;
       s.ddi.pfnIaSetVertexBuffers(s.h, 0, 1, &b.handle, &stride, &offset);
       s.draw();
       s.ddi.pfnDestroyResource(s.h, b.handle); }, 100, "create, use and destroy a vertex buffer"},
   {"new_view", [](Scene &s, unsigned i) {
       const ShaderResourceView v = s.srv(s.textures[i % TEXTURES], s.textureDesc);
       s.ddi.pfnPsSetShaderResources(s.h, 0, 1, &v.handle);
       s.draw();
       s.ddi.pfnDestroyShaderResourceView(s.h, v.handle); }, 100, "create, use and destroy a view of a texture"},
   {"new_texture", [](Scene &s, unsigned i) {
       const std::vector<uint32_t> data(4096, i);
       TextureDesc d = {64, 64, 1, 1};
       d.data = data.data();
       const Texture t = s.texture(d);
       const ShaderResourceView v = s.srv(t, d);
       s.ddi.pfnPsSetShaderResources(s.h, 0, 1, &v.handle);
       s.draw();
       s.ddi.pfnDestroyShaderResourceView(s.h, v.handle);
       s.ddi.pfnDestroyResource(s.h, t.handle); }, 100, "create, use and destroy a texture"},
   {"new_texture_2000", [](Scene &s, unsigned) {
       const TextureDesc d = {64, 64, 1, 1};
       const Texture t = s.texture(d);
       const ShaderResourceView v = s.srv(t, d);
       s.ddi.pfnPsSetShaderResources(s.h, 0, 1, &v.handle);
       s.draw();
       s.ddi.pfnDestroyShaderResourceView(s.h, v.handle);
       s.ddi.pfnDestroyResource(s.h, t.handle); }, 100, "the same without data, with 2000 unused textures and views alive"},
   {"depth_sampled", [](Scene &s, unsigned i) {
       if (!i) s.read_depth();
       s.update(s.objectConstants, 256, i); s.draw(); }, 1000, "cb_discard while the depth buffer is a texture as well"},
   {"query", [](Scene &s, unsigned i) { s.count(i); }, 1024,
    "a count of the samples which pass, 64 for a submission, and a look at an earlier one"},
   {"target", [](Scene &s, unsigned i) { s.targets(i); s.draw(); }, 200, "another render target"},
   {"flush", [](Scene &s, unsigned i) { s.update(s.objectConstants, 256, i); s.draw(); s.end(); }, 100,
    "one constant buffer, one draw, one submission"},
   {"flush_2000", [](Scene &s, unsigned i) { s.update(s.objectConstants, 256, i); s.draw(); s.end(); }, 100,
    "the same with 2000 unused buffers alive"},
};

}

int main(int argc, char **argv)
{
   const BenchOptions options(argc, argv);
   host::Adapter adapter;
   Device11 device(adapter);
   {
      Scene scene(device);
#ifdef TGD3D_GM20B_TEST_BACKEND
      if (getenv("TGD3D_TEST_GM20B"))
         exercise_native(scene);
      else
#endif
         bench_run(scene, cases, options);
   }
   return 0;
}
