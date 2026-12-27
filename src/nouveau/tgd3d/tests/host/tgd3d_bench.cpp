/* SPDX-License-Identifier: MIT
 *
 * CPU cost of the Direct3D 11 path: device function table -> tgd3d -> NVK,
 * all of it the production code of one tree.
 *
 * Usage: tgd3d-bench <libvulkan_nouveau.so> [case-substring] [--calls]
 *
 * One operation is what a line describes plus one draw. Each line reports
 * user-mode instructions and nanoseconds per operation, recording and
 * submission included. Instruction counts are stable on a busy machine and
 * are the number to compare; the time is the fastest pass and only
 * indicative. --calls lists the Vulkan calls per operation instead. No GPU
 * runs anything, so this says nothing about frame rates.
 */
#include "host_d3d.h"

#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

using namespace host;
using namespace tgd3d;

namespace {

int instruction_fd = -1;
void counter_open()
{
   perf_event_attr attr = {};
   attr.type = PERF_TYPE_HARDWARE;
   attr.size = sizeof(attr);
   attr.config = PERF_COUNT_HW_INSTRUCTIONS;
   attr.exclude_kernel = attr.exclude_hv = 1;
   instruction_fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
}
uint64_t counter_read()
{
   uint64_t value = 0;
   if (instruction_fd >= 0 && read(instruction_fd, &value, sizeof(value)) != sizeof(value)) value = 0;
   return value;
}
uint64_t now_ns()
{
   timespec t;
   clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
   return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

enum : unsigned { TARGETS = 2, TEXTURES = 32, CONSTANTS = 64, MESHES = 32, SHADERS = 8, STATES = 4 };

/* The objects of a small game: a few materials, meshes and shaders. */
struct Scene : D3D {
   TextureDesc colorDesc, depthDesc, textureDesc;
   Texture color[TARGETS], depth, textures[TEXTURES];
   RenderTargetView colorView[TARGETS];
   DepthStencilView depthView;
   ShaderResourceView textureView[TEXTURES], tableView;
   SamplerState samplers[2];
   Buffer frameConstants, objectConstants, materialConstants[CONSTANTS], bigConstants, defaultConstants;
   Buffer vertices[MESHES], indices[MESHES], dynamicVertices, dynamicIndices, table;
   ShaderObject vs[SHADERS], ps[SHADERS], bufferPs;
   BlendObject blends[STATES];
   DepthObject depths[STATES];
   RasterObject rasters[STATES];
   LayoutObject layouts[2];
   std::vector<Buffer> idle; /* resources a game keeps but does not use in this frame */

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
   void clear()
   {
      FLOAT c[4] = {0, 0, 0, 1};
      ddi.pfnClearRenderTargetView(h, colorView[0].handle, c);
      ddi.pfnClearDepthStencilView(h, depthView.handle, D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL, 1.0f, 0);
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
   void end() { ddi.pfnFlush(h, 0); }
};

struct Case { const char *name; void (*op)(Scene &, unsigned); unsigned ops; const char *what; };

const Case cases[] = {
   {"draw", [](Scene &s, unsigned) { s.draw(); }, 1000, "nothing changes"},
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
   {"target", [](Scene &s, unsigned i) { s.targets(i); s.draw(); }, 200, "another render target"},
   {"flush", [](Scene &s, unsigned i) { s.update(s.objectConstants, 256, i); s.draw(); s.end(); }, 100,
    "one constant buffer, one draw, one submission"},
   {"flush_2000", [](Scene &s, unsigned i) { s.update(s.objectConstants, 256, i); s.draw(); s.end(); }, 100,
    "the same with 2000 unused buffers alive"},
};

}

int main(int argc, char **argv)
{
   const char *filter = nullptr;
   VulkanConfig config;
   config.latency = 2;
   for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--calls")) config.count = true;
      else if (!config.library) config.library = argv[i];
      else filter = argv[i];
   }
   if (!config.library) {
      fprintf(stderr, "usage: %s <driver> [case] [--calls]\n", argv[0]);
      return 2;
   }
   setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
   vulkan_configure(config);
   host::Adapter adapter;
   Device11 device(adapter);
   counter_open();
   {
      Scene scene(device);
      const char *repeat = getenv("TGD3D_BENCH_PASSES");
      const unsigned passes = repeat ? atoi(repeat) : 9;
      for (const Case &c : cases) {
         if (filter && !strstr(c.name, filter)) continue;
         if (!strcmp(c.name, "flush_2000") && scene.idle.empty())
            for (unsigned i = 0; i < 2000; i++)
               scene.idle.push_back(scene.buffer(256, D3D10_DDI_BIND_VERTEX_BUFFER, D3D10_DDI_USAGE_DEFAULT));
         uint64_t best_ns = UINT64_MAX, best = UINT64_MAX;
         for (unsigned pass = 0; pass < passes + 3; pass++) {
            scene.begin();
            for (unsigned i = 0; i < 64; i++) c.op(scene, i);
            if (pass == 2) reset_call_counts();
            const uint64_t t0 = now_ns(), i0 = counter_read();
            for (unsigned i = 0; i < c.ops; i++) c.op(scene, i);
            scene.end();
            const uint64_t i1 = counter_read(), t1 = now_ns();
            if (pass == 2 && config.count) break;
            if (pass < 3) continue; /* the first passes fill caches and pools */
            best_ns = std::min(best_ns, t1 - t0);
            best = std::min(best, i1 - i0);
         }
         HOST_CHECK(!device.errors);
         if (config.count) {
            printf("%-16s", c.name);
            unsigned count;
            const CallCount *calls = call_counts(&count);
            for (unsigned n = 0; n < count; n++)
               if (calls[n].calls * 20 >= c.ops) printf(" %s %.2f", calls[n].name, double(calls[n].calls) / c.ops);
            printf("\n");
         } else {
            printf("%-16s instructions/op %9.1f   ns/op %9.1f   %s\n", c.name, double(best) / c.ops,
                   double(best_ns) / c.ops, c.what);
         }
         fflush(stdout);
      }
      /* Objects go with the device; the runtime destroys them one by one. */
      for (auto &b : scene.idle) scene.ddi.pfnDestroyResource(scene.h, b.handle);
   }
   return 0;
}
