/* SPDX-License-Identifier: MIT
 * Copies which scale, turn or convert an image, and the levels of a texture,
 * are draws: DXGI rotation and scaling, D3D9 XRGB/ARGB copies, GenerateMips.
 * tgd3d records a pass for them itself if it can, and otherwise NVK does.
 * DC column presentation uses the original surface and bypasses this path.
 */
#include "gm20b/native.h"
#include "shaders/blit_spv.h"
#include "shaders/blit_layers_spv.h"

namespace tgd3d {

/* As in shaders/blit.frag, within SET_TEX. */
static constexpr uint32_t blit_binding(bool image)
{
   return STAGE_PS * SET1_STRIDE + (image ? D3D_SAMPLER_SLOTS : 0);
}

static HRESULT blit_error(Device *dev, VkResult result)
{
   const HRESULT hr = resource_result(result);
   if (FAILED(hr))
      TG_ERROR(dev, hr);
   return hr;
}

/* For the texels of one level, whichever it is. */
static VkResult blit_sampler(Device *dev, VkFilter filter, VkSampler *sampler)
{
   if (*sampler)
      return VK_SUCCESS;
   VkSamplerCreateInfo info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
   info.magFilter = info.minFilter = filter;
   info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
   info.addressModeU = info.addressModeV = info.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
   info.maxAnisotropy = 1.0f;
   info.maxLod = VK_LOD_CLAMP_NONE;
   return dev->vk.CreateSampler(dev->vkdev, &info, nullptr, sampler);
}

static HRESULT blit_shaders(Device *dev, UINT rotation)
{
   const VkPushConstantRange region = {VK_SHADER_STAGE_VERTEX_BIT, 0, 4 * sizeof(float)};
   if (dev->directSrvs && !dev->blitSetLayout) {
      /* The compiled shaders expect the bindings of a set, not handles. */
      const VkDescriptorSetLayoutBinding bindings[] = {
         {blit_binding(false), VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
         {blit_binding(true), VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      };
      VkDescriptorSetLayoutCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      info.bindingCount = 2;
      info.pBindings = bindings;
      HRESULT hr = blit_error(dev, dev->vk.CreateDescriptorSetLayout(dev->vkdev, &info, nullptr,
                                                                      &dev->blitSetLayout));
      if (FAILED(hr)) return hr;
   }
   const VkDescriptorSetLayout layouts[SET_COUNT] = {
      dev->setLayouts[SET_CB], dev->directSrvs ? dev->blitSetLayout : dev->setLayouts[SET_TEX],
      dev->setLayouts[SET_TBUF]};
   if (!dev->blitPipelineLayout) {
      VkPipelineLayoutCreateInfo layout = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      layout.setLayoutCount = SET_COUNT;
      layout.pSetLayouts = layouts;
      layout.pushConstantRangeCount = 1;
      layout.pPushConstantRanges = &region;
      HRESULT hr = blit_error(dev, dev->vk.CreatePipelineLayout(dev->vkdev, &layout, nullptr,
                                                                 &dev->blitPipelineLayout));
      if (FAILED(hr)) return hr;
   }
   if (!dev->blitVertex[rotation]) {
      VkSpecializationMapEntry map = {0, 0, sizeof(rotation)};
      VkSpecializationInfo constants = {1, &map, sizeof(rotation), &rotation};
      VkShaderCreateInfoEXT info = {VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT};
      info.stage = VK_SHADER_STAGE_VERTEX_BIT;
      info.nextStage = VK_SHADER_STAGE_FRAGMENT_BIT;
      info.codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT;
      info.codeSize = sizeof(tgd3d_blit_vert);
      info.pCode = tgd3d_blit_vert;
      info.pName = "main";
      info.setLayoutCount = SET_COUNT;
      info.pSetLayouts = layouts;
      info.pushConstantRangeCount = 1;
      info.pPushConstantRanges = &region;
      info.pSpecializationInfo = &constants;
      HRESULT hr = blit_error(dev, dev->vk.CreateShadersEXT(dev->vkdev, 1, &info, nullptr,
                                                            &dev->blitVertex[rotation]));
      if (FAILED(hr)) return hr;
   }
   if (!dev->blitFragment) {
      VkShaderCreateInfoEXT info = {VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT};
      info.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
      info.codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT;
      info.codeSize = sizeof(tgd3d_blit_frag);
      info.pCode = tgd3d_blit_frag;
      info.pName = "main";
      info.setLayoutCount = SET_COUNT;
      info.pSetLayouts = layouts;
      info.pushConstantRangeCount = 1;
      info.pPushConstantRanges = &region;
      HRESULT hr = blit_error(dev, dev->vk.CreateShadersEXT(dev->vkdev, 1, &info, nullptr,
                                                            &dev->blitFragment));
      if (FAILED(hr)) return hr;
   }
   return blit_error(dev, blit_sampler(dev, VK_FILTER_NEAREST, &dev->blitPointSampler));
}

void blit_destroy(Device *dev)
{
   for (auto &shader : dev->blitVertex) {
      if (shader) dev->vk.DestroyShaderEXT(dev->vkdev, shader, nullptr);
      shader = VK_NULL_HANDLE;
   }
   if (dev->blitFragment) dev->vk.DestroyShaderEXT(dev->vkdev, dev->blitFragment, nullptr);
   if (dev->blitPointSampler) dev->vk.DestroySampler(dev->vkdev, dev->blitPointSampler, nullptr);
   if (dev->blitPipelineLayout) dev->vk.DestroyPipelineLayout(dev->vkdev, dev->blitPipelineLayout, nullptr);
   if (dev->blitSetLayout) dev->vk.DestroyDescriptorSetLayout(dev->vkdev, dev->blitSetLayout, nullptr);
   BlitPrograms &own = dev->blitPrograms;
   for (const auto *program : {&own.vertex[0], &own.vertex[1], &own.vertex[2], &own.vertex[3], &own.pixel})
      if (program->handle) dev->vk.DestroyShaderEXT(dev->vkdev, program->handle, nullptr);
   if (own.linear) dev->vk.DestroySampler(dev->vkdev, own.linear, nullptr);
   if (own.whole) slice_release(dev, own.whole, 0);
   own = {};
   dev->blitFragment = VK_NULL_HANDLE;
   dev->blitPointSampler = VK_NULL_HANDLE;
   dev->blitPipelineLayout = VK_NULL_HANDLE;
   dev->blitSetLayout = VK_NULL_HANDLE;
}

/* DXGI presentation copies preserve encoded sRGB values when the destination
 * is UNORM. These display formats share a mutable UNORM view. */
static VkFormat blit_format(const Resource *res)
{
   switch (res->format) {
   case DXGI_FORMAT_B8G8R8A8_UNORM:
   case DXGI_FORMAT_B8G8R8X8_UNORM:
   case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
   case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
   case DXGI_FORMAT_R8G8B8A8_UNORM:
   case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
   case DXGI_FORMAT_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
   case DXGI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
   default: return VK_FORMAT_UNDEFINED;
   }
}

using BlitView = ImageStorage::BlitView;

/* Of one subresource, or of all of them if it is BlitView::ALL. */
static HRESULT blit_view(Device *dev, Resource *res, UINT subresource, bool sampled,
                         VkFormat format, const BlitView **out)
{
   const bool all = subresource == BlitView::ALL;
   const UINT mip = all ? subresource : subresource % res->mips, layer = all ? subresource : subresource / res->mips;
   BlitView *slot = nullptr;
   for (auto &entry : res->storage.blitViews) {
      if (entry.handle && entry.format == format && entry.mip == mip &&
          entry.layer == layer && entry.sampled == sampled) {
         *out = &entry;
         return S_OK;
      }
      if (!entry.handle) slot = &entry;
   }
   VkImageViewCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
   info.image = res->storage.image;
   info.viewType = all ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
   info.format = format;
   info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, layer, 1};
   if (all)
      info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, res->mips, 0, res->arraySize};
   if (sampled && (format_info(res->format)->flags & FMT_ALPHA_ONE))
      info.components.a = VK_COMPONENT_SWIZZLE_ONE;
   DeferredReserveScope deferredReserve(dev, 1);
   if (!deferredReserve.ok())
      return blit_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   VkImageView view = VK_NULL_HANDLE;
   HRESULT hr = blit_error(dev, dev->vk.CreateImageView(dev->vkdev, &info, nullptr, &view));
   if (FAILED(hr))
      return hr;
   if (!slot) {
      slot = &res->storage.blitViews[0];
      // An evicted blit view is not counted by the DDI view cache.
      res->storage.viewsDeferred = true;
      defer(dev, DeferredType::ImageView, (uint64_t)slot->handle, res->storage.lastUse,
            res->storage.image);
   }
   deferredReserve.commit();
   *slot = {view, format, mip, layer, sampled, all ? dev->vk.Binding.get_image_handle(view) : 0};
   *out = slot;
   return S_OK;
}

#ifdef TGD3D_RED_PRIMARY_CONTROL
/* Diagnostic only: keep the runtime's backing and presentation callbacks,
 * but replace rotation with a full portrait clear. No source sampling,
 * rotation shaders, descriptors or draw commands participate in this copy. */
HRESULT red_primary_clear(Device *dev, Resource *res, UINT subresource)
{
   if (FAILED(dev->lost)) return dev->lost;
   if (res->dev != dev || res->kind != ResKind::Image ||
       res->imageType != VK_IMAGE_TYPE_2D || !res->storage.image || subresource ||
       res->width != 720 || res->height != 1280 || res->mips != 1 || res->arraySize != 1 ||
       !(res->bind & D3D10_DDI_BIND_RENDER_TARGET))
      return DXGI_ERROR_UNSUPPORTED;
   const VkFormat format = blit_format(res);
   if (format != VK_FORMAT_B8G8R8A8_UNORM)
      return DXGI_ERROR_UNSUPPORTED;
   const uint64_t allocation = runtime_allocation(res->storage.runtime);
   const uint64_t extent = uint64_t(res->width) << 32 | res->height;
   trace(TGD3D_TRACE_RED_PRIMARY, E_PENDING, allocation, extent);
   const BlitView *view = nullptr;
   HRESULT hr = blit_view(dev, res, 0, false, format, &view);
   if (FAILED(hr)) return hr;
   if (!cmd_begin(dev, &res->storage)) return FAILED(dev->lost) ? dev->lost : E_OUTOFMEMORY;
   image_use(dev, res->storage, true);
   VkRenderingAttachmentInfo attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
   attachment.imageView = view->handle;
   attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
   attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   attachment.clearValue.color.float32[0] = attachment.clearValue.color.float32[3] = 1.0f;
   VkRenderingInfo render = {VK_STRUCTURE_TYPE_RENDERING_INFO};
   render.renderArea = {{0, 0}, {720, 1280}};
   render.layerCount = render.colorAttachmentCount = 1;
   render.pColorAttachments = &attachment;
   dev->vk.CmdBeginRendering(dev->cmd, &render);
   dev->vk.CmdEndRendering(dev->cmd);
   if (trace_timing_enabled()) ++dev->stats.renderPasses;
   trace(TGD3D_TRACE_RED_PRIMARY, S_OK, allocation, extent); // Recorded, not completed.
   return S_OK;
}
#endif

struct BlitImage {
   Resource *res;
   UINT subresource;
   VkFormat viewFormat;
};

/* ---- Passes which tgd3d records itself ---- */

static const nvk_tgd3d_native_shader *native_program(Device *dev, BlitPrograms::Program &program,
                                                     VkShaderStageFlagBits stage, const uint32_t *code, size_t bytes,
                                                     const VkSpecializationInfo *constants = nullptr)
{
   if (program.handle)
      return program.native;
   VkShaderCreateInfoEXT info = {VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT};
   info.stage = stage;
   info.nextStage = stage == VK_SHADER_STAGE_VERTEX_BIT ? VK_SHADER_STAGE_FRAGMENT_BIT : 0;
   info.codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT;
   info.codeSize = bytes;
   info.pCode = code;
   info.pName = "main";
   info.setLayoutCount = dev->caps->graphicsSetCount();
   info.pSetLayouts = dev->setLayouts;
   info.pSpecializationInfo = constants;
   if (dev->vk.CreateShadersEXT(dev->vkdev, 1, &info, nullptr, &program.handle) != VK_SUCCESS)
      program.handle = VK_NULL_HANDLE;
   else
      program.native = dev->vk.Native.get_shader(program.handle);
   return program.native;
}

static const nvk_tgd3d_native_shader *native_blit_vertex(Device *dev, UINT rotation)
{
   const VkSpecializationMapEntry map = {0, 0, sizeof(rotation)};
   const VkSpecializationInfo constants = {1, &map, sizeof(rotation), &rotation};
   return native_program(dev, dev->blitPrograms.vertex[rotation], VK_SHADER_STAGE_VERTEX_BIT,
                         tgd3d_blit_layers_vert, sizeof(tgd3d_blit_layers_vert), &constants);
}

/* It reads what is in slot 0. Where that is depends on the number of slots, and
 * in the code there are the numbers 0 for the sampler and 1 for the image. */
static const nvk_tgd3d_native_shader *native_blit_pixel(Device *dev)
{
   uint32_t code[std::size(tgd3d_blit_layers_frag)];
   memcpy(code, tgd3d_blit_layers_frag, sizeof(code));
   constexpr uint32_t decorate = 4u << 16 | 71, binding = 33; /* SpvOpDecorate, SpvDecorationBinding */
   for (uint32_t i = 5; i < std::size(code); i += code[i] >> 16)
      if (code[i] == decorate && code[i + 2] == binding)
         code[i + 3] = code[i + 3] ? direct_srv_binding(dev, STAGE_PS, 0) : direct_sampler_binding(dev, STAGE_PS, 0);
   return native_program(dev, dev->blitPrograms.pixel, VK_SHADER_STAGE_FRAGMENT_BIT, code, sizeof(code));
}

/* The part of a level which a draw reads, as `source` in blit_layers.vert */
struct BlitRegion {
   float x = 0, y = 0, width = 1, height = 1;
   bool whole() const { return !x && !y && width == 1 && height == 1; }
};

/* The draw is over, and the hardware still has what it took. Direct3D's next
 * one looks at all of that again: what is the same is not written again. */
static void native_blit_done(Device *dev, UINT rotation)
{
   for (uint32_t s = 0; s < GRAPHICS_STAGE_COUNT; ++s)
      dev->stage[s].bound = VK_NULL_HANDLE;
   dev->stage[STAGE_VS].bound = dev->blitPrograms.vertex[rotation].handle;
   dev->stage[STAGE_PS].bound = dev->blitPrograms.pixel.handle;
   dev->stage[STAGE_VS].cbDirty |= 1;
   dev->stage[STAGE_PS].samplerDirty |= 1;
   dev->stage[STAGE_PS].srvDirty[0] |= 1;
   dev->dirty |= DIRTY_SHADERS | DIRTY_VERTEX_INPUT | DIRTY_TOPOLOGY | DIRTY_RASTERIZER | DIRTY_DEPTH_STENCIL |
                 DIRTY_BLEND | DIRTY_VIEWPORTS | DIRTY_SCISSORS | dirty_constants(STAGE_VS) | dirty_textures(STAGE_PS);
}

/* One draw into so many layers, each from the one in the same place. The
 * formats are no integers. S_FALSE if NVK has to do this: then no texel has
 * changed. */
static HRESULT native_blit(Device *dev, const BlitImage &input, const BlitRegion &region, const BlitImage &output,
                           const RECT &target, UINT rotation, bool linear, UINT layers = 1)
{
   Resource *src = input.res, *dst = output.res;
   const UINT level = output.subresource % dst->mips;
   uint32_t words[NVK_TGD3D_NATIVE_TARGET_WORDS];
   if (!dev->native.blits || src->samples != VK_SAMPLE_COUNT_1_BIT ||
       !dev->vk.Native.get_image_target(dst->storage.image, output.viewFormat, level, output.subresource / dst->mips,
                                        words))
      return S_FALSE;
   const nvk_tgd3d_native_shader *vertex = native_blit_vertex(dev, rotation);
   const nvk_tgd3d_native_shader *pixel = vertex ? native_blit_pixel(dev) : nullptr;
   BlitPrograms &own = dev->blitPrograms;
   VkSampler &sampler = linear ? own.linear : dev->blitPointSampler;
   if (!pixel || blit_sampler(dev, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST, &sampler) != VK_SUCCESS)
      return S_FALSE;
   const BlitView *view = nullptr;
   HRESULT hr = blit_view(dev, src, BlitView::ALL, true, input.viewFormat, &view);
   if (FAILED(hr)) return hr;
   Slice part, &constants = region.whole() ? own.whole : part;
   if (!constants) {
      hr = region.whole() ? slice_alloc_lasting(dev, sizeof(region), 256, &constants) :
                            slice_alloc(dev, sizeof(region), 256, &constants);
      if (FAILED(hr)) return FAILED(dev->lost) ? dev->lost : S_FALSE; /* NVK has other memory for that. */
      memcpy(constants.cpu(), &region, sizeof(region));
   }

   hr = S_FALSE;
   if (!prepare_own_pass(dev, dst->storage, &src->storage)) {
      hr = FAILED(dev->lost) ? dev->lost : E_OUTOFMEMORY;
   } else if (native_begin(dev, words, {dst->mipWidth(level), dst->mipHeight(level)}, layers)) {
      const VkRect2D area = {{target.left, target.top}, {UINT(target.right - target.left), UINT(target.bottom - target.top)}};
      const VkViewport viewport = {float(target.left), float(target.top), float(area.extent.width),
                                   float(area.extent.height), 0.0f, 1.0f};
      if (dev->dirty & DIRTY_STATIC)
         native_static(dev);
      dev->dirty &= ~DIRTY_STATIC;
      native_plain(dev, format_info(dst->format)->flags & FMT_ALPHA_ONE ? 0x7 : 0xf);
      native_viewports(dev, 1, &viewport);
      native_scissors(dev, 1, &area);
      native_vertex_input(dev, 0, nullptr, 0, nullptr);
      native_shaders(dev, vertex, pixel);
      dev->native.next = native_constant_buffer(dev->hardware, native_room(dev, NATIVE_CONSTANT_BUFFER_WORDS),
                                                gm20b::GROUP_VS, native_slot(0), constants.address(), sizeof(region));
      {
         HandleWriter handles(dev, VK_NULL_HANDLE);
         handles.set(direct_sampler_binding(dev, STAGE_PS, 0), dev->vk.Binding.get_sampler_handle(sampler));
         handles.set(direct_srv_binding(dev, STAGE_PS, 0), view->texture);
      }
      native_draw<false>(dev, 3, layers, 4 * (input.subresource % src->mips), 0, input.subresource / src->mips << 11);
      /* No shader of the application's has been in this draw. */
      dev->stats.gm20bBound(false, false);
      ++dev->stats.draws;
      ++dev->stats.renderPasses;
      ++dev->stats.nativeBlits;
      native_end(dev);
      native_blit_done(dev, rotation);
      hr = S_OK;
   }
   if (part)
      slice_release(dev, part, dev->recordingSeq());
   return hr;
}

static BlitRegion blit_region(const Resource *res, UINT subresource, const RECT &part)
{
   const float width = float(res->mipWidth(subresource % res->mips)), height = float(res->mipHeight(subresource % res->mips));
   return {part.left / width, part.top / height, (part.right - part.left) / width, (part.bottom - part.top) / height};
}

static bool sampled_color(const Resource *res, uint32_t flags)
{
   return res->kind == ResKind::Image && res->imageType == VK_IMAGE_TYPE_2D && res->aspects == VK_IMAGE_ASPECT_COLOR_BIT &&
          (res->bind & (D3D10_DDI_BIND_PRESENT | D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE)) &&
          !(flags & (FMT_UINT | FMT_SINT | FMT_TYPELESS));
}

HRESULT native_color_blit(Device *dev, Resource *dst, UINT dstSub, const RECT &target,
                          Resource *src, UINT srcSub, const RECT &source)
{
   if (!sampled_color(src, format_info(src->format)->flags) || !sampled_color(dst, format_info(dst->format)->flags) ||
       src->storage.image == dst->storage.image)
      return S_FALSE;
   const bool linear = target.right - target.left != source.right - source.left ||
                       target.bottom - target.top != source.bottom - source.top;
   return native_blit(dev, {src, srcSub, src->vkFormat}, blit_region(src, srcSub, source),
                      {dst, dstSub, dst->vkFormat}, target, 0, linear);
}

/* Each level from the one before it, in the format of the view: in that of the
 * image the texels of a typeless one could be on another curve. */
HRESULT native_mips(Device *dev, const View *view)
{
   Resource *res = view->res;
   const VkImageSubresourceRange &range = view->info.subresourceRange;
   if (!sampled_color(res, view->formatFlags))
      return S_FALSE;
   const UINT first = range.baseArrayLayer * res->mips + range.baseMipLevel;
   for (UINT i = 1; i < range.levelCount; ++i) {
      const UINT mip = range.baseMipLevel + i;
      const HRESULT hr = native_blit(dev, {res, first + i - 1, view->info.format}, {}, {res, first + i, view->info.format},
                                     {0, 0, LONG(res->mipWidth(mip)), LONG(res->mipHeight(mip))}, 0, true, range.layerCount);
      if (hr != S_OK)
         return hr;
   }
   return S_OK;
}

/* ---- Passes of NVK's ---- */

static HRESULT draw_blit(Device *dev, BlitImage input, const RECT *source,
                         BlitImage output, const RECT &target, UINT rotation)
{
   const auto [src, srcSub, source_format] = input;
   const auto [dst, dstSub, target_format] = output;
   if (dst->storage.tiling == VK_IMAGE_TILING_LINEAR && !dst->storage.win32ColorTarget)
      return DXGI_ERROR_UNSUPPORTED;
   if (src->imageType != VK_IMAGE_TYPE_2D ||
       dst->imageType != VK_IMAGE_TYPE_2D || src->storage.image == dst->storage.image ||
       !(src->bind & (D3D10_DDI_BIND_PRESENT | D3D10_DDI_BIND_RENDER_TARGET |
                      D3D10_DDI_BIND_SHADER_RESOURCE)) ||
       !(dst->bind & D3D10_DDI_BIND_RENDER_TARGET))
      return DXGI_ERROR_UNSUPPORTED;
#ifdef TGD3D_RED_PRIMARY_CONTROL
   if (rotation) return red_primary_clear(dev, dst, dstSub);
#endif
   if (source_format == VK_FORMAT_UNDEFINED || target_format == VK_FORMAT_UNDEFINED ||
       /* Float/display conversion needs DXGI's implicit gamma conversion. It
        * is not advertised as implemented by this bounded rotation path. */
       ((source_format == VK_FORMAT_R16G16B16A16_SFLOAT) !=
        (target_format == VK_FORMAT_R16G16B16A16_SFLOAT)))
      return DXGI_ERROR_UNSUPPORTED;
   const UINT imageWidth = src->mipWidth(srcSub % src->mips);
   const UINT imageHeight = src->mipHeight(srcSub % src->mips);
   const UINT sw = source ? source->right - source->left : imageWidth;
   const UINT sh = source ? source->bottom - source->top : imageHeight;
   const BlitRegion region = source ? blit_region(src, srcSub, *source) : BlitRegion();
   const UINT dw = target.right - target.left, dh = target.bottom - target.top;
   const bool quarter = rotation & 1;
   const bool scaled = dw != (quarter ? sh : sw) || dh != (quarter ? sw : sh);
   HRESULT hr = native_blit(dev, input, region, output, target, rotation, scaled);
   if (hr != S_FALSE) {
      if (hr == S_OK)
         dev->stats.copyBytes += (uint64_t)dw * dh * format_info(dst->format)->bytes;
      return hr;
   }
   hr = blit_shaders(dev, rotation);
   const BlitView *source_view = nullptr, *target_view = nullptr;
   if (SUCCEEDED(hr)) hr = blit_view(dev, src, srcSub, true, source_format, &source_view);
   if (SUCCEEDED(hr)) hr = blit_view(dev, dst, dstSub, false, target_format, &target_view);
   if (FAILED(hr)) return hr;
   /* Split before allocating descriptors: a split retires the old pools. */
   VkCommandBuffer cmd = cmd_begin(dev, &dst->storage);
   if (!cmd) return FAILED(dev->lost) ? dev->lost : E_OUTOFMEMORY;
   VkDescriptorSet set = alloc_descriptor_snapshot(dev, dev->directSrvs ? dev->blitSetLayout :
                                                                          dev->setLayouts[SET_TEX]);
   if (!set) return FAILED(dev->lost) ? dev->lost : E_OUTOFMEMORY;

   VkDescriptorImageInfo images[] = {
      {scaled ? dev->defaultSampler : dev->blitPointSampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED},
      {VK_NULL_HANDLE, source_view->handle, VK_IMAGE_LAYOUT_GENERAL},
   };
   VkWriteDescriptorSet writes[2] = {};
   for (UINT i = 0; i < 2; i++) {
      writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[i].dstSet = set;
      writes[i].dstBinding = blit_binding(i != 0);
      writes[i].descriptorCount = 1;
      writes[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
      writes[i].pImageInfo = &images[i];
   }
   dev->vk.UpdateDescriptorSets(dev->vkdev, 2, writes, 0, nullptr);
   image_use(dev, src->storage, false);
   barrier_for_read(dev, src->storage.writeSerial);
   image_use(dev, dst->storage, true);
   cmd = cmd_draw(dev);
   if (!cmd) return FAILED(dev->lost) ? dev->lost : E_OUTOFMEMORY;
   const auto &vk = dev->vk;
   VkRenderingAttachmentInfo attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
   attachment.imageView = target_view->handle;
   attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
   attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
   VkRenderingInfo render = {VK_STRUCTURE_TYPE_RENDERING_INFO};
   render.renderArea = {{target.left, target.top}, {dw, dh}};
   render.layerCount = 1;
   render.colorAttachmentCount = 1;
   render.pColorAttachments = &attachment;
   vk.CmdBeginRendering(cmd, &render);
   VkShaderStageFlagBits stages[5] = {VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
   VkShaderEXT shaders[5] = {dev->blitVertex[rotation], dev->blitFragment};
   UINT count = 2;
   if (dev->caps->geometryShader) stages[count++] = VK_SHADER_STAGE_GEOMETRY_BIT;
   if (dev->caps->tessellationShader) {
      stages[count++] = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
      stages[count++] = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
   }
   vk.CmdBindShadersEXT(cmd, count, stages, shaders);
   vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, dev->blitPipelineLayout,
                           SET_TEX, 1, &set, 0, nullptr);
   vk.CmdPushConstants(cmd, dev->blitPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT,
                       0, sizeof(region), &region);
   vk.CmdSetVertexInputEXT(cmd, 0, nullptr, 0, nullptr);
   vk.CmdSetPrimitiveTopology(cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
   vk.CmdSetPrimitiveRestartEnable(cmd, VK_FALSE);
   vk.CmdSetRasterizerDiscardEnable(cmd, VK_FALSE);
   vk.CmdSetRasterizationSamplesEXT(cmd, VK_SAMPLE_COUNT_1_BIT);
   if (dev->caps->sampleLocations) vk.CmdSetSampleLocationsEnableEXT(cmd, VK_FALSE);
   vk.CmdSetPolygonModeEXT(cmd, VK_POLYGON_MODE_FILL);
   vk.CmdSetCullMode(cmd, VK_CULL_MODE_NONE);
   vk.CmdSetFrontFace(cmd, VK_FRONT_FACE_COUNTER_CLOCKWISE);
   vk.CmdSetLineWidth(cmd, 1.0f);
   vk.CmdSetDepthBiasEnable(cmd, VK_FALSE);
   vk.CmdSetDepthClampEnableEXT(cmd, VK_FALSE);
   vk.CmdSetDepthClipEnableEXT(cmd, VK_TRUE);
   vk.CmdSetDepthBoundsTestEnable(cmd, VK_FALSE);
   vk.CmdSetDepthTestEnable(cmd, VK_FALSE);
   vk.CmdSetDepthWriteEnable(cmd, VK_FALSE);
   vk.CmdSetStencilTestEnable(cmd, VK_FALSE);
   vk.CmdSetAlphaToCoverageEnableEXT(cmd, VK_FALSE);
   vk.CmdSetAlphaToOneEnableEXT(cmd, VK_FALSE);
   vk.CmdSetLogicOpEnableEXT(cmd, VK_FALSE);
   const VkSampleMask sample_mask = ~0u;
   vk.CmdSetSampleMaskEXT(cmd, VK_SAMPLE_COUNT_1_BIT, &sample_mask);
   const VkBool32 blend = VK_FALSE;
   const VkColorBlendEquationEXT replace = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                           VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
   const VkColorComponentFlags mask = (format_info(dst->format)->flags & FMT_ALPHA_ONE) ? 0x7 : 0xf;
   vk.CmdSetColorBlendEnableEXT(cmd, 0, 1, &blend);
   vk.CmdSetColorBlendEquationEXT(cmd, 0, 1, &replace);
   vk.CmdSetColorWriteMaskEXT(cmd, 0, 1, &mask);
   if (dev->caps->transformFeedback && vk.CmdSetRasterizationStreamEXT)
      vk.CmdSetRasterizationStreamEXT(cmd, 0);
   const VkViewport viewport = {(float)target.left, (float)target.top,
                                 (float)dw, (float)dh, 0.0f, 1.0f};
   vk.CmdSetViewportWithCount(cmd, 1, &viewport);
   vk.CmdSetScissorWithCount(cmd, 1, &render.renderArea);
   vk.CmdDraw(cmd, 3, 1, 0, 0);
   if (trace_timing_enabled()) ++dev->stats.draws;
   vk.CmdEndRendering(cmd);
   // The internal copy is outside D3D queries and must not leak dynamic state.
   dev->dirty = DIRTY_ALL;
   for (auto &stage : dev->stage) { stage.bound = VK_NULL_HANDLE; stage.cbDirty = ~0u; stage.textures_changed(); }
   dev->textureSet = dev->texelBufferSet = VK_NULL_HANDLE;
   if (trace_timing_enabled()) ++dev->stats.renderPasses;
   ++dev->stats.otherBlits;
   dev->stats.copyBytes += (uint64_t)dw * dh * format_info(dst->format)->bytes;
   return S_OK;
}

HRESULT rotated_blit(Device *dev, const DXGI_DDI_ARG_BLT *args, const RECT *source)
{
   const UINT rotation = (UINT)args->Rotate - (UINT)DXGI_DDI_MODE_ROTATION_IDENTITY;
   if (rotation < 1 || rotation > 3) return DXGI_ERROR_UNSUPPORTED;
   auto *src = reinterpret_cast<Resource *>(args->hSrcResource);
   auto *dst = reinterpret_cast<Resource *>(args->hDstResource);
   const RECT target{LONG(args->DstLeft), LONG(args->DstTop), LONG(args->DstRight), LONG(args->DstBottom)};
   return draw_blit(dev, {src, args->SrcSubresource, blit_format(src)}, source,
                    {dst, args->DstSubresource, blit_format(dst)}, target, rotation);
}

HRESULT blit_bgra_targets(Device *dev, Resource *dst, UINT dstSub, const RECT &target,
                          Resource *src, UINT srcSub, const RECT &source)
{
   // image_create makes the sRGB twin mutable for present/color targets.
   const auto bgra_view = [](const Resource *r) {
      const auto *info = format_info(r->format);
      return info && info->vk == r->vkFormat &&
         (r->vkFormat == VK_FORMAT_B8G8R8A8_UNORM ||
          (r->vkFormat == VK_FORMAT_B8G8R8A8_SRGB &&
           (r->bind & (D3D10_DDI_BIND_PRESENT | D3D10_DDI_BIND_RENDER_TARGET))));
   };
   if (!bgra_view(src) || !bgra_view(dst))
      return DXGI_ERROR_UNSUPPORTED;
   const auto valid_region = [](const Resource *r, UINT sub, const RECT &rect) {
      if (sub >= r->subresources()) return false;
      const UINT mip = sub % r->mips;
      return rect.left >= 0 && rect.top >= 0 && rect.right > rect.left && rect.bottom > rect.top &&
         UINT(rect.right) <= r->mipWidth(mip) && UINT(rect.bottom) <= r->mipHeight(mip);
   };
   if (!valid_region(src, srcSub, source) || !valid_region(dst, dstSub, target))
      return DXGI_ERROR_INVALID_CALL;
   if (resource_is_offered(src) || resource_is_offered(dst))
      return DXGI_ERROR_INVALID_CALL;
   return draw_blit(dev, {src, srcSub, VK_FORMAT_B8G8R8A8_UNORM}, &source,
                    {dst, dstSub, VK_FORMAT_B8G8R8A8_UNORM}, target, 0);
}

}
