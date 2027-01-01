/* SPDX-License-Identifier: MIT */
#include "host_d3d.h"

namespace host {

/* ------------------------------------------------------------------ */
/* Shader assembler: Shader Model 4 tokens                              */

namespace {

enum : UINT {
   OP_ADD = 0, OP_EMIT = 19, OP_LD = 45, OP_MOV = 54, OP_RET = 62, OP_SAMPLE = 69, OP_SAMPLE_L = 72, OP_UTOF = 86,
   OP_DCL_RESOURCE = 88, OP_DCL_CONSTANT_BUFFER = 89, OP_DCL_SAMPLER = 90, OP_DCL_GS_OUTPUT_TOPOLOGY = 92,
   OP_DCL_GS_INPUT_PRIMITIVE = 93, OP_DCL_MAX_OUTPUT_VERTICES = 94, OP_DCL_INPUT = 95, OP_DCL_INPUT_SGV = 96,
   OP_DCL_INPUT_SIV = 97,
   OP_DCL_INPUT_PS = 98, OP_DCL_OUTPUT = 101, OP_DCL_OUTPUT_SIV = 103, OP_DCL_TEMPS = 104,
};
/* Operand tokens: four components, .xyzw as mask or swizzle, immediate indices. */
enum : UINT {
   DST_TEMP = 0x001000f2, DST_OUT = 0x001020f2, DCL_IN = 0x001010f2, DCL_IN_GS = 0x002010f2,
   SRC_TEMP = 0x00100e46, SRC_IN = 0x00101e46, SRC_IN_GS = 0x00201e46, SRC_CB = 0x00208e46,
   SRC_RESOURCE = 0x00107e46, DCL_RESOURCE = 0x00107000, SAMPLER = 0x00106000, SRC_IMMEDIATE = 0x00004002,
   DCL_IN_X = 0x00101012, SRC_IN_X = 0x00101006, /* only .x */
};
/* What the hardware counts, behind the attributes */
constexpr struct { bool ShaderDesc::*read; UINT reg, name; } counted[] = {
   {&ShaderDesc::vertex_id, 4, D3D10_SB_NAME_VERTEX_ID}, {&ShaderDesc::instance_id, 5, D3D10_SB_NAME_INSTANCE_ID}};

struct Assembler {
   std::vector<UINT> code;
   void op(UINT opcode, std::initializer_list<UINT> operands, UINT control = 0)
   {
      code.push_back(opcode | control << 11 | (UINT(operands.size()) + 1) << 24);
      code.insert(code.end(), operands);
   }
};

}

std::vector<UINT> assemble(tgd3d::Stage stage, const ShaderDesc &d)
{
   const UINT type = stage == tgd3d::STAGE_PS ? 0 : stage == tgd3d::STAGE_VS ? 1 : 2;
   const bool ps = stage == tgd3d::STAGE_PS, vs = stage == tgd3d::STAGE_VS, gs = stage == tgd3d::STAGE_GS;
   HOST_CHECK(ps || vs || gs);
   Assembler a;
   a.code = {type << 16 | 0x40, 0};
   auto textures = [&](auto &&use) {
      for (UINT i = 0; i < 32; i++) if (d.textures >> i & 1) use(i);
      if (d.high_texture >= 0) use(UINT(d.high_texture));
   };
   for (UINT i = 0; i < 14; i++)
      if (d.constant_buffers >> i & 1) a.op(OP_DCL_CONSTANT_BUFFER, {SRC_CB, i, d.constant_rows});
   if (d.textures || d.high_texture >= 0)
      for (UINT i = 0; i < d.samplers; i++) a.op(OP_DCL_SAMPLER, {SAMPLER, i});
   textures([&](UINT i) { a.op(OP_DCL_RESOURCE, {DCL_RESOURCE, i, 0x5555}, d.array_textures ? 8 : 3); });
   for (UINT i = 0; i < 32; i++)
      if (d.texel_buffers >> i & 1) a.op(OP_DCL_RESOURCE, {DCL_RESOURCE, i, 0x5555}, 1);

   const UINT inputs = vs ? d.inputs : 1;
   if (vs) for (UINT i = 0; i < inputs; i++) a.op(OP_DCL_INPUT, {DCL_IN, i});
   if (vs) for (const auto &c : counted) if (d.*c.read) a.op(OP_DCL_INPUT_SGV, {DCL_IN_X, c.reg, c.name});
   if (ps) a.op(OP_DCL_INPUT_PS, {DCL_IN, 1}, 2 /* linear */);
   if (gs) {
      a.op(OP_DCL_INPUT_SIV, {DCL_IN_GS, 3, 0, 1});
      a.op(OP_DCL_INPUT, {DCL_IN_GS, 3, 1});
   }
   a.op(OP_DCL_TEMPS, {2});
   if (gs) {
      a.op(OP_DCL_GS_INPUT_PRIMITIVE, {}, 3);
      a.op(OP_DCL_GS_OUTPUT_TOPOLOGY, {}, 5);
   }
   if (ps) {
      for (UINT i = 0; i < d.inputs; i++) a.op(OP_DCL_OUTPUT, {DST_OUT, i});
   } else {
      a.op(OP_DCL_OUTPUT_SIV, {DST_OUT, 0, 1});
      a.op(OP_DCL_OUTPUT, {DST_OUT, 1});
      if (gs) a.op(OP_DCL_MAX_OUTPUT_VERTICES, {3});
   }

   float salt = 1.0f + d.salt;
   UINT bits;
   memcpy(&bits, &salt, 4);
   a.op(OP_MOV, {DST_TEMP, 0, SRC_IMMEDIATE, bits, bits, bits, bits});
   if (vs) for (UINT i = 0; i < inputs; i++) a.op(OP_ADD, {DST_TEMP, 0, SRC_TEMP, 0, SRC_IN, i});
   if (vs) for (const auto &c : counted) {
      if (!(d.*c.read)) continue;
      a.op(OP_UTOF, {DST_TEMP, 1, SRC_IN_X, c.reg});
      a.op(OP_ADD, {DST_TEMP, 0, SRC_TEMP, 0, SRC_TEMP, 1});
   }
   /* The last declared row, so that a buffer bound too small shows. */
   for (UINT i = 0; i < 14; i++)
      if (d.constant_buffers >> i & 1)
         a.op(OP_ADD, {DST_TEMP, 0, SRC_TEMP, 0, SRC_CB, i, d.constant_rows - 1});
   textures([&](UINT i) {
      const UINT s = i % d.samplers;
      if (ps) a.op(OP_SAMPLE, {DST_TEMP, 1, SRC_IN, 1, SRC_RESOURCE, i, SAMPLER, s});
      else a.op(OP_SAMPLE_L, {DST_TEMP, 1, SRC_TEMP, 0, SRC_RESOURCE, i, SAMPLER, s, 0x00004001, 0});
      a.op(OP_ADD, {DST_TEMP, 0, SRC_TEMP, 0, SRC_TEMP, 1});
   });
   for (UINT i = 0; i < 32; i++) {
      if (!(d.texel_buffers >> i & 1)) continue;
      a.op(OP_LD, {DST_TEMP, 1, SRC_IMMEDIATE, 0, 0, 0, 0, SRC_RESOURCE, i});
      a.op(OP_ADD, {DST_TEMP, 0, SRC_TEMP, 0, SRC_TEMP, 1});
   }
   if (ps) {
      for (UINT i = 0; i < d.inputs; i++) a.op(OP_MOV, {DST_OUT, i, SRC_TEMP, 0});
   } else if (vs) {
      a.op(OP_MOV, {DST_OUT, 0, SRC_TEMP, 0});
      a.op(OP_MOV, {DST_OUT, 1, SRC_TEMP, 0});
   } else {
      for (UINT v = 0; v < 3; v++) {
         a.op(OP_ADD, {DST_OUT, 0, SRC_TEMP, 0, SRC_IN_GS, v, 0});
         a.op(OP_MOV, {DST_OUT, 1, SRC_IN_GS, v, 1});
         a.op(OP_EMIT, {});
      }
   }
   a.op(OP_RET, {});
   a.code[1] = a.code.size();
   return a.code;
}

/* ------------------------------------------------------------------ */

void D3D::check(const char *what) const
{
   if (!dev.errors) return memory_over();
   if (kernel_gone() ? not_made(dev.error) : dev.removed || dev.denied) {
      /* An error from this very call means for the runtime that there is no
       * such object, so it never destroys that. One from before does not. */
      if (dev.errors == known_) return;
      throw Gone{};
   }
   fprintf(stderr, "%s: 0x%08x\n", what, (unsigned)dev.error);
   abort();
}

Buffer D3D::buffer(UINT bytes, UINT bind, UINT usage, const void *data, UINT misc, UINT stride)
{
   Buffer b;
   const D3D10DDI_MIPINFO mip = {bytes, 1, 1, bytes, 1, 1};
   const D3D10_DDIARG_SUBRESOURCE_UP up = {data, bytes, bytes};
   D3D11DDIARG_CREATERESOURCE d = {};
   d.pMipInfoList = &mip;
   d.pInitialDataUP = data ? &up : nullptr;
   d.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
   d.Usage = usage;
   d.BindFlags = bind;
   d.MapFlags = usage == D3D10_DDI_USAGE_DYNAMIC ? UINT(D3D10_DDI_CPU_ACCESS_WRITE) :
                usage == D3D10_DDI_USAGE_STAGING ? UINT(D3D10_DDI_CPU_ACCESS_WRITE | D3D10_DDI_CPU_ACCESS_READ) : 0;
   d.MiscFlags = misc;
   d.SampleDesc.Count = 1;
   d.MipLevels = d.ArraySize = 1;
   d.ByteStride = stride;
   begin(b, ddi.pfnCalcPrivateResourceSize(h, &d));
   ddi.pfnCreateResource(h, &d, b.handle, {b.memory.get()});
   check("CreateResource(buffer)");
   return b;
}

Texture D3D::texture(const TextureDesc &t)
{
   Texture out;
   std::vector<D3D10DDI_MIPINFO> mips;
   for (UINT m = 0; m < t.mips; m++) {
      const UINT w = std::max(1u, t.width >> m), hh = std::max(1u, t.height >> m);
      mips.push_back({w, hh, 1, w, hh, 1});
   }
   std::vector<D3D10_DDIARG_SUBRESOURCE_UP> up(t.mips * t.layers, {t.data, t.width * 4, 0});
   D3D11DDIARG_CREATERESOURCE d = {};
   d.pMipInfoList = mips.data();
   d.pInitialDataUP = t.data ? up.data() : nullptr;
   d.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   d.Usage = t.usage;
   d.BindFlags = t.bind;
   d.MapFlags = t.usage == D3D10_DDI_USAGE_DYNAMIC ? UINT(D3D10_DDI_CPU_ACCESS_WRITE) :
                t.usage == D3D10_DDI_USAGE_STAGING ? UINT(D3D10_DDI_CPU_ACCESS_WRITE | D3D10_DDI_CPU_ACCESS_READ) : 0;
   d.MiscFlags = t.misc;
   d.Format = t.format;
   d.SampleDesc.Count = t.samples;
   d.MipLevels = t.mips;
   d.ArraySize = t.layers;
   begin(out, ddi.pfnCalcPrivateResourceSize(h, &d));
   ddi.pfnCreateResource(h, &d, out.handle, {out.memory.get()});
   check("CreateResource(texture)");
   return out;
}

ShaderResourceView D3D::srv(const Texture &texture, const TextureDesc &t, UINT mip, UINT layer)
{
   ShaderResourceView v;
   D3D11DDIARG_CREATESHADERRESOURCEVIEW d = {};
   d.hDrvResource = texture.handle;
   d.Format = t.format;
   d.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   d.Tex2D = {mip, layer, t.mips - mip, t.layers - layer};
   begin(v, ddi.pfnCalcPrivateShaderResourceViewSize(h, &d));
   ddi.pfnCreateShaderResourceView(h, &d, v.handle, {v.memory.get()});
   check("CreateShaderResourceView");
   return v;
}

ShaderResourceView D3D::buffer_srv(const Buffer &buffer, DXGI_FORMAT format, UINT first, UINT count)
{
   ShaderResourceView v;
   D3D11DDIARG_CREATESHADERRESOURCEVIEW d = {};
   d.hDrvResource = buffer.handle;
   d.Format = format;
   d.ResourceDimension = D3D10DDIRESOURCE_BUFFER;
   d.Buffer = {first, count};
   begin(v, ddi.pfnCalcPrivateShaderResourceViewSize(h, &d));
   ddi.pfnCreateShaderResourceView(h, &d, v.handle, {v.memory.get()});
   check("CreateShaderResourceView(buffer)");
   return v;
}

RenderTargetView D3D::rtv(const Texture &texture, const TextureDesc &t)
{
   RenderTargetView v;
   D3D10DDIARG_CREATERENDERTARGETVIEW d = {};
   d.hDrvResource = texture.handle;
   d.Format = t.format;
   d.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   d.Tex2D = {0, 0, 1};
   begin(v, ddi.pfnCalcPrivateRenderTargetViewSize(h, &d));
   ddi.pfnCreateRenderTargetView(h, &d, v.handle, {v.memory.get()});
   check("CreateRenderTargetView");
   return v;
}

DepthStencilView D3D::dsv(const Texture &texture, const TextureDesc &t, UINT flags)
{
   DepthStencilView v;
   D3D11DDIARG_CREATEDEPTHSTENCILVIEW d = {};
   d.hDrvResource = texture.handle;
   d.Format = t.format;
   d.Flags = flags;
   d.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D;
   d.Tex2D = {0, 0, 1};
   begin(v, ddi.pfnCalcPrivateDepthStencilViewSize(h, &d));
   ddi.pfnCreateDepthStencilView(h, &d, v.handle, {v.memory.get()});
   check("CreateDepthStencilView");
   return v;
}

SamplerState D3D::sampler(float max_lod, D3D10_DDI_FILTER filter)
{
   SamplerState s;
   D3D10_DDI_SAMPLER_DESC d = {};
   d.Filter = filter;
   d.AddressU = d.AddressV = d.AddressW = D3D10_DDI_TEXTURE_ADDRESS_WRAP;
   d.MaxAnisotropy = 1;
   d.ComparisonFunc = D3D10_DDI_COMPARISON_NEVER;
   d.MaxLOD = max_lod;
   begin(s, ddi.pfnCalcPrivateSamplerSize(h, &d));
   ddi.pfnCreateSampler(h, &d, s.handle, {s.memory.get()});
   check("CreateSampler");
   return s;
}

BlendObject D3D::blend(bool enable, UINT8 mask, D3D10_DDI_BLEND dst)
{
   BlendObject b;
   D3D11_1_DDI_BLEND_DESC d = {};
   for (auto &t : d.RenderTarget)
      t = {enable, FALSE, D3D10_DDI_BLEND_SRC_ALPHA, dst, D3D10_DDI_BLEND_OP_ADD, D3D10_DDI_BLEND_ONE,
           D3D10_DDI_BLEND_ZERO, D3D10_DDI_BLEND_OP_ADD, D3D11_1_DDI_LOGIC_OP_COPY, mask};
   begin(b, ddi.pfnCalcPrivateBlendStateSize(h, &d));
   ddi.pfnCreateBlendState(h, &d, b.handle, {b.memory.get()});
   check("CreateBlendState");
   return b;
}

DepthObject D3D::depth(bool enable, bool write, D3D10_DDI_COMPARISON_FUNC func, bool stencil)
{
   DepthObject o;
   D3D10_DDI_DEPTH_STENCIL_DESC d = {};
   d.DepthEnable = enable;
   d.DepthWriteMask = write ? D3D10_DDI_DEPTH_WRITE_MASK_ALL : D3D10_DDI_DEPTH_WRITE_MASK_ZERO;
   d.DepthFunc = func;
   d.StencilEnable = d.FrontEnable = d.BackEnable = stencil;
   d.StencilReadMask = d.StencilWriteMask = 0xff;
   d.FrontFace = d.BackFace = {D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_STENCIL_OP_KEEP, D3D10_DDI_STENCIL_OP_REPLACE,
                               D3D10_DDI_COMPARISON_ALWAYS};
   begin(o, ddi.pfnCalcPrivateDepthStencilStateSize(h, &d));
   ddi.pfnCreateDepthStencilState(h, &d, o.handle, {o.memory.get()});
   check("CreateDepthStencilState");
   return o;
}

RasterObject D3D::raster(D3D10_DDI_CULL_MODE cull, bool scissor, int bias, D3D10_DDI_FILL_MODE fill)
{
   RasterObject o;
   D3D11_1_DDI_RASTERIZER_DESC d = {};
   d.FillMode = fill;
   d.CullMode = cull;
   d.DepthBias = bias;
   d.DepthClipEnable = TRUE;
   d.ScissorEnable = scissor;
   begin(o, ddi.pfnCalcPrivateRasterizerStateSize(h, &d));
   ddi.pfnCreateRasterizerState(h, &d, o.handle, {o.memory.get()});
   check("CreateRasterizerState");
   return o;
}

LayoutObject D3D::layout(const D3D10DDIARG_INPUT_ELEMENT_DESC *elements, UINT count)
{
   LayoutObject o;
   const D3D10DDIARG_CREATEELEMENTLAYOUT d = {elements, count};
   begin(o, ddi.pfnCalcPrivateElementLayoutSize(h, &d));
   ddi.pfnCreateElementLayout(h, &d, o.handle, {o.memory.get()});
   check("CreateElementLayout");
   return o;
}
LayoutObject D3D::layout(std::initializer_list<D3D10DDIARG_INPUT_ELEMENT_DESC> elements)
{
   return layout(elements.begin(), elements.size());
}

QueryObject D3D::query(D3D10DDI_QUERY type)
{
   QueryObject o;
   const D3D10DDIARG_CREATEQUERY d = {type, 0};
   begin(o, ddi.pfnCalcPrivateQuerySize(h, &d));
   ddi.pfnCreateQuery(h, &d, o.handle, {o.memory.get()});
   check("CreateQuery");
   return o;
}

ShaderObject D3D::shader(tgd3d::Stage stage, const ShaderDesc &desc)
{
   ShaderObject s;
   const std::vector<UINT> code = assemble(stage, desc);
   std::vector<D3D11_1DDIARG_SIGNATURE_ENTRY2> in, out;
   static const UINT types[] = {D3D10_SB_REGISTER_COMPONENT_FLOAT32, D3D10_SB_REGISTER_COMPONENT_UINT32,
                                D3D10_SB_REGISTER_COMPONENT_SINT32, D3D10_SB_REGISTER_COMPONENT_UNKNOWN};
   if (stage == tgd3d::STAGE_VS) {
      for (UINT i = 0; i < desc.inputs; i++)
         in.push_back({D3D10_SB_NAME_UNDEFINED, i, 15, 0, types[desc.types >> 2 * i & 3], 0});
      for (const auto &c : counted)
         if (desc.*c.read) in.push_back({D3D10_SB_NAME(c.name), c.reg, 1, 0, D3D10_SB_REGISTER_COMPONENT_UINT32, 0});
   } else {
      in.push_back({D3D10_SB_NAME_POSITION, 0, 15, 0, 3, 0});
      in.push_back({D3D10_SB_NAME_UNDEFINED, 1, 15, 0, 3, 0});
   }
   if (stage == tgd3d::STAGE_PS) {
      for (UINT i = 0; i < desc.inputs; i++)
         out.push_back({D3D10_SB_NAME_UNDEFINED, i, 15, 0, types[desc.types >> 2 * i & 3], 0});
   } else {
      out.push_back({D3D10_SB_NAME_POSITION, 0, 15, 0, 3, 0});
      out.push_back({D3D10_SB_NAME_UNDEFINED, 1, 15, 0, 3, 0});
   }
   const D3D11_1DDIARG_STAGE_IO_SIGNATURES io = {in.data(), (UINT)in.size(), out.data(), (UINT)out.size()};
   begin(s, ddi.pfnCalcPrivateShaderSize(h, code.data(), &io));
   auto create = stage == tgd3d::STAGE_VS ? ddi.pfnCreateVertexShader :
                 stage == tgd3d::STAGE_GS ? ddi.pfnCreateGeometryShader : ddi.pfnCreatePixelShader;
   create(h, code.data(), s.handle, {s.memory.get()}, &io);
   check("CreateShader");
   return s;
}

void D3D::set_target(const RenderTargetView *rtv, const DepthStencilView *dsv)
{
   const D3D10DDI_HRENDERTARGETVIEW color = rtv ? rtv->handle : D3D10DDI_HRENDERTARGETVIEW{};
   ddi.pfnSetRenderTargets(h, &color, rtv ? 1 : 0, rtv ? 7 : 8, dsv ? dsv->handle : D3D10DDI_HDEPTHSTENCILVIEW{},
                           nullptr, nullptr, 0, 0, 0, 0);
}
void *D3D::map_discard(const Buffer &b, bool constant)
{
   D3D10DDI_MAPPED_SUBRESOURCE m = {};
   (constant ? ddi.pfnDynamicConstantBufferMapDiscard : ddi.pfnDynamicIABufferMapDiscard)(
      h, b.handle, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &m);
   return m.pData;
}
void D3D::unmap(const Buffer &b, bool constant)
{
   (constant ? ddi.pfnDynamicConstantBufferUnmap : ddi.pfnDynamicIABufferUnmap)(h, b.handle, 0);
}

}
