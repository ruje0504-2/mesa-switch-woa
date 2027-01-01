/* SPDX-License-Identifier: MIT
 *
 * Direct3D objects for the host programs, created through the device function
 * table exactly as the runtime does, and shaders assembled from what they
 * should read.
 */
#ifndef TGD3D_HOST_D3D_H
#define TGD3D_HOST_D3D_H

#include "host_support.h"

#include <initializer_list>
#include <memory>
#include <vector>

namespace host {

/* Storage which the runtime would own for a driver object. */
template<typename Handle> struct Object {
   std::unique_ptr<uint64_t[]> memory;
   Handle handle = {};
   void reset(size_t bytes)
   {
      memory.reset(new uint64_t[(bytes + 7) / 8]);
      handle.pDrvPrivate = memory.get();
   }
   explicit operator bool() const { return memory != nullptr; }
};
using Buffer = Object<D3D10DDI_HRESOURCE>;
using Texture = Object<D3D10DDI_HRESOURCE>;
using ShaderResourceView = Object<D3D10DDI_HSHADERRESOURCEVIEW>;
using RenderTargetView = Object<D3D10DDI_HRENDERTARGETVIEW>;
using DepthStencilView = Object<D3D10DDI_HDEPTHSTENCILVIEW>;
using UnorderedView = Object<D3D11DDI_HUNORDEREDACCESSVIEW>;
using SamplerState = Object<D3D10DDI_HSAMPLER>;
using BlendObject = Object<D3D10DDI_HBLENDSTATE>;
using DepthObject = Object<D3D10DDI_HDEPTHSTENCILSTATE>;
using RasterObject = Object<D3D10DDI_HRASTERIZERSTATE>;
using LayoutObject = Object<D3D10DDI_HELEMENTLAYOUT>;
using ShaderObject = Object<D3D10DDI_HSHADER>;
using QueryObject = Object<D3D10DDI_HQUERY>;

struct TextureDesc {
   UINT width = 64, height = 64, mips = 1, layers = 1;
   DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
   UINT bind = D3D10_DDI_BIND_SHADER_RESOURCE;
   UINT usage = D3D10_DDI_USAGE_DEFAULT;
   UINT misc = 0;
   const void *data = nullptr;
   UINT samples = 1;
};

/* Reads of a generated shader; every one of them reaches an output. */
struct ShaderDesc {
   uint32_t constant_buffers = 0;  /* mask */
   uint32_t constant_rows = 4;     /* declared size in float4 */
   uint32_t textures = 0;          /* mask of 2D textures, slots 0..31 */
   uint32_t samplers = 1;          /* textures use sampler (slot % samplers) */
   uint32_t texel_buffers = 0;     /* mask of Buffer<float4>, slots 0..31 */
   int high_texture = -1;          /* one more 2D texture, any slot */
   uint32_t inputs = 1;            /* vertex attributes, or targets written by a pixel shader */
   uint32_t types = 0;             /* which the signature gives them, two bits each: float, uint, sint, unknown */
   bool array_textures = false;    /* declare the textures as arrays */
   bool vertex_id = false;         /* vertex shaders: read SV_VertexID in register 4 */
   bool instance_id = false;       /* and SV_InstanceID in register 5 */
   uint32_t salt = 0;              /* makes otherwise equal shaders differ */
};
std::vector<UINT> assemble(tgd3d::Stage stage, const ShaderDesc &desc);

/* Creation. Every failure ends the program, but for one because the GPU has
 * gone: that throws Gone, and there is no such object. */
class D3D {
public:
   explicit D3D(Device11 &device) : dev(device), ddi(device.ddi), h(device.handle) {}

   Buffer buffer(UINT bytes, UINT bind, UINT usage = D3D10_DDI_USAGE_DYNAMIC, const void *data = nullptr, UINT misc = 0,
                 UINT stride = 0);
   Texture texture(const TextureDesc &desc);
   ShaderResourceView srv(const Texture &texture, const TextureDesc &desc, UINT mip = 0, UINT layer = 0);
   ShaderResourceView buffer_srv(const Buffer &buffer, DXGI_FORMAT format, UINT first, UINT count);
   RenderTargetView rtv(const Texture &texture, const TextureDesc &desc);
   DepthStencilView dsv(const Texture &texture, const TextureDesc &desc, UINT flags = 0);
   SamplerState sampler(float max_lod = 1000.0f, D3D10_DDI_FILTER filter = D3D10_DDI_FILTER_MIN_MAG_MIP_LINEAR);
   BlendObject blend(bool enable, UINT8 mask = 15, D3D10_DDI_BLEND dst = D3D10_DDI_BLEND_INV_SRC_ALPHA);
   DepthObject depth(bool enable, bool write, D3D10_DDI_COMPARISON_FUNC func = D3D10_DDI_COMPARISON_LESS, bool stencil = false);
   RasterObject raster(D3D10_DDI_CULL_MODE cull, bool scissor = false, int bias = 0, D3D10_DDI_FILL_MODE fill = D3D10_DDI_FILL_SOLID);
   LayoutObject layout(std::initializer_list<D3D10DDIARG_INPUT_ELEMENT_DESC> elements);
   LayoutObject layout(const D3D10DDIARG_INPUT_ELEMENT_DESC *elements, UINT count);
   ShaderObject shader(tgd3d::Stage stage, const ShaderDesc &desc);
   QueryObject query(D3D10DDI_QUERY type);

   void set_vs(const ShaderObject &s) { ddi.pfnVsSetShader(h, s.handle); }
   void set_ps(const ShaderObject &s) { ddi.pfnPsSetShader(h, s.handle); }
   void set_target(const RenderTargetView *rtv, const DepthStencilView *dsv);
   void *map_discard(const Buffer &b, bool constant = true);
   void unmap(const Buffer &b, bool constant = true);

   Device11 &dev;
   D3D11_1DDI_DEVICEFUNCS &ddi;
   D3D10DDI_HDEVICE h;

private:
   /* Before and after a function which creates an object in this memory. */
   template<typename Handle> void begin(Object<Handle> &object, size_t bytes)
   {
      object.reset(bytes);
      known_ = dev.errors;
   }
   void check(const char *what) const;

   unsigned known_ = 0; /* errors from before */
};

}

#endif
