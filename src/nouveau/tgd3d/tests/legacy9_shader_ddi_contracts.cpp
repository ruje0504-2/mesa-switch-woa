/* SPDX-License-Identifier: MIT
 * Real D3D9 DDI -> SM1/2/3 -> shared compiler/cache/retirement, counting backend.
 * A CPU contract: no actual Vulkan/WDDM device, pixels, or runtime acceptance.
 */
#include "tgd3d_legacy9.h"
#include "tgd3d_shader_shortcut.h"
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_constants.h"
#include "tgd3d_legacy9_sampler.h"
#include "tgd3d_legacy9_blend.h"
#include "tgd3d_legacy9_depth.h"
#include "tgd3d_legacy9_fixed.h"
#include "tgd3d_legacy9_queue.h"
#include "call_queue_test.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <thread>

void shader_cache_fail_next_new();
int program_fail_new_after(int count);
long program_live_allocations();
long program_own_allocations();
void program_hand_on(void *block, size_t bytes);
size_t program_block_bytes(void *block);

namespace {
using namespace tgd3d;
using namespace tgd3d::legacy9;
std::atomic<unsigned> checks;
unsigned creates, destroys, attempts;
uint64_t completed;
VkResult backendResult;
#define CHECK(x) do { checks.fetch_add(1, std::memory_order_relaxed); if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

struct Fixture {
   Adapter adapter;
   Device device;
   LegacyDevice legacy;
   D3DDDI_DEVICEFUNCS table{};
   Fixture() {
      device.adapter = &adapter;
      device.caps = &adapter.vk.caps;
      device.vkdev = (VkDevice)(uintptr_t)1;
      device.fence = (VkSemaphore)(uintptr_t)1;
      adapter.vk.caps.cbSlots = D3D_CB_SLOTS;
      adapter.vk.caps.scalarBlockLayout = true;
      adapter.vk.shaderProgramInterning = true;
      adapter.vk.graphicsShaderShortcut = true;
      legacy.slot.state = &device;
      shader_fill_table(&legacy.graphics, CommonDdi::Locked);
      install_draw_functions(&table);
      device.vk.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT *info,
                                     const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
         ++attempts; *out = VK_NULL_HANDLE;
         CHECK(count == 1 && info->codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT && info->codeSize > 20);
         CHECK(*static_cast<const uint32_t *>(info->pCode) == 0x07230203);
         if (backendResult != VK_SUCCESS) return backendResult;
         *out = (VkShaderEXT)(uintptr_t)(++creates);
         return VK_SUCCESS;
      };
      device.vk.DestroyShaderEXT = [](VkDevice, VkShaderEXT handle, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(handle); ++destroys;
      };
      device.vk.GetShaderBinaryDataEXT = [](VkDevice, VkShaderEXT, size_t *, void *) VKAPI_CALL {
         return VK_ERROR_FEATURE_NOT_PRESENT; // No disk binary in this fixture.
      };
      device.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *value) VKAPI_CALL {
         *value = completed; return VK_SUCCESS;
      };
      device.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY { CHECK(false); };
   }
   // For what a test writes itself although it takes a DDI call to change it:
   // the DDI entry of such a call has every draw look at all of its state.
   void changed() { legacy.stale = STALE_ALL; }
   ~Fixture() {
      destroy_shader_state(&legacy);
      retire(&device, true);
      CHECK(device.shaderPrograms.empty() && !device.retiredShaderPrograms);
      adapter.vk.close();
   }
};

// CPU transport substitutes only allocation/map and the final GPU dispatch.
// Keep the production legacy DDI, shader compiler, and common state setters.
struct NativeIo {
   LegacyDevice *owner = nullptr;
   std::unordered_map<Resource *, std::vector<BYTE>> memory;
   std::unordered_map<Resource *, std::vector<std::vector<BYTE>>> images;
   std::unordered_map<View *, UINT> imageViews;
   std::vector<UINT> imageUpdateSubresources, imageUpdateDepthPitches;
   std::vector<D3D10_DDI_BOX> imageUpdateBoxes;
   UINT imageCreateAttempts = 0, imageCreates = 0, imageDestroys = 0, viewCreates = 0, viewDestroys = 0;
   bool failImageCreate = false, failViewCreate = false, failCopy = false, failReadMap = false;
   UINT imageCopies = 0, readMaps = 0, writeMaps = 0, targetViews = 0;
   HANDLE lastRuntimeResource = nullptr;
   UINT lastMisc = 0;
   Resource *openedSource = nullptr;
   std::array<float, 9> expected{};
   UINT cbMapAttempts = 0, vertexMaps = 0, draws = 0, failReplacementAt = 0;
   UINT noOverwrites = 0, vertexDiscards = 0;
   UINT indexDiscards = 0, indexAppends = 0;
   bool failIndexMap = false, tearingDownDraw = false;
   UINT16 *changeIndexOnMap = nullptr;
   UINT samplerCreates = 0, samplerDestroys = 0, textureUploads = 0;
   UINT residentCreateAttempts = 0, residentCreates = 0, residentDestroys = 0;
   UINT immutableVertexCreateAttempts = 0;
   UINT bufferUpdateAttempts = 0, bufferUpdates = 0, bufferRenames = 0, expectedStride = 12, expectedOffset = 0;
   uint64_t bufferUploadBytes = 0;
   std::vector<std::pair<UINT, UINT>> bufferBoxes; // Of each update, first to last byte.
   std::unordered_map<Resource *, std::vector<BYTE>> mappedBuffers;
   bool drawsInFlight = false; // Otherwise the GPU is done with each draw at once.
   bool failBufferCreate = false, failBufferUpload = false, failBufferUnmap = false;
   UINT indexedDraws = 0, indexCreates = 0, indexDestroys = 0, indexUpdates = 0;
   UINT expectedIndexSize = 2, expectedIndexOffset = 0;
   INT expectedIndexBase = 0;
   bool failIndexCreate = false, failIndexUpload = false;
   D3D10_DDI_SAMPLER_DESC lastSampler{};
   std::unordered_map<Sampler *, D3D10_DDI_SAMPLER_DESC> samplerDescriptions;
   bool failConstantMap = false, failSamplerCreate = false, failTextureUpload = false;
   bool emptyConstantMap = false; // Succeeds without any memory to write to.
   bool failVertexMap = false;
};
NativeIo *nativeIo;

// The storage of a reusable buffer is only ever written. Hand out a marker
// instead of its contents and take over whatever differs from it, so that a
// read or a missing upload after a change of storage shows in the draw. No
// test data contains the marker.
constexpr BYTE unwritten = 0xa5;

void map_resident(Resource *r, D3D10_DDI_MAP mode, D3D10DDI_MAPPED_SUBRESOURCE *out)
{
   const bool index = r->bind == D3D10_DDI_BIND_INDEX_BUFFER;
   ++nativeIo->bufferUpdateAttempts;
   if (nativeIo->failBufferUpload || (index && nativeIo->failIndexUpload)) {
      nativeIo->failBufferUpload = nativeIo->failIndexUpload = false;
      nativeIo->owner->error = E_OUTOFMEMORY;
      return;
   }
   auto &bytes = nativeIo->memory.at(r);
   if (mode == D3D10_DDI_MAP_WRITE_DISCARD) {
      // Only storage which a draw may still read is replaced.
      CHECK(r->sliceLastUse > nativeIo->owner->slot.state->completedCache);
      ++nativeIo->bufferRenames;
      r->sliceLastUse = 0;
      std::fill(bytes.begin(), bytes.end(), 0xcd);
   }
   const auto [it, fresh] = nativeIo->mappedBuffers.emplace(r, std::vector<BYTE>(bytes.size(), unwritten));
   CHECK(fresh);
   out->pData = it->second.data();
}

void APIENTRY unmap_buffer(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE h, UINT)
{
   auto *r = static_cast<Resource *>(h.pDrvPrivate);
   CHECK(nativeIo->memory.count(r));
   const auto it = nativeIo->mappedBuffers.find(r);
   if (it == nativeIo->mappedBuffers.end()) return;
   if (nativeIo->failBufferUnmap) { // Nothing arrives.
      nativeIo->failBufferUnmap = false;
      nativeIo->mappedBuffers.erase(it);
      nativeIo->owner->error = E_OUTOFMEMORY;
      return;
   }
   auto &bytes = nativeIo->memory.at(r);
   UINT first = UINT_MAX, end = 0;
   for (size_t i = 0; i < bytes.size(); ++i) {
      if (it->second[i] == unwritten) continue;
      bytes[i] = it->second[i];
      first = std::min(first, UINT(i));
      end = UINT(i) + 1;
      ++nativeIo->bufferUploadBytes;
   }
   nativeIo->mappedBuffers.erase(it);
   CHECK(first < end);
   nativeIo->bufferBoxes.emplace_back(first, end);
   ++nativeIo->bufferUpdates;
   if (r->bind == D3D10_DDI_BIND_INDEX_BUFFER) ++nativeIo->indexUpdates;
}

// What the storage of a buffer lacks of its CPU store.
using Ranges = std::vector<std::pair<uint32_t, uint32_t>>;
Ranges missing(const Surface *buffer)
{
   Ranges result;
   const auto &upload = buffer->bufferUpload;
   upload.missing(upload.lacks(0, buffer->width), [&](uint32_t first, uint32_t end) { result.emplace_back(first, end); });
   return result;
}

bool lacks_only(const Surface *buffer, uint32_t first, uint32_t end) { return missing(buffer) == Ranges{{first, end}}; }

const IndexBounds *known_bounds(const Surface *buffer, UINT start, UINT count)
{
   const IndexBoundsCache::Window window{buffer->bufferUpload.contentVersion, start * buffer->indexSize, count};
   const auto *known = buffer->indexBounds.find(window);
   return known ? known : buffer->indexBounds.find_displaced(window);
}

void APIENTRY cpu_map(D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE handle, UINT subresource,
                     D3D10_DDI_MAP mode, UINT, D3D10DDI_MAPPED_SUBRESOURCE *out)
{
   auto *r = static_cast<Resource *>(handle.pDrvPrivate);
   CHECK(subresource == 0 && nativeIo->memory.count(r));
   CHECK(mode == D3D10_DDI_MAP_WRITE_DISCARD ||
         ((r->bind == D3D10_DDI_BIND_VERTEX_BUFFER || r->bind == D3D10_DDI_BIND_INDEX_BUFFER) && mode == D3D10_DDI_MAP_WRITE_NOOVERWRITE));
   if (r->usage == D3D10_DDI_USAGE_DEFAULT) {
      map_resident(r, mode, out);
      return;
   }
   if (r->bind == D3D10_DDI_BIND_CONSTANT_BUFFER) {
      ++nativeIo->cbMapAttempts;
      // A discard can replace the storage before mapping it fails.
      auto &bytes = nativeIo->memory.at(r);
      std::fill(bytes.begin(), bytes.end(), 0xcd);
      if (nativeIo->failConstantMap) {
         nativeIo->failConstantMap = false;
         nativeIo->owner->error = E_OUTOFMEMORY;
         return;
      }
      if (nativeIo->emptyConstantMap) {
         nativeIo->emptyConstantMap = false;
         out->pData = nullptr;
         return;
      }
   } else if (r->bind == D3D10_DDI_BIND_INDEX_BUFFER) {
      if (nativeIo->changeIndexOnMap) {
         *nativeIo->changeIndexOnMap = UINT16_MAX;
         nativeIo->changeIndexOnMap = nullptr;
      }
      if (mode == D3D10_DDI_MAP_WRITE_NOOVERWRITE) ++nativeIo->indexAppends;
      else {
         ++nativeIo->indexDiscards;
         auto &bytes = nativeIo->memory.at(r);
         std::fill(bytes.begin(), bytes.end(), 0xcd);
      }
      if (nativeIo->failIndexMap) {
         nativeIo->failIndexMap = false;
         nativeIo->owner->error = E_OUTOFMEMORY;
         return;
      }
   } else {
      ++nativeIo->vertexMaps;
      if (mode == D3D10_DDI_MAP_WRITE_NOOVERWRITE) ++nativeIo->noOverwrites;
      else {
         ++nativeIo->vertexDiscards;
         auto &bytes = nativeIo->memory.at(r);
         std::fill(bytes.begin(), bytes.end(), 0xcd);
      }
      if (nativeIo->failVertexMap) {
         nativeIo->failVertexMap = false;
         nativeIo->owner->error = E_OUTOFMEMORY;
         return;
      }
   }
   out->pData = nativeIo->memory.at(r).data();
}

// constants_replace(): other storage with these bytes and nothing else, or none.
HRESULT cpu_replace(Device *dev, uint32_t stage, uint32_t slot, Resource *r, const void *data, uint32_t count)
{
   CHECK(dev == nativeIo->owner->slot.state && (stage == STAGE_VS || stage == STAGE_PS) && slot == UINT(ShaderBuffer::Float));
   auto &bytes = nativeIo->memory.at(r);
   CHECK(r->bind == D3D10_DDI_BIND_CONSTANT_BUFFER && count && !(count & 15) && count <= bytes.size());
   ++nativeIo->cbMapAttempts;
   if (nativeIo->failConstantMap || nativeIo->cbMapAttempts == nativeIo->failReplacementAt) {
      nativeIo->failConstantMap = false;
      return nativeIo->owner->error = E_OUTOFMEMORY;
   }
   std::fill(bytes.begin(), bytes.end(), 0xcd);
   std::memcpy(bytes.data(), data, count);
   return S_OK;
}

// texture_replace(): binds the same as the two functions of the table do.
bool texturesAtOnce;
void cpu_texture(Device *dev, uint32_t stage, uint32_t slot, View *view, uint32_t samplerSlot, Sampler *sampler)
{
   const LegacyDevice &legacy = *nativeIo->owner;
   CHECK(dev == legacy.slot.state && (stage == STAGE_VS || stage == STAGE_PS) && slot / 3 == samplerSlot);
   const D3D10DDI_HSHADERRESOURCEVIEW srv{view};
   const D3D10DDI_HSAMPLER state{sampler};
   const bool vertex = stage == STAGE_VS;
   (vertex ? legacy.graphics.pfnVsSetShaderResources : legacy.graphics.pfnPsSetShaderResources)({dev}, slot, 1, &srv);
   (vertex ? legacy.graphics.pfnVsSetSamplers : legacy.graphics.pfnPsSetSamplers)({dev}, samplerSlot, 1, &state);
}

// Where the GPU finds the first vertex. A draw may reach it through the binding
// or through its own first (or base) vertex; `first` is what the draw adds.
bool stream_offset(const VertexBinding &vb, UINT expected, int64_t first)
{
   // Copies in the ring are already rebased: they begin where the binding does
   // or, as elements of one array, somewhere behind the start of the ring.
   return vb.buffer && (vb.buffer->usage == D3D10_DDI_USAGE_DYNAMIC ?
      !expected && (first ? first > 0 && !vb.offset : !(vb.offset & 15)) : int64_t(vb.offset) + first * vb.stride == expected);
}
// Copies may keep the distance of their vertices or leave out what is not read.
bool stream_stride(const VertexBinding &vb, UINT expected)
{
   return vb.stride == expected || (vb.buffer->usage == D3D10_DDI_USAGE_DYNAMIC && vb.stride > expected && vb.stride <= 2 * expected);
}

void cpu_draw(D3D10DDI_HDEVICE h, UINT count, UINT start, INT base, bool indexed)
{
   auto *d = D(h);
   CHECK(count == 3 && d->inputLayout && d->inputLayout->count == 1);
   CHECK(d->inputLayout->elements[0].Format == DXGI_FORMAT_R32G32B32_FLOAT && d->inputLayout->registerMask == 1);
   CHECK(d->stage[STAGE_VS].shader && d->stage[STAGE_PS].shader && d->stage[STAGE_VS].shader->legacy);
   const auto &source = d->stage[STAGE_VS].shader->legacy;
   CHECK(source->identity().size() == 20 + source->code().size() * 4);
   CHECK(d->viewports[0].TopLeftX == 0.5f && d->viewports[0].TopLeftY == 0.5f);
   CHECK(d->rasterizer && d->rasterizer->desc.ScissorEnable);
   const auto &vb = d->vb[0];
   const int64_t first = indexed ? int64_t(base) - nativeIo->expectedIndexBase : int64_t(start);
   CHECK(stream_offset(vb, nativeIo->expectedOffset, first) && stream_stride(vb, nativeIo->expectedStride) && nativeIo->memory.count(vb.buffer));
   if (nativeIo->drawsInFlight) vb.buffer->sliceLastUse = d->recordingSeq();
   const auto &bytes = nativeIo->memory.at(vb.buffer);
   if (indexed) {
      CHECK(d->indexBuffer && nativeIo->memory.count(d->indexBuffer));
      CHECK(d->indexOffset + start * nativeIo->expectedIndexSize == nativeIo->expectedIndexOffset);
      if (nativeIo->drawsInFlight) d->indexBuffer->sliceLastUse = d->recordingSeq();
      CHECK(d->indexFormat == (nativeIo->expectedIndexSize == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT));
   } // A plain draw does not care whether an index buffer is bound.
   for (UINT i = 0; i < 3; ++i) {
      int64_t vertex = first + i;
      if (indexed) {
         const auto &indices = nativeIo->memory.at(d->indexBuffer);
         const size_t at = d->indexOffset + size_t(start + i) * nativeIo->expectedIndexSize;
         CHECK(at + nativeIo->expectedIndexSize <= indices.size());
         UINT value = 0;
         std::memcpy(&value, indices.data() + at, nativeIo->expectedIndexSize);
         vertex = int64_t(value) + base;
         CHECK(vertex >= 0);
      }
      const uint64_t offset = vb.offset + uint64_t(vertex) * vb.stride + d->inputLayout->elements[0].AlignedByteOffset;
      CHECK(offset + 12 <= bytes.size());
      CHECK(!std::memcmp(bytes.data() + size_t(offset), nativeIo->expected.data() + 3 * i, 12));
   }
   ++nativeIo->draws;
   if (indexed) ++nativeIo->indexedDraws;
}

struct NativeFixture : Fixture {
   NativeIo io;
   Surface target{};
   NativeFixture() {
      nativeIo = &io;
      io.owner = &legacy;
      target.owner = &legacy;
      target.width = 96;
      target.height = 64;
      target.format = DXGI_FORMAT_R8G8B8A8_UNORM;
      adapter.vk.caps.maxImageDimension2D = 16384;
      adapter.vk.caps.maxImageDimension3D = 2048;
      adapter.vk.caps.maxSamplerAnisotropy = 16;
      adapter.vk.caps.maxSamplerLodBias = 16;
      adapter.vk.caps.nonSeamlessCubeMap = true;
      adapter.vk.caps.formatA4R4G4B4 = true;
      adapter.vk.caps.textureCompressionBC = true;
      legacy.targets[0] = &target;
      state_fill_table(&legacy.graphics, CommonDdi::Locked);
      legacy.graphics.pfnCreateResource = [](D3D10DDI_HDEVICE d, const D3D10DDIARG_CREATERESOURCE *desc,
                                             D3D10DDI_HRESOURCE h, D3D10DDI_HRTRESOURCE rt) APIENTRY {
         if (desc->ResourceDimension != D3D10DDIRESOURCE_BUFFER) {
            CHECK(desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURE2D || desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE ||
                  desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D);
            CHECK(desc->Usage == D3D10_DDI_USAGE_STAGING ? !desc->BindFlags :
               desc->Usage == D3D10_DDI_USAGE_DEFAULT && (desc->BindFlags & D3D10_DDI_BIND_SHADER_RESOURCE));
            CHECK(desc->ArraySize == (desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE ? 6u : 1u));
            CHECK(desc->MipLevels && desc->SampleDesc.Count == 1 &&
               (desc->Usage == D3D10_DDI_USAGE_STAGING ? desc->MapFlags != 0 : !desc->MapFlags));
            ++nativeIo->imageCreateAttempts;
            nativeIo->lastRuntimeResource = rt.handle;
            nativeIo->lastMisc = desc->MiscFlags;
            if (nativeIo->failImageCreate) {
               nativeIo->failImageCreate = false;
               nativeIo->owner->error = E_OUTOFMEMORY;
               return;
            }
            auto *r = new (h.pDrvPrivate) Resource();
            r->dev = D(d);
            r->bind = desc->BindFlags;
            r->usage = desc->Usage;
            r->dim = desc->ResourceDimension;
            r->cube = r->dim == D3D10DDIRESOURCE_TEXTURECUBE;
            r->kind = ResKind::Image;
            r->width = desc->pMipInfoList[0].TexelWidth;
            r->height = desc->pMipInfoList[0].TexelHeight;
            r->depth = desc->pMipInfoList[0].TexelDepth;
            r->mips = desc->MipLevels;
            r->arraySize = desc->ArraySize;
            r->format = desc->Format;
            const auto *format = format_info(r->format);
            const UINT texelBytes = format->bytes, block = (format->flags & FMT_BC) ? 4 : 1;
            std::vector<std::vector<BYTE>> contents(r->subresources());
            for (UINT sub = 0; sub < r->subresources(); ++sub) {
               const UINT mip = sub % r->mips, width = std::max(1u, r->width >> mip), height = std::max(1u, r->height >> mip);
               CHECK(desc->pMipInfoList[mip].TexelWidth == width && desc->pMipInfoList[mip].TexelHeight == height);
               const UINT columns = texture_blocks(width, block), rows = texture_blocks(height, block);
               const D3D10_DDIARG_SUBRESOURCE_UP up = desc->pInitialDataUP ? desc->pInitialDataUP[sub] : D3D10_DDIARG_SUBRESOURCE_UP{};
               CHECK(!up.pSysMem || up.SysMemPitch >= columns * texelBytes);
               const UINT depth = r->dim == D3D10DDIRESOURCE_TEXTURE3D ? std::max(1u, r->depth >> mip) : 1;
               CHECK(desc->pMipInfoList[mip].TexelDepth == depth && (!up.pSysMem || depth == 1 || up.SysMemSlicePitch >= columns * rows * texelBytes));
               contents[sub].resize(columns * rows * depth * texelBytes);
               for (UINT z = 0; up.pSysMem && z < depth; ++z)
                  for (UINT y = 0; y < rows; ++y)
                     std::memcpy(contents[sub].data() + (z * rows + y) * columns * texelBytes,
                        static_cast<const BYTE *>(up.pSysMem) + z * up.SysMemSlicePitch + y * up.SysMemPitch, columns * texelBytes);
            }
            CHECK(nativeIo->images.emplace(r, std::move(contents)).second);
            ++nativeIo->imageCreates;
            return;
         }
         CHECK(desc->Usage == D3D10_DDI_USAGE_DYNAMIC || desc->Usage == D3D10_DDI_USAGE_DEFAULT ||
            desc->Usage == D3D10_DDI_USAGE_IMMUTABLE);
         if (desc->Usage != D3D10_DDI_USAGE_DYNAMIC) {
            ++nativeIo->residentCreateAttempts;
            if (desc->Usage == D3D10_DDI_USAGE_IMMUTABLE) {
               ++nativeIo->immutableVertexCreateAttempts;
               CHECK(desc->BindFlags == D3D10_DDI_BIND_VERTEX_BUFFER &&
                  desc->pMipInfoList[0].TexelWidth == sizeof(uint32_t));
            }
            CHECK((desc->BindFlags == D3D10_DDI_BIND_VERTEX_BUFFER || desc->BindFlags == D3D10_DDI_BIND_INDEX_BUFFER) &&
               !desc->MapFlags && (desc->pInitialDataUP || nativeIo->owner->queued));
            if (nativeIo->failBufferCreate || (desc->BindFlags == D3D10_DDI_BIND_INDEX_BUFFER && nativeIo->failIndexCreate)) {
               nativeIo->failBufferCreate = nativeIo->failIndexCreate = false;
               nativeIo->owner->error = E_OUTOFMEMORY;
               return;
            }
         }
         auto *r = new (h.pDrvPrivate) Resource();
         r->dev = D(d);
         r->bind = desc->BindFlags;
         r->usage = desc->Usage;
         r->dim = desc->ResourceDimension;
         r->kind = ResKind::Buffer;
         r->size = r->width = desc->pMipInfoList[0].TexelWidth;
         CHECK(r->bind == D3D10_DDI_BIND_CONSTANT_BUFFER || r->bind == D3D10_DDI_BIND_VERTEX_BUFFER || r->bind == D3D10_DDI_BIND_INDEX_BUFFER);
         CHECK(nativeIo->memory.emplace(r, std::vector<BYTE>(r->width, BYTE(desc->pInitialDataUP || r->usage == D3D10_DDI_USAGE_DYNAMIC ? 0 : 0xcd))).second);
         if (desc->pInitialDataUP) {
            std::memcpy(nativeIo->memory.at(r).data(), desc->pInitialDataUP->pSysMem, r->width);
            nativeIo->bufferUploadBytes += r->width;
         }
         if (r->usage != D3D10_DDI_USAGE_DYNAMIC) {
            ++nativeIo->residentCreates;
            if (r->bind == D3D10_DDI_BIND_INDEX_BUFFER) ++nativeIo->indexCreates;
         }
      };
      legacy.graphics.pfnDestroyResource = [](D3D10DDI_HDEVICE d, D3D10DDI_HRESOURCE h) APIENTRY {
         auto *dev = D(d);
         auto *r = static_cast<Resource *>(h.pDrvPrivate);
         if (nativeIo->images.erase(r)) ++nativeIo->imageDestroys;
         else CHECK(nativeIo->memory.erase(r) == 1);
         if ((r->usage == D3D10_DDI_USAGE_DEFAULT || r->usage == D3D10_DDI_USAGE_IMMUTABLE) &&
             r->dim == D3D10DDIRESOURCE_BUFFER) ++nativeIo->residentDestroys;
         for (auto &stage : dev->stage)
            for (UINT i = 0; i < D3D_CB_SLOTS; ++i)
               if (stage.cb[i] == r) { stage.cb[i] = nullptr; stage.cbDirty |= 1u << i; }
         for (auto &vb : dev->vb) if (vb.buffer == r) vb.buffer = nullptr;
         if (nativeIo->tearingDownDraw && r->bind == D3D10_DDI_BIND_INDEX_BUFFER && r->usage == D3D10_DDI_USAGE_DYNAMIC)
            CHECK(!dev->indexBuffer && !dev->indexOffset && dev->indexFormat == DXGI_FORMAT_R16_UINT);
         if (dev->indexBuffer == r) dev->indexBuffer = nullptr;
         if (r->bind == D3D10_DDI_BIND_INDEX_BUFFER && r->usage == D3D10_DDI_USAGE_DEFAULT) ++nativeIo->indexDestroys;
         r->~Resource();
      };
      install_resource_functions(&table);
      legacy.graphics.pfnCreateShaderResourceView = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATESHADERRESOURCEVIEW *desc,
            D3D10DDI_HSHADERRESOURCEVIEW object, D3D10DDI_HRTSHADERRESOURCEVIEW) APIENTRY {
         auto *r = static_cast<Resource *>(desc->hDrvResource.pDrvPrivate);
         CHECK(nativeIo->images.count(r) && desc->ResourceDimension == r->dim);
         const auto *resourceFormat = format_info(r->format), *viewFormat = format_info(desc->Format);
         CHECK(resourceFormat && viewFormat && !(viewFormat->flags & FMT_TYPELESS) &&
               (r->format == desc->Format || ((resourceFormat->flags & FMT_TYPELESS ||
                  r->bind & D3D10_DDI_BIND_RENDER_TARGET) && resourceFormat->family == viewFormat->family)));
         CHECK(desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURECUBE ?
            desc->TexCube.MipLevels == r->mips && !desc->TexCube.MostDetailedMip :
            desc->ResourceDimension == D3D10DDIRESOURCE_TEXTURE3D ?
               desc->Tex3D.MipLevels == r->mips && !desc->Tex3D.MostDetailedMip :
               desc->Tex2D.MipLevels == r->mips && desc->Tex2D.ArraySize == 1);
         if (nativeIo->failViewCreate) {
            nativeIo->failViewCreate = false;
            nativeIo->owner->error = E_OUTOFMEMORY;
            return;
         }
         auto *v = new (object.pDrvPrivate) View();
         v->dev = D(h);
         v->res = r;
         v->format = desc->Format;
         CHECK(nativeIo->imageViews.emplace(v, UINT(desc->ResourceDimension)).second);
         ++nativeIo->viewCreates;
      };
      legacy.graphics.pfnDestroyShaderResourceView = [](D3D10DDI_HDEVICE h, D3D10DDI_HSHADERRESOURCEVIEW object) APIENTRY {
         auto *d = D(h);
         auto *v = static_cast<View *>(object.pDrvPrivate);
         CHECK(v->dev == d && v->type == ViewType::SRV);
         for (auto &stage : d->stage)
            for (auto &bound : stage.srv)
               if (bound == v) { bound = nullptr; d->dirty |= DIRTY_TEXTURES | DIRTY_TEXEL_BUFFERS; }
         if (nativeIo->imageViews.erase(v)) ++nativeIo->viewDestroys;
         v->~View();
      };
      legacy.graphics.pfnCreateRenderTargetView = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATERENDERTARGETVIEW *desc,
            D3D10DDI_HRENDERTARGETVIEW object, D3D10DDI_HRTRENDERTARGETVIEW) APIENTRY {
         auto *r = R(desc->hDrvResource);
         CHECK(nativeIo->images.count(r) && (r->bind & D3D10_DDI_BIND_RENDER_TARGET));
         CHECK(desc->ResourceDimension == r->dim);
         const UINT mip = r->cube ? desc->TexCube.MipSlice : desc->Tex2D.MipSlice;
         const UINT layer = r->cube ? desc->TexCube.FirstArraySlice : desc->Tex2D.FirstArraySlice;
         CHECK(mip < r->mips && layer < r->arraySize && (r->cube ? desc->TexCube.ArraySize : desc->Tex2D.ArraySize) == 1);
         if (nativeIo->failViewCreate) {
            nativeIo->failViewCreate = false; nativeIo->owner->error = E_OUTOFMEMORY; return;
         }
         auto *v = new (object.pDrvPrivate) View{};
         v->dev = D(h); v->res = r; v->type = ViewType::RTV; v->format = desc->Format;
         v->formatFlags = format_info(desc->Format)->flags;
         v->info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, layer, 1};
         CHECK(nativeIo->imageViews.emplace(v, UINT(desc->ResourceDimension)).second);
         ++nativeIo->viewCreates; ++nativeIo->targetViews;
      };
      legacy.graphics.pfnDestroyRenderTargetView = [](D3D10DDI_HDEVICE h, D3D10DDI_HRENDERTARGETVIEW object) APIENTRY {
         auto *v = static_cast<View *>(object.pDrvPrivate);
         CHECK(v->dev == D(h) && v->type == ViewType::RTV && nativeIo->imageViews.erase(v) == 1);
         v->~View(); ++nativeIo->viewDestroys;
      };
      legacy.graphics.pfnClearRenderTargetView = [](D3D10DDI_HDEVICE, D3D10DDI_HRENDERTARGETVIEW object, FLOAT color[4]) APIENTRY {
         auto *v = static_cast<View *>(object.pDrvPrivate);
         const UINT sub = v->info.subresourceRange.baseArrayLayer * v->res->mips + v->info.subresourceRange.baseMipLevel;
         auto &bytes = nativeIo->images.at(v->res).at(sub);
         const BYTE bgra[]{BYTE(color[2] * 255 + .5f), BYTE(color[1] * 255 + .5f), BYTE(color[0] * 255 + .5f), BYTE(color[3] * 255 + .5f)};
         for (size_t i = 0; i < bytes.size(); i += 4) std::memcpy(bytes.data() + i, bgra, 4);
      };
      legacy.graphics.pfnResourceCopyRegion = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE dst, UINT ds, UINT x, UINT y, UINT z,
            D3D10DDI_HRESOURCE src, UINT ss, const D3D10_DDI_BOX *box) APIENTRY {
         if (nativeIo->failCopy) { nativeIo->failCopy = false; nativeIo->owner->error = E_OUTOFMEMORY; return; }
         auto *s = R(src), *d = R(dst);
         CHECK(!z && nativeIo->images.count(s) && nativeIo->images.count(d));
         const UINT sw = s->mipWidth(ss % s->mips), sh = s->mipHeight(ss % s->mips), dw = d->mipWidth(ds % d->mips);
         const auto *format = format_info(s->format);
         const UINT bytes = format->bytes, block = (format->flags & FMT_BC) ? 4 : 1;
         CHECK(bytes == format_info(d->format)->bytes);
         const D3D10_DDI_BOX full{0, 0, 0, LONG(sw), LONG(sh), 1}; const auto &b = box ? *box : full;
         CHECK(b.left >= 0 && b.top >= 0 && b.right <= LONG(sw) && b.bottom <= LONG(sh) && !b.front && b.back == 1);
         CHECK(x + b.right - b.left <= dw && y + b.bottom - b.top <= d->mipHeight(ds % d->mips));
         // The real common copier snapshots overlapping image regions.
         const auto from = nativeIo->images.at(s).at(ss); auto &to = nativeIo->images.at(d).at(ds);
         for (UINT row = 0; row < texture_blocks(b.bottom - b.top, block); ++row)
            std::memcpy(to.data() + ((y / block + row) * texture_blocks(dw, block) + x / block) * bytes,
               from.data() + ((b.top / block + row) * texture_blocks(sw, block) + b.left / block) * bytes,
               texture_blocks(b.right - b.left, block) * bytes);
         ++nativeIo->imageCopies;
      };
      legacy.graphics.pfnResourceMap = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE res, UINT sub,
            D3D10_DDI_MAP mode, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *out) APIENTRY {
         auto *r = R(res); CHECK(r->usage == D3D10_DDI_USAGE_STAGING &&
            (mode == D3D10_DDI_MAP_READ || mode == D3D10_DDI_MAP_WRITE));
         if (nativeIo->failReadMap) {
            CHECK(flags == D3D10_DDI_MAP_FLAG_DONOTWAIT);
            nativeIo->failReadMap = false; nativeIo->owner->error = DXGI_ERROR_WAS_STILL_DRAWING; return;
         }
         const auto *format = format_info(r->format); const UINT block = (format->flags & FMT_BC) ? 4 : 1;
         out->pData = nativeIo->images.at(r).at(sub).data(); out->RowPitch = texture_blocks(r->mipWidth(sub % r->mips), block) * format->bytes;
         out->DepthPitch = out->RowPitch * texture_blocks(r->mipHeight(sub % r->mips), block);
         if (mode == D3D10_DDI_MAP_READ) ++nativeIo->readMaps; else ++nativeIo->writeMaps;
      };
      legacy.graphics.pfnResourceUnmap = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE res, UINT sub) APIENTRY {
         CHECK(nativeIo->images.count(R(res)) && sub < R(res)->subresources());
      };
      legacy.replaceConstants = cpu_replace;
      legacy.replaceTexture = texturesAtOnce ? cpu_texture : nullptr;
      legacy.graphics.pfnDynamicConstantBufferMapDiscard = cpu_map;
      legacy.graphics.pfnDynamicIABufferMapDiscard = cpu_map;
      legacy.graphics.pfnDynamicIABufferMapNoOverwrite = cpu_map;
      legacy.graphics.pfnDynamicConstantBufferUnmap = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE h, UINT) APIENTRY {
         CHECK(nativeIo->memory.count(static_cast<Resource *>(h.pDrvPrivate)));
      };
      legacy.graphics.pfnDynamicIABufferUnmap = unmap_buffer;
      legacy.graphics.pfnCreateSampler = [](D3D10DDI_HDEVICE d, const D3D10_DDI_SAMPLER_DESC *desc,
                                            D3D10DDI_HSAMPLER h, D3D10DDI_HRTSAMPLER) APIENTRY {
         if (nativeIo->failSamplerCreate) {
            nativeIo->failSamplerCreate = false;
            nativeIo->owner->error = E_OUTOFMEMORY;
            return;
         }
         nativeIo->lastSampler = *desc;
         auto *s = new (h.pDrvPrivate) Sampler{D(d), (VkSampler)(uintptr_t)(++nativeIo->samplerCreates)};
         CHECK(nativeIo->samplerDescriptions.emplace(s, *desc).second);
      };
      legacy.graphics.pfnDestroySampler = [](D3D10DDI_HDEVICE h, D3D10DDI_HSAMPLER object) APIENTRY {
         auto *d = D(h);
         auto *s = static_cast<Sampler *>(object.pDrvPrivate);
         CHECK(s->dev == d && s->sampler && nativeIo->samplerDescriptions.erase(s) == 1);
         for (auto &stage : d->stage)
            for (auto &bound : stage.sampler)
               if (bound == s) { bound = nullptr; d->dirty |= DIRTY_TEXTURES; }
         s->~Sampler();
         ++nativeIo->samplerDestroys;
      };
      legacy.graphics.pfnResourceUpdateSubresourceUP = [](D3D10DDI_HDEVICE, D3D10DDI_HRESOURCE h, UINT subresource,
            const D3D10_DDI_BOX *box, const void *data, UINT pitch, UINT depthPitch) APIENTRY {
         const auto *r = static_cast<Resource *>(h.pDrvPrivate);
         CHECK(r->dim != D3D10DDIRESOURCE_BUFFER); // It would preserve bytes by reading them back.
         ++nativeIo->textureUploads;
         if (nativeIo->failTextureUpload) {
            nativeIo->failTextureUpload = false;
            nativeIo->owner->error = E_OUTOFMEMORY;
            return;
         }
         if (auto image = nativeIo->images.find(const_cast<Resource *>(r)); image != nativeIo->images.end()) {
            const auto *format = format_info(r->format);
            const UINT bytes = format->bytes, block = (format->flags & FMT_BC) ? 4 : 1;
            CHECK(subresource < r->subresources() && box && data);
            const UINT mip = subresource % r->mips, width = std::max(1u, r->width >> mip), height = std::max(1u, r->height >> mip);
            const UINT depth = r->dim == D3D10DDIRESOURCE_TEXTURE3D ? std::max(1u, r->depth >> mip) : 1;
            CHECK(box->left >= 0 && box->top >= 0 && box->front >= 0 && box->right <= LONG(width) && box->bottom <= LONG(height) && box->back <= LONG(depth));
            CHECK(box->right > box->left && box->bottom > box->top && box->back > box->front && pitch >= texture_blocks(box->right - box->left, block) * bytes);
            CHECK(box->back - box->front == 1 || depthPitch >= (texture_blocks(box->bottom - box->top, block) - 1) * pitch + texture_blocks(box->right - box->left, block) * bytes);
            for (LONG z = 0; z < box->back - box->front; ++z)
               for (UINT y = 0; y < texture_blocks(box->bottom - box->top, block); ++y)
                  std::memcpy(image->second[subresource].data() +
                     (((box->front + z) * texture_blocks(height, block) + box->top / block + y) * texture_blocks(width, block) + box->left / block) * bytes,
                     static_cast<const BYTE *>(data) + z * depthPitch + y * pitch, texture_blocks(box->right - box->left, block) * bytes);
            nativeIo->imageUpdateSubresources.push_back(subresource);
            nativeIo->imageUpdateBoxes.push_back(*box);
            nativeIo->imageUpdateDepthPitches.push_back(depthPitch);
            return;
         }
         CHECK(r->dim == D3D10DDIRESOURCE_TEXTURE2D && !subresource && box && data);
         CHECK(box->left == 0 && box->top == 0 && box->right == 2 && box->bottom == 2 && pitch == 8);
         CHECK(*static_cast<const BYTE *>(data) == 0x5a);
      };
      legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT start) APIENTRY {
         cpu_draw(h, count, start, 0, false);
      };
      legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) APIENTRY {
         cpu_draw(h, count, start, base, true);
      };
   }
   ~NativeFixture() {
      io.tearingDownDraw = true;
      destroy_shader_state(&legacy);
      destroy_draw_state(&legacy);
      while (legacy.surfaces) CHECK(table.pfnDestroyResource(&legacy, legacy.surfaces) == S_OK);
      CHECK(io.images.empty() && io.imageViews.empty() && io.imageCreates == io.imageDestroys && io.viewCreates == io.viewDestroys);
      CHECK(io.memory.empty() && io.samplerDescriptions.empty() && io.samplerCreates == io.samplerDestroys && io.residentCreates == io.residentDestroys && io.indexCreates == io.indexDestroys);
      nativeIo = nullptr;
   }
};

Surface *native_buffer(NativeFixture &f, const void *bytes, UINT size, bool external = false, UINT indexSize = 0, bool drawnLocked = true)
{
   D3DDDI_SURFACEINFO info{};
   info.Width = size;
   info.Height = info.Depth = 1;
   info.pSysMem = bytes;
   D3DDDIARG_CREATERESOURCE2 desc{};
   desc.Format = indexSize == 2 ? D3DDDIFMT_INDEX16 : indexSize == 4 ? D3DDDIFMT_INDEX32 : D3DDDIFMT_VERTEXDATA;
   desc.Pool = external ? D3DDDIPOOL_SYSTEMMEM : D3DDDIPOOL_VIDEOMEMORY;
   desc.pSurfList = &info;
   desc.SurfCount = desc.MipLevels = 1;
   desc.Flags.VertexBuffer = !indexSize;
   desc.Flags.IndexBuffer = indexSize != 0;
   desc.Flags.MightDrawFromLocked = drawnLocked;
   CHECK(!f.table.pfnCreateResource && f.table.pfnCreateResource2(&f.legacy, &desc) == S_OK);
   return static_cast<Surface *>(desc.hResource);
}

void shader_storage_rebind()
{
   Fixture f;
   const UINT code[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   ShaderError error;
   auto source = ShaderSource::snapshot(code, sizeof(code), ShaderStage::Pixel, error);
   CHECK(source);
   alignas(Shader) BYTE bytes[sizeof(Shader)];
   auto *storage = reinterpret_cast<Shader *>(bytes);
   auto &stage = f.device.stage[STAGE_PS];
   for (auto result : {VK_SUCCESS, VK_ERROR_OUT_OF_HOST_MEMORY}) {
      backendResult = result;
      stage.shader = storage; stage.bound = (VkShaderEXT)(uintptr_t)55;
      stage.cbDirty = 0; f.device.dirty = 0;
      HRESULT hr = create_legacy9_shader(&f.device, source, storage);
      CHECK((f.device.dirty & DIRTY_SHADERS) && !stage.bound && stage.cbDirty == ~0u);
      if (result == VK_SUCCESS) {
         CHECK(hr == S_OK && stage.shader == storage);
         f.legacy.graphics.pfnDestroyShader(f.legacy.handle(), {storage});
         retire(&f.device, true);
      } else {
         CHECK(hr == E_OUTOFMEMORY && !stage.shader);
      }
   }
   backendResult = VK_SUCCESS;
}

void native_index_residency()
{
   NativeFixture f;
   auto &t = f.table;
   auto &io = f.io;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x03000005, 0xc00f0000, 0x90e40000, 0xa0e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   const std::array<FLOAT, 9> ordered{-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const std::array<FLOAT, 9> thirdFirstSecond{ordered[6], ordered[7], ordered[8], ordered[0], ordered[1], ordered[2], ordered[3], ordered[4], ordered[5]};
   const std::array<FLOAT, 9> secondThirdFirst{ordered[3], ordered[4], ordered[5], ordered[6], ordered[7], ordered[8], ordered[0], ordered[1], ordered[2]};
   std::array<BYTE, 128> vertices{};
   for (UINT i = 0; i < 3; ++i) std::memcpy(vertices.data() + 16 + i * 16, ordered.data() + 3 * i, 12);
   auto *vb = native_buffer(f, vertices.data(), UINT(vertices.size()));
   const uint16_t initial[]{0xeeee, 0xeeee, 7, 5, 6}; // Unused prefix is outside the declared draw range.
   auto *ib = native_buffer(f, initial, sizeof(initial), false, 2);
   D3DDDIARG_SETSTREAMSOURCE stream{};
   stream.hVertexBuffer = vb;
   stream.Stride = 16;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   D3DDDIARG_SETINDICES bind{};
   bind.hIndexBuffer = ib;
   bind.Stride = 2;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   auto invalidStream = stream;
   invalidStream.hVertexBuffer = reinterpret_cast<HANDLE>(uintptr_t(1));
   CHECK(t.pfnSetStreamSource(device, &invalidStream) == E_INVALIDARG && f.legacy.vertexStreams[0] == vb);
   auto invalidIndex = bind;
   invalidIndex.hIndexBuffer = reinterpret_cast<HANDLE>(uintptr_t(1));
   CHECK(t.pfnSetIndices(device, &invalidIndex) == E_INVALIDARG && f.legacy.indexStream == ib);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   draw.BaseVertexIndex = -4;
   draw.MinIndex = 5;
   draw.NumVertices = 3;
   draw.StartIndex = 2;
   io.expected = thirdFirstSecond;
   io.expectedStride = io.expectedOffset = 16;
   io.expectedIndexSize = 2;
   io.expectedIndexOffset = 4;
   io.expectedIndexBase = -5;
   draw.StartIndex = 3;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_INVALIDARG && !io.residentCreates && !io.draws);
   draw.StartIndex = 2;
   io.failIndexCreate = true;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_OUTOFMEMORY && vb->bufferUpload.ready && !ib->bufferUpload.ready && !io.draws);
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexedDraws == 1 && !io.vertexMaps);
   CHECK(io.residentCreateAttempts == 3 && io.residentCreates == 2 && io.indexCreates == 1);
   auto *gpuVB = f.device.vb[0].buffer;
   auto *gpuIB = f.device.indexBuffer;
   const UINT compiled = creates, constants = io.cbMapAttempts;
   for (UINT i = 0; i < 3; ++i) CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK);
   CHECK(!io.vertexMaps && !io.bufferUpdates && io.residentCreates == 2 && creates == compiled && io.cbMapAttempts == constants);
   CHECK(f.device.indexBuffer == gpuIB && f.device.vb[0].buffer == gpuVB);

   D3DDDIARG_LOCK lock{};
   lock.hResource = ib;
   lock.Flags.RangeValid = lock.Flags.ReadOnly = 1;
   lock.Range.Offset = 4;
   lock.Range.Size = 6;
   D3DDDIARG_UNLOCK unlock{};
   unlock.hResource = ib;
   CHECK(t.pfnLock(device, &lock) == S_OK && t.pfnUnlock(device, &unlock) == S_OK && missing(ib).empty());
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && !io.indexUpdates);
   lock.Flags.ReadOnly = 0;
   lock.Flags.WriteOnly = 1;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   const auto oldVersion = ib->bufferUpload.contentVersion;
   CHECK(known_bounds(ib, 2, 3) && known_bounds(ib, 2, 3)->low == 5 && known_bounds(ib, 2, 3)->high == 7);
   const uint16_t changed[]{6, 7, 5};
   std::memcpy(lock.pSurfData, changed, sizeof(changed));
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && lacks_only(ib, 4, 10));
   CHECK(ib->bufferUpload.contentVersion == oldVersion + 1 && !known_bounds(ib, 2, 3));
   io.expected = secondThirdFirst;
   io.failIndexUpload = true;
   const UINT beforeFailure = io.draws;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_OUTOFMEMORY && io.draws == beforeFailure && lacks_only(ib, 4, 10));
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexUpdates == 1 && missing(ib).empty());
   CHECK(io.bufferBoxes.back().first == 4 && io.bufferBoxes.back().second == 10 && !io.vertexMaps);
   const uint32_t index32[]{0xeeee, 0xeeee, 7, 5, 6};
   auto *ib32 = native_buffer(f, index32, sizeof(index32), false, 4);
   bind.hIndexBuffer = ib32;
   bind.Stride = 4;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   io.expected = thirdFirstSecond;
   io.expectedIndexSize = 4;
   io.expectedIndexOffset = 8;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexCreates == 2 && !io.vertexMaps);
   CHECK(creates == compiled && f.device.vb[0].buffer == gpuVB && io.residentCreates == 3);

   bind.hIndexBuffer = ib;
   bind.Stride = 2;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   D3DDDIARG_UPDATESUBRESOURCEUP update{};
   update.hResource = ib;
   update.Flags.BoxValid = 1;
   update.DstBox.Left = 4;
   update.DstBox.Right = 10;
   update.DstBox.Bottom = update.DstBox.Back = 1;
   const uint16_t high[]{65535, 65533, 65534};
   update.pSysMemUP = high;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   draw.BaseVertexIndex = -65532;
   draw.MinIndex = 65533;
   io.expectedIndexSize = 2;
   io.expectedIndexOffset = 4;
   io.expectedIndexBase = -65533;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexUpdates == 2 && !io.vertexMaps); // List: 0xffff is ordinary.
   CHECK(known_bounds(ib, 2, 3) && known_bounds(ib, 2, 3)->high == UINT16_MAX);
   const UINT beforeCut = io.indexedDraws;
   draw.PrimitiveType = D3DPT_TRIANGLESTRIP;
   io.expectedStride = 12;
   io.expectedOffset = 0;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexedDraws == beforeCut && io.vertexMaps == 1 && !f.device.indexBuffer);
   const uint16_t low[]{7, 5, 6};
   update.pSysMemUP = low;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.BaseVertexIndex = -4;
   draw.MinIndex = 5;
   io.expectedStride = io.expectedOffset = 16;
   io.expectedIndexBase = -5;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexUpdates == 3);
   const uint16_t bad[]{8, 5, 6};
   update.pSysMemUP = bad;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   const UINT beforeBad = io.draws;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_INVALIDARG && io.draws == beforeBad && io.indexUpdates == 3 && lacks_only(ib, 4, 10));
   CHECK(known_bounds(ib, 2, 3) && known_bounds(ib, 2, 3)->high == 8);
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == E_INVALIDARG && io.draws == beforeBad);
   update.pSysMemUP = low;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.indexUpdates == 4);

   lock.Flags.WriteOnly = 0;
   lock.Flags.ReadOnly = lock.Flags.MightDrawFromLocked = 1;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   io.expectedStride = io.expectedOffset = 16;
   io.expectedIndexOffset = 0;
   const UINT beforeLocked = io.indexedDraws;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexedDraws == beforeLocked + 1 && io.indexDiscards == 1 && f.device.indexBuffer != gpuIB);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && missing(ib).empty());
   uint16_t borrowed[]{7, 5, 6};
   auto *external = native_buffer(f, borrowed, sizeof(borrowed), true, 2);
   bind.hIndexBuffer = external;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   draw.StartIndex = 0;
   io.expectedIndexOffset = 16;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexAppends == 1 && !external->bufferUpload.ready);
   borrowed[0] = 6; borrowed[1] = 7; borrowed[2] = 5;
   io.expected = secondThirdFirst;
   io.expectedIndexOffset = 32;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexAppends == 2 && !external->bufferUpload.ready);
   CHECK(t.pfnDestroyResource(device, external) == S_OK);
   uint16_t user[]{7, 5, 6};
   CHECK(t.pfnSetIndicesUm(device, 2, user) == S_OK);
   io.expected = thirdFirstSecond;
   io.expectedIndexOffset = 48;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexAppends == 3);
   user[0] = 6; user[1] = 7; user[2] = 5;
   io.expected = secondThirdFirst;
   io.expectedIndexOffset = 64;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && io.vertexMaps == 1 && io.indexAppends == 4 && io.indexCreates == 2);

   bind.hIndexBuffer = ib;
   CHECK(t.pfnSetIndices(device, &bind) == S_OK);
   draw.StartIndex = 2;
   io.expected = thirdFirstSecond;
   io.expectedStride = io.expectedOffset = 16; io.expectedIndexOffset = 4;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && f.device.indexBuffer == gpuIB && io.indexUpdates == 4);
   D3DDDIARG_DRAWPRIMITIVE plain{};
   plain.PrimitiveType = D3DPT_TRIANGLELIST;
   plain.PrimitiveCount = plain.VStart = 1;
   io.expected = ordered;
   CHECK(t.pfnDrawPrimitive(device, &plain, nullptr) == S_OK && f.device.indexBuffer == gpuIB); // Kept for the next one.
   io.expected = thirdFirstSecond;
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && f.device.indexBuffer == gpuIB && missing(vb).empty());
   CHECK(t.pfnDestroyResource(device, ib) == S_OK && !f.legacy.indexStream && !f.device.indexBuffer);
   CHECK(io.indexDestroys == 1 && !io.memory.count(gpuIB));
   CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == D3DERR_INVALIDCALL);
   CHECK(t.pfnSetIndices(device, &bind) == E_INVALIDARG && !f.legacy.indexStream);
   CHECK(t.pfnDestroyResource(device, vb) == S_OK && !f.legacy.vertexStreams[0] && !f.device.vb[0].buffer);
   CHECK(t.pfnSetStreamSource(device, &stream) == E_INVALIDARG && !f.legacy.vertexStreams[0]);
}

// Draws triangles whose vertices are three floats each.
struct TriangleFixture : NativeFixture {
   static constexpr UINT triangle = 36;
   TriangleFixture()
   {
      const HANDLE device = &legacy;
      const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
      const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
      D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
      CHECK(table.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && table.pfnCreatePixelShader(device, &p, ps) == S_OK);
      CHECK(table.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && table.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
      const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
      decl.NumVertexElements = 1;
      CHECK(table.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && table.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
      legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) APIENTRY {
         program_fail_new_after(-1); // The driver is through, the test itself may need memory.
         nativeIo->expectedIndexOffset = D(h)->indexOffset + 2 * start; // Wherever the indices of the application are.
         cpu_draw(h, count, start, base, true);
      };
   }
   void bind(Surface *vertices, Surface *indices = nullptr)
   {
      const D3DDDIARG_SETSTREAMSOURCE stream{0, vertices, 0, 12};
      const D3DDDIARG_SETINDICES bound{indices, 2};
      CHECK(table.pfnSetStreamSource(&legacy, &stream) == S_OK && (!indices || table.pfnSetIndices(&legacy, &bound) == S_OK));
   }
};

// All the meshes of a level in one pair of buffers. Every frame asks for the
// bounds of each of them, which are only known as long as nobody writes.
void native_index_pool()
{
   TriangleFixture f;
   auto &t = f.table;
   const HANDLE device = &f.legacy;
   constexpr UINT meshes = 700, apart = 32;
   std::vector<FLOAT> corners;
   for (UINT i = 0; i < 3 * meshes; ++i) corners.insert(corners.end(), {FLOAT(i / 3 % 200), FLOAT(i / 600), FLOAT(i % 3)});
   std::vector<uint16_t> order(meshes * apart, UINT16_MAX);
   std::vector<UINT> shown(meshes); // Whose vertices the indices of a mesh name.
   const auto show = [&](UINT mesh, UINT other) {
      if ((3 * other + 2) % 256 - unwritten < 3) ++other; // No test data contains the marker.
      shown[mesh] = other;
      for (UINT i = 0; i < 3; ++i) order[mesh * apart + i] = uint16_t(3 * other + i);
   };
   for (UINT i = 0; i < meshes; ++i) show(i, i);
   auto *vertices = native_buffer(f, corners.data(), UINT(corners.size() * 4));
   auto *indices = native_buffer(f, order.data(), UINT(order.size() * 2), false, 2);
   f.bind(vertices, indices);
   const auto known = [&](UINT mesh) {
      const auto *bounds = known_bounds(indices, mesh * apart, 3);
      CHECK(!bounds || (bounds->low == 3 * shown[mesh] && bounds->high == 3 * shown[mesh] + 2));
      return bounds != nullptr;
   };
   const auto draw = [&](UINT mesh, bool memory) { // Whether that has to look at the indices.
      const bool scans = !known(mesh);
      D3DDDIARG_DRAWINDEXEDPRIMITIVE args{};
      args.PrimitiveType = D3DPT_TRIANGLELIST;
      args.PrimitiveCount = 1;
      args.NumVertices = 3 * meshes;
      args.StartIndex = mesh * apart;
      std::copy_n(&corners[9 * shown[mesh]], 9, f.io.expected.begin());
      const UINT at = mesh * apart * 2;
#ifdef TGD3D_VERIFY_INDEX_CACHE
      const bool idle = false; // That driver compares what it knows with them at every draw.
#else
      const bool idle = !scans && indices->bufferUpload.lacks(at, at + 6).empty(); // Then nobody looks at them.
#endif
      if (idle) std::memset(indices->bufferData() + at, 0xff, 6);
      if (!memory) program_fail_new_after(0);
      const HRESULT hr = t.pfnDrawIndexedPrimitive(device, &args);
      program_fail_new_after(-1);
      if (idle) std::memcpy(indices->bufferData() + at, &order[mesh * apart], 6);
      CHECK(hr == S_OK && known(mesh));
      return scans;
   };
   const auto frame = [&](bool memory = true) {
      UINT scans = 0;
      for (UINT n = 0; n < meshes; ++n) scans += draw(n * 997 % meshes, memory);
      return scans;
   };
   CHECK(frame() == meshes);
   for (UINT change = 0; change < 8; ++change) {
      CHECK(frame() <= meshes / 20 && !frame());
      D3DDDIARG_LOCK lock{};
      lock.hResource = indices;
      lock.Flags.RangeValid = lock.Flags.WriteOnly = 1;
      const UINT first = change * 80;
      for (UINT i = first; i < first + 80; ++i) show(i, (i * 31 + change) % meshes);
      lock.Range = {first * apart * 2, 80 * apart * 2};
      CHECK(t.pfnLock(device, &lock) == S_OK);
      std::memcpy(lock.pSurfData, &order[first * apart], lock.Range.Size);
      const D3DDDIARG_UNLOCK unlock{indices};
      CHECK(t.pfnUnlock(device, &unlock) == S_OK);
      CHECK(frame() == meshes);
   }
   // Without memory for a table, or for a larger one, more is scanned again.
   indices = native_buffer(f, order.data(), UINT(order.size() * 2), false, 2);
   f.bind(vertices, indices);
   CHECK(draw(0, true) && draw(1, false) && draw(0, false) && !draw(0, false));
   CHECK(frame(false) == meshes - 1 && frame(false) == meshes); // Only the last one is known.
   draw(1, true);
   draw(0, true);
   CHECK(known(0) && known(1));
   CHECK(frame(false) > meshes / 2 && frame(false) > meshes / 2);
   frame();
   CHECK(frame() <= meshes / 20 && !frame());
   // Here the indices themselves take less memory than a table for all of them.
   std::vector<uint16_t> dense(3 * meshes);
   for (UINT i = 0; i < dense.size(); ++i) dense[i] = uint16_t(i);
   auto *few = native_buffer(f, dense.data(), UINT(dense.size() * 2), false, 2);
   f.bind(vertices, few);
   for (UINT i = 0; i < 3 * meshes; ++i) {
      const D3DDDIARG_DRAWINDEXEDPRIMITIVE args{D3DPT_TRIANGLELIST, 0, 0, 3 * meshes, i % meshes * 3, 1};
      std::copy_n(&corners[9 * (i % meshes)], 9, f.io.expected.begin());
      CHECK(t.pfnDrawIndexedPrimitive(device, &args) == S_OK);
   }
   UINT kept = 0;
   for (UINT i = 0; i < meshes; ++i) kept += known_bounds(few, 3 * i, 3) != nullptr;
   CHECK(kept > 64 && kept * sizeof(IndexBounds) * 3 <= dense.size() * 2);
}

// What draws of three vertices have still to read of the storage of one buffer.
// The driver may write there only what the application has locked since, with
// the promise not to change any of it: nothing else, not even the same values.
struct StorageReads {
   static inline StorageReads *now = nullptr;
   NativeIo &io;
   const Resource *storage;
   std::vector<uint64_t> by, before; // The last submission which reads a byte, and which did before the last lock without the promise.
   std::vector<bool> locked;         // Since the driver has written it.
   bool refuses = false;             // The driver gets no memory. The test itself does.
   StorageReads(TriangleFixture &f, Surface *buffer) :
      io(f.io), storage(R(buffer->resource())), by(buffer->width), before(buffer->width), locked(buffer->width)
   {
      CHECK(!std::exchange(now, this));
      f.legacy.graphics.pfnDynamicIABufferMapNoOverwrite = f.legacy.graphics.pfnDynamicIABufferMapDiscard = map;
      f.legacy.graphics.pfnDynamicIABufferUnmap = unmap;
      f.legacy.graphics.pfnDraw = draw;
   }
   ~StorageReads() { now = nullptr; }
   void lock(UINT first, UINT end, bool promise)
   {
      if (!promise) before = by;
      std::fill(locked.begin() + first, locked.begin() + end, true);
   }
   void memory(bool driver) const { program_fail_new_after(driver && refuses ? 0 : -1); }

   static void APIENTRY map(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT sub, D3D10_DDI_MAP mode, UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *out)
   {
      now->memory(false);
      cpu_map(h, r, sub, mode, flags, out);
      if (R(r) == now->storage && mode == D3D10_DDI_MAP_WRITE_DISCARD) {
         std::fill(now->by.begin(), now->by.end(), 0);
         now->before = now->by;
      }
      now->memory(true);
   }
   static void APIENTRY unmap(D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT sub)
   {
      now->memory(false);
      if (const auto it = now->io.mappedBuffers.find(R(r)); R(r) == now->storage && it != now->io.mappedBuffers.end() && !now->io.failBufferUnmap) {
         bool allowed = true;
         for (size_t i = 0; i < it->second.size(); ++i) {
            if (it->second[i] == unwritten) continue;
            allowed &= now->before[i] <= completed && (now->by[i] <= completed || now->locked[i]);
            now->locked[i] = false;
         }
         CHECK(allowed);
      }
      unmap_buffer(h, r, sub);
      now->memory(true);
   }
   static void APIENTRY draw(D3D10DDI_HDEVICE h, UINT count, UINT start)
   {
      now->memory(false);
      const Resource *from = D(h)->vb[0].buffer;
      const UINT first = now->io.expectedOffset;
      if (from->usage == D3D10_DDI_USAGE_DYNAMIC) now->io.expectedOffset = 0; // A copy in the ring.
      cpu_draw(h, count, start, 0, false);
      if (from == now->storage && now->io.drawsInFlight) std::fill_n(now->by.begin() + first, TriangleFixture::triangle, D(h)->recordingSeq());
   }
};

// Many meshes in one buffer, most of which never change once they are there.
void native_buffer_pool()
{
   constexpr UINT meshes = 3000, triangle = TriangleFixture::triangle, size = meshes * triangle;
   TriangleFixture f;
   auto &t = f.table;
   auto &io = f.io;
   const HANDLE device = &f.legacy;
   const uint64_t completedBefore = completed;
   completed = 0;
   f.device.submitted = 10;
   io.drawsInFlight = true; // Until the submission is counted as completed.
   std::vector<FLOAT> model(9 * meshes);
   UINT serial = 0;
   const auto renew = [&](UINT mesh) {
      ++serial;
      for (UINT i = 0; i < 9; ++i) model[9 * mesh + i] = FLOAT(i == 0 ? mesh % 250 : i == 1 ? mesh / 250 : i == 2 ? serial % 250 : i);
   };
   for (UINT i = 0; i < meshes; ++i) renew(i);
   auto *buffer = native_buffer(f, model.data(), size);
   const auto &upload = buffer->bufferUpload;
   f.bind(buffer);
   StorageReads reads(f, buffer);
   enum { Plain, Promise, Discard };
   const auto write = [&](UINT mesh, UINT count, int kind) {
      D3DDDIARG_LOCK lock{};
      lock.hResource = buffer;
      lock.Flags.RangeValid = lock.Flags.WriteOnly = 1;
      lock.Flags.NoOverwrite = kind == Promise;
      lock.Flags.Discard = kind == Discard;
      lock.Range = {mesh * triangle, count * triangle};
      CHECK(t.pfnLock(device, &lock) == S_OK);
      reads.lock(mesh * triangle, (mesh + count) * triangle, kind == Promise);
      for (UINT i = mesh; i < mesh + count; ++i) renew(i);
      std::memcpy(lock.pSurfData, &model[9 * mesh], count * triangle);
      const D3DDDIARG_UNLOCK unlock{buffer};
      reads.memory(true);
      const HRESULT hr = t.pfnUnlock(device, &unlock);
      reads.memory(false);
      CHECK(hr == S_OK);
   };
   const auto look = [&] {
      D3DDDIARG_LOCK lock{};
      lock.hResource = buffer;
      lock.Flags.ReadOnly = 1;
      CHECK(t.pfnLock(device, &lock) == S_OK);
      reads.lock(0, 0, false);
      const D3DDDIARG_UNLOCK unlock{buffer};
      CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   };
   const auto draw = [&](UINT mesh) {
      D3DDDIARG_DRAWPRIMITIVE args{};
      args.PrimitiveType = D3DPT_TRIANGLELIST;
      args.PrimitiveCount = 1;
      args.VStart = 3 * mesh;
      std::copy_n(&model[9 * mesh], 9, io.expected.begin());
      io.expectedOffset = mesh * triangle;
      reads.memory(true);
      const HRESULT hr = t.pfnDrawPrimitive(device, &args, nullptr);
      reads.memory(false);
      CHECK(hr != S_OK || upload.lacks(mesh * triangle, (mesh + 1) * triangle).empty() || !upload.settled());
      return hr;
   };
   const auto draws = [&](UINT first, UINT count) { for (UINT i = 0; i < count; ++i) CHECK(draw(first + i % 200) == S_OK); };
   constexpr UINT often = BufferUploadState::chore_draws;
   CHECK(draw(0) == S_OK && io.residentCreates == 1 && upload.settled());

   // One mesh changes. That must not cost all draws from then on something.
   write(5, 1, Plain);
   CHECK(!upload.settled());
   draws(100, 4 * often);
   CHECK(!upload.settled() && !io.bufferUpdates); // The draw before may still read what has changed.
   completed = ++f.device.submitted;
   auto before = io.bufferUploadBytes;
   draws(100, often - 1);
   CHECK(!upload.settled() && !io.bufferUpdates);
   io.failBufferUpload = true; // The draws need nothing of what is uploaded for others.
   draws(100, 1);
   CHECK(!io.failBufferUpload && !upload.settled() && !io.bufferUpdates);
   io.failBufferUnmap = true;
   draws(100, often);
   CHECK(!io.failBufferUnmap && !io.bufferUpdates && lacks_only(buffer, 5 * triangle, 6 * triangle));
   draws(100, often);
   CHECK(!upload.settled() && io.bufferUpdates == 1 && io.bufferUploadBytes == before + triangle && missing(buffer).empty());
   draws(100, often);
   CHECK(upload.settled() && io.bufferUpdates == 1 && draw(5) == S_OK && io.bufferUpdates == 1);
   // Nobody knows any more what the draws have read.
   write(2500, 1, Plain);
   CHECK(!upload.settled() && upload.busy(upload.lacks(0, size)));
   completed = ++f.device.submitted;
   io.failBufferUnmap = true;
   CHECK(draw(2500) == E_OUTOFMEMORY && lacks_only(buffer, 2500 * triangle, 2501 * triangle));
   CHECK(draw(2500) == S_OK && !io.vertexMaps && !io.bufferRenames && io.bufferUpdates == 2);

   // A device which is lost meanwhile is found by the draw which has the chore.
   write(6, 1, Plain);
   completed = ++f.device.submitted;
   draws(100, often - 1);
   f.legacy.graphics.pfnDynamicIABufferMapNoOverwrite = [](D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE, UINT, D3D10_DDI_MAP, UINT, D3D10DDI_MAPPED_SUBRESOURCE *) APIENTRY {
      nativeIo->owner->error = D(h)->lost = D3DDDIERR_DEVICEREMOVED;
   };
   CHECK(draw(100) == D3DDDIERR_DEVICEREMOVED && io.bufferUpdates == 2 && !upload.settled());
   f.device.lost = S_OK;
   f.legacy.graphics.pfnDynamicIABufferMapNoOverwrite = StorageReads::map;
   draws(100, 3 * often);
   CHECK(upload.settled() && io.bufferUpdates == 3);
   // It may find that when it asks what the GPU is through with, too. Then it
   // draws nothing, whether there is anything to upload or not.
   const auto report = std::exchange(f.device.um.pfnSetErrorCb,
      [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { nativeIo->owner->error = hr; });
   for (UINT written = 0; written < 2; ++written) {
      CHECK(draw(7) == S_OK);
      if (written) write(7, 1, Plain);
      else look();
      ++f.device.submitted;
      draws(100, often - 1);
      completed = UINT64_MAX;
      const UINT drawn = io.draws;
      CHECK(draw(100) == D3DDDIERR_DEVICEREMOVED && FAILED(f.device.lost) && io.draws == drawn);
      CHECK(!upload.settled() && io.bufferUpdates == 3);
      f.device.lost = S_OK;
      completed = f.device.submitted;
      draws(100, 3 * often);
      CHECK(upload.settled() && io.bufferUpdates == 3 + written);
   }
   // Nor does it upload anything then, not even if that does not depend on the
   // answer: for the draw itself, which asks for what could go along, or as a
   // chore.
   for (const bool chore : {false, true}) {
      write(200, 1, Plain);
      completed = ++f.device.submitted;
      CHECK(draw(200) == S_OK && draw(2600) == S_OK); // Nothing else has been read since then.
      look();
      if (!chore) for (UINT i = 0; i < 6; ++i) write(2700 + 2 * i, 1, Promise);
      write(2600 + chore, 2 - chore, Plain);
      ++f.device.submitted;
      if (chore) draws(100, often - 1);
      completed = UINT64_MAX;
      const UINT drawn = io.draws, attempts = io.bufferUpdateAttempts;
      CHECK(!upload.busy(upload.lacks(2601 * triangle, 2602 * triangle)) && upload.busy(upload.lacks(0, 2602 * triangle)) == !chore);
      CHECK(draw(chore ? 100 : 2601) == D3DDDIERR_DEVICEREMOVED && FAILED(f.device.lost));
      CHECK(io.draws == drawn && io.bufferUpdateAttempts == attempts);
      f.device.lost = S_OK;
      completed = f.device.submitted;
      draws(100, 3 * often);
      CHECK(upload.settled() && draw(2600) == S_OK && draw(2601) == S_OK && !io.vertexMaps && !io.bufferRenames);
   }
   f.device.um.pfnSetErrorCb = report;

   // All of it is written, then drawn in an order which leaves many holes.
   // Every draw uploads what it reads if none has done so before.
   completed = ++f.device.submitted;
   write(0, meshes, Discard);
   before = io.bufferUploadBytes;
   for (UINT i = 0; i < 2 * often; ++i) {
      CHECK(draw(i * 77 % often * 11) == S_OK);
      CHECK(io.bufferUploadBytes - before == std::min(i + 1, often) * triangle + (i + 1 == 2 * often) * BufferUploadState::chore_bytes);
   }
   draws(0, 8 * often);
   CHECK(upload.settled() && io.bufferUploadBytes - before == size && !io.vertexMaps && !io.bufferRenames);

   // More holes than the list has room for, or there is no memory for a longer
   // one. Then an upload takes along what is missing beside it. The GPU has not
   // made any of these draws: still nothing is uploaded twice, nor copied.
   for (const UINT drawn : {600u, 100u}) {
      completed = ++f.device.submitted;
      write(0, meshes, Discard);
      before = io.bufferUploadBytes;
      reads.refuses = drawn == 100;
      for (UINT i = 0; i < 3 * drawn; ++i) {
         CHECK(draw(i * 77 % drawn * 5) == S_OK);
         if (i < drawn) CHECK(io.bufferUploadBytes - before >= (i + 1) * triangle);
      }
      CHECK(!upload.settled());
      reads.refuses = false;
      draws(0, 24 * often);
      CHECK(upload.settled() && io.bufferUploadBytes - before == size && !io.vertexMaps && !io.bufferRenames);
   }

   // Or the application leaves so many pieces which lie between those that are
   // drawn. The list closes gaps. What the GPU is reading there is not written
   // again, neither for the next draw of it nor by a chore.
   for (const UINT pieces : {600u, 100u}) {
      completed = ++f.device.submitted;
      reads.refuses = pieces == 100;
      const auto scatter = [&] {
         for (UINT i = 0; i < pieces; ++i) CHECK(draw(i * 5) == S_OK);
         for (UINT i = 0; i < pieces; ++i) write(i * 77 % pieces * 5 + 2, 1, Promise);
      };
      scatter();
      std::vector<UINT> closed, idle;
      for (UINT i = 0; i < meshes; ++i) {
         const bool lacks = !upload.lacks(i * triangle, (i + 1) * triangle).empty();
         CHECK(lacks || i % 5 != 2 || i / 5 >= pieces);
         if (!lacks) idle.push_back(i);
         else if (!(i % 5)) closed.push_back(i);
      }
      CHECK(closed.size() >= pieces / 4 && idle.size() > often);
      const UINT copied = io.vertexMaps, renames = io.bufferRenames;
      UINT updates = io.bufferUpdates;
      for (UINT i = 0; i < 2 * often; ++i) CHECK(draw(idle[i % often]) == S_OK);
      CHECK(io.bufferUpdates == updates && io.vertexMaps == copied && io.bufferRenames == renames);
      for (const UINT mesh : closed) CHECK(draw(mesh) == S_OK);
      CHECK(io.vertexMaps > copied && io.bufferRenames <= renames + 1);
      // Once the GPU is through with all of it, nothing is in the way.
      completed = ++f.device.submitted;
      reads.refuses = false;
      draws(0, 24 * often);
      CHECK(upload.settled());
      // It is, too, for a draw of what has been in use until then.
      reads.refuses = pieces == 100;
      scatter();
      completed = ++f.device.submitted;
      const UINT others = io.vertexMaps + io.bufferRenames;
      updates = io.bufferUpdates;
      CHECK(draw(closed[0]) == S_OK && io.bufferUpdates == updates + 1 && io.vertexMaps + io.bufferRenames == others);
      reads.refuses = false;
      completed = ++f.device.submitted;
      write(0, meshes, Discard);
      draws(0, 24 * often);
      CHECK(upload.settled());
   }

   // What comes from another buffer may change what a draw in flight reads,
   // whoever uses that one.
   auto *source = native_buffer(f, model.data(), size, true);
   completed = ++f.device.submitted;
   for (UINT i = 0; i < 2; ++i) {
      CHECK(draw(40) == S_OK);
      renew(40);
      D3DDDIARG_BUFFERBLT1 blt{};
      blt.hSrcResource = source;
      blt.hDstResource = buffer;
      blt.Offset = 40 * triangle;
      blt.SrcRange = {40 * triangle, triangle};
      CHECK(t.pfnBufBlt1(device, &blt) == S_OK);
      reads.lock(40 * triangle, 41 * triangle, false);
      const UINT others = io.vertexMaps + io.bufferRenames;
      CHECK(draw(40) == S_OK && io.vertexMaps + io.bufferRenames == others + 1);
   }

   // Every frame changes a mesh which none of the frames in flight has drawn
   // since: neither another storage nor copies are needed.
   const UINT renames = io.bufferRenames;
   for (UINT frame = 0, visits = 0; frame < 600; ++frame) {
      CHECK(draw(1000 + frame % 8) == S_OK);
      write(1000 + (frame + 4) % 8, 1, Plain);
      for (UINT i = 0; i < 40; ++i) CHECK(draw(2000 + (frame + i) % 50) == S_OK);
      ++f.device.submitted;
      completed = f.device.submitted - 2;
      if (frame == 10) CHECK(io.bufferRenames <= renames + 1);
      if (frame == 10) visits = io.vertexMaps + io.bufferRenames;
      CHECK(frame < 10 || io.vertexMaps + io.bufferRenames == visits);
   }

   // The promise of a lock covers the draws since the last lock without it.
   // What was drawn before that one stays in use until the GPU has made it,
   // even if nobody has locked the buffer for a long time.
   for (UINT through = 0; through <= 2; ++through) {
      completed = ++f.device.submitted;
      draws(100, 24 * often);
      CHECK(upload.settled());
      CHECK(draw(20) == S_OK); // In the first submission,
      look();
      ++f.device.submitted;
      CHECK(draw(21) == S_OK); // and this in the second one.
      look();
      ++f.device.submitted;
      draws(100, 2 * often);
      CHECK(!upload.settled());
      completed += through;
      draws(100, 2 * often);
      CHECK(upload.settled() == (through == 2));
      write(20, 2, Promise);
      for (UINT i = 0; i < 2; ++i) {
         const bool made = i < through;
         const UINT others = io.vertexMaps + io.bufferRenames, updates = io.bufferUpdates;
         const auto &storage = io.memory.at(R(buffer->resource()));
         const std::vector<BYTE> old(&storage[(20 + i) * triangle], &storage[(20 + i) * triangle] + triangle);
         CHECK(draw(20 + i) == S_OK);
         CHECK(io.vertexMaps + io.bufferRenames == others + !made && io.bufferUpdates == updates + made);
         CHECK(made != !std::memcmp(old.data(), &storage[(20 + i) * triangle], triangle));
      }
   }
   completed = completedBefore;
   f.device.submitted = 0;
}

void native_resident_buffers()
{
   NativeFixture f;
   auto &t = f.table;
   auto &io = f.io;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x03000005, 0xc00f0000, 0x90e40000, 0xa0e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   const FLOAT one[]{1, 1, 1, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, one) == S_OK && t.pfnSetPixelShaderConst(device, &pc, one) == S_OK);
   io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   std::array<BYTE, 128> initial{};
   for (UINT i = 0; i < 3; ++i) std::memcpy(initial.data() + 32 + 16 * i, io.expected.data() + 3 * i, 12);
   auto *buffer = native_buffer(f, initial.data(), UINT(initial.size()));
   initial.fill(0xcd); // CreateResource2 consumes initial bytes, not a borrowed pointer.
   CHECK(!buffer->external && !std::memcmp(buffer->bufferData() + 32, io.expected.data(), 12));
   D3DDDIARG_SETSTREAMSOURCE stream{};
   stream.hVertexBuffer = buffer;
   stream.Offset = 16;
   stream.Stride = 16;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = draw.VStart = 1;
   io.expectedStride = 16;
   io.expectedOffset = 32;
   draw.VStart = 7;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_INVALIDARG && !io.residentCreateAttempts && !io.draws);
   draw.VStart = 1;
   io.failBufferCreate = true;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && !io.draws && !buffer->bufferUpload.ready);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && buffer->bufferUpload.ready && missing(buffer).empty());
   CHECK(io.residentCreateAttempts == 2 && io.residentCreates == 1 && !io.vertexMaps && io.bufferUploadBytes == 128);
   auto *backing = f.device.vb[0].buffer;
   const UINT compiled = creates, cbMaps = io.cbMapAttempts;
   for (UINT i = 0; i < 3; ++i) CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.vb[0].buffer == backing && !io.vertexMaps && !io.bufferUpdates && io.bufferUploadBytes == 128);
   CHECK(creates == compiled && io.cbMapAttempts == cbMaps);

   D3DDDIARG_LOCK lock{};
   lock.hResource = buffer;
   lock.Flags.RangeValid = lock.Flags.ReadOnly = 1;
   lock.Range.Offset = 32;
   lock.Range.Size = 12;
   D3DDDIARG_UNLOCK unlock{};
   unlock.hResource = buffer;
   CHECK(t.pfnLock(device, &lock) == S_OK && lock.pSurfData == buffer->bufferData() + 32);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && missing(buffer).empty());
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && !io.bufferUpdates);
   lock.Range.Offset = 124;
   lock.Range.Size = 0;
   CHECK(t.pfnLock(device, &lock) == S_OK && buffer->lockedOffset == 124 && buffer->lockedBytes == 4);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && missing(buffer).empty());
   lock.Range.Size = 12;
   lock.Flags.ReadOnly = 0;
   lock.Flags.WriteOnly = 1;
   lock.Range.Offset = 48;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   io.expected[3] = 0.75f;
   std::memcpy(lock.pSurfData, io.expected.data() + 3, 12);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && lacks_only(buffer, 48, 60));
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 1 && io.bufferUploadBytes == 140);
   CHECK(io.bufferBoxes.back().first == 48 && io.bufferBoxes.back().second == 60 && !io.vertexMaps);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 1);

   FLOAT patch = -0.75f;
   io.expected[0] = patch;
   D3DDDIARG_UPDATESUBRESOURCEUP update{};
   update.hResource = buffer;
   update.Flags.BoxValid = 1;
   update.DstBox.Left = 32;
   update.DstBox.Right = 36;
   update.DstBox.Bottom = update.DstBox.Back = 1;
   update.pSysMemUP = &patch;
   update.RowPitch = 4;
   CHECK(t.pfnUpdateSubresourceUP(device, &update) == S_OK);
   patch = 99; // Deferred GPU upload reads the owned CPU snapshot, not this input.
   const FLOAT copied = 0.125f;
   io.expected[6] = copied;
   auto *copySource = native_buffer(f, &copied, sizeof(copied));
   D3DDDIARG_BUFFERBLT1 blt{};
   blt.hSrcResource = copySource;
   blt.hDstResource = buffer;
   blt.SrcRange.Size = sizeof(copied);
   blt.Offset = 64;
   CHECK(t.pfnBufBlt1(device, &blt) == S_OK && !copySource->bufferUpload.ready);
   CHECK((missing(buffer) == Ranges{{32, 36}, {64, 68}}));
   const UINT beforeFailure = io.draws;
   io.failBufferUpload = true;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && io.draws == beforeFailure && missing(buffer).size() == 2);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 2 && io.bufferUpdateAttempts == 3);
   CHECK(io.bufferBoxes.back().first == 32 && io.bufferBoxes.back().second == 68 && io.bufferUploadBytes == 148);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 2 && !io.vertexMaps);

   lock.Flags.MightDrawFromLocked = 1;
   lock.Range.Offset = 64;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   io.expected[6] = 0.5f;
   std::memcpy(lock.pSurfData, io.expected.data() + 6, 12);
   io.expectedStride = 12;
   io.expectedOffset = 0;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 1 && io.bufferUpdates == 2);
   io.expected[7] = -0.25f;
   std::memcpy(lock.pSurfData, io.expected.data() + 6, 12);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 2 && io.bufferUpdates == 2);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   io.expectedStride = 16;
   io.expectedOffset = 32;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.bufferUpdates == 3 && io.vertexMaps == 2);
   CHECK(io.bufferBoxes.back().first == 64 && io.bufferBoxes.back().second == 76 && io.bufferUploadBytes == 160);

   const auto ordered = io.expected;
   io.expected = {ordered[6], ordered[7], ordered[8], ordered[0], ordered[1], ordered[2], ordered[3], ordered[4], ordered[5]};
   io.expectedStride = 16;
   io.expectedOffset = 32;
   const uint16_t indices[]{2, 0, 1};
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 indexed{};
   indexed.PrimitiveType = D3DPT_TRIANGLELIST;
   indexed.PrimitiveCount = 1;
   indexed.NumVertices = 3;
   indexed.BaseVertexOffset = 16;
   CHECK(t.pfnDrawIndexedPrimitive2(device, &indexed, 2, indices, nullptr) == S_OK && io.vertexMaps == 2 && io.bufferUpdates == 3);

   io.expected = ordered; io.expectedStride = 12; io.expectedOffset = 0;
   std::vector<BYTE> wide(3 * 2052);
   for (UINT i = 0; i < 3; ++i) std::memcpy(wide.data() + 2052 * i, ordered.data() + 3 * i, 12);
   auto *wideBuffer = native_buffer(f, wide.data(), UINT(wide.size()));
   stream.hVertexBuffer = wideBuffer;
   stream.Offset = draw.VStart = 0;
   stream.Stride = 2052;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 3 && !wideBuffer->bufferUpload.ready);
   auto external = ordered;
   auto *borrowed = native_buffer(f, external.data(), sizeof(external), true);
   stream.hVertexBuffer = borrowed;
   stream.Stride = 12;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 4 && !borrowed->bufferUpload.ready);
   external[0] = io.expected[0] = -0.25f;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && io.vertexMaps == 5 && !borrowed->bufferUpload.ready);
   CHECK(io.residentCreates == 1);
   CHECK(t.pfnDestroyResource(device, borrowed) == S_OK);
   io.expected = ordered;
   io.expectedStride = stream.Stride = 16;
   io.expectedOffset = 32;
   stream.Offset = 16;
   stream.hVertexBuffer = buffer;
   draw.VStart = 1;
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(io.bufferUpdates == 3 && io.vertexMaps == 5 && io.bufferUploadBytes == 160);
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK && !f.legacy.vertexStreams[0] && !f.device.vb[0].buffer);
   CHECK(io.residentDestroys == 1 && !io.memory.count(backing));
   CHECK(t.pfnDestroyResource(device, buffer) == E_INVALIDARG);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL);
}

// Recorded draws keep reading their storage. What a later draw needs goes to
// the same storage only where no earlier draw can read it, or where the
// application promised not to have changed what those read.
void native_buffer_reuse()
{
   NativeFixture f;
   auto &t = f.table;
   auto &io = f.io;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);

   constexpr UINT triangle = 36, triangles = 512;
   std::vector<FLOAT> model(9 * triangles);
   UINT serial = 0;
   const auto value = [&] {
      for (;;) {
         const FLOAT next = FLOAT(++serial);
         const auto *bytes = reinterpret_cast<const BYTE *>(&next);
         if (std::find(bytes, bytes + sizeof(next), unwritten) == bytes + sizeof(next)) return next;
      }
   };
   for (auto &slot : model) slot = value();
   auto *buffer = native_buffer(f, model.data(), triangle * triangles);
   const D3DDDIARG_SETSTREAMSOURCE stream{0, buffer, 0, 12};
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
   enum { Plain, Promise, Discard };
   const auto write = [&](UINT at, int kind, bool whole = false) {
      D3DDDIARG_LOCK lock{};
      lock.hResource = buffer;
      lock.Flags.WriteOnly = 1;
      lock.Flags.NoOverwrite = kind == Promise;
      lock.Flags.Discard = kind == Discard;
      lock.Flags.RangeValid = !whole;
      lock.Range.Offset = whole ? 0 : at * triangle;
      lock.Range.Size = whole ? 0 : triangle;
      CHECK(t.pfnLock(device, &lock) == S_OK);
      for (UINT i = 0; i < 9; ++i) model[9 * at + i] = value();
      std::memcpy(static_cast<BYTE *>(lock.pSurfData) + (whole ? at * triangle : 0), &model[9 * at], triangle);
      const D3DDDIARG_UNLOCK unlock{buffer};
      CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   };
   const auto draw = [&](UINT at) {
      D3DDDIARG_DRAWPRIMITIVE args{};
      args.PrimitiveType = D3DPT_TRIANGLELIST;
      args.PrimitiveCount = 1;
      args.VStart = 3 * at;
      std::copy_n(&model[9 * at], 9, io.expected.begin());
      io.expectedOffset = at * triangle;
      return t.pfnDrawPrimitive(device, &args, nullptr);
   };
   const auto copied = [&](UINT at) {
      const UINT maps = io.vertexMaps;
      std::copy_n(&model[9 * at], 9, io.expected.begin());
      io.expectedOffset = 0;
      D3DDDIARG_DRAWPRIMITIVE args{};
      args.PrimitiveType = D3DPT_TRIANGLELIST;
      args.PrimitiveCount = 1;
      args.VStart = 3 * at;
      return t.pfnDrawPrimitive(device, &args, nullptr) == S_OK && io.vertexMaps == maps + 1;
   };
   // Draw, then append under the promise: one storage, only the new bytes.
   io.drawsInFlight = true;
   CHECK(draw(0) == S_OK && io.residentCreates == 1);
   const auto created = io.bufferUploadBytes;
   for (UINT i = 1; i < 40; ++i) {
      write(i, Promise);
      CHECK(draw(i) == S_OK && io.bufferUpdates == i && !io.bufferRenames && !io.vertexMaps);
      CHECK(io.bufferBoxes.back().first >= i * triangle && io.bufferBoxes.back().second <= (i + 1) * triangle);
      CHECK(draw(i) == S_OK && io.bufferUpdates == i);
   }
   CHECK(io.bufferUploadBytes <= created + 39 * triangle);
   // A lock of the whole buffer under the promise says nothing about how much
   // was changed. Drawn ranges may be sent again, their bytes are the same.
   write(40, Promise, true);
   for (UINT i = 0; i < triangles; ++i) CHECK(draw(i) == S_OK && !io.bufferRenames && !io.vertexMaps);
   // Without the promise the draws above keep what they were given.
   const UINT updates = io.bufferUpdates;
   write(3, Plain);
   CHECK(copied(3) && copied(3) && io.bufferUpdates == updates && !io.bufferRenames);
   // The promise does not reach back over that lock either.
   write(4, Promise);
   CHECK(copied(4) && io.bufferUpdates == updates && !io.bufferRenames);
   // Discarding replaces the storage: only the drawn range is sent.
   write(5, Discard, true);
   const auto before = io.bufferUploadBytes;
   UINT drawn = io.draws;
   io.failBufferUpload = true;
   CHECK(draw(5) == E_OUTOFMEMORY && !io.bufferRenames && io.draws == drawn);
   CHECK(draw(5) == S_OK && io.bufferRenames == 1 && io.bufferUploadBytes <= before + triangle);
   for (UINT i = 6; i < 20; ++i) {
      write(i, Promise);
      CHECK(draw(i) == S_OK && io.bufferRenames == 1);
   }
   // Every draw after a lock sends what it reads and may fail in that.
   write(20, Promise);
   write(21, Promise);
   CHECK(draw(20) == S_OK);
   drawn = io.draws;
   io.failBufferUpload = true;
   CHECK(draw(21) == E_OUTOFMEMORY && io.draws == drawn);
   CHECK(draw(21) == S_OK && io.bufferRenames == 1 && io.bufferUploadBytes <= before + 17 * triangle);
   // Discarding for every draw must not take new storage of the full size each time.
   const UINT maps = io.vertexMaps, renames = io.bufferRenames;
   for (UINT i = 0; i < 100; ++i) {
      write(0, Discard, true);
      std::copy_n(model.data(), 9, io.expected.begin());
      io.expectedOffset = 0;
      D3DDDIARG_DRAWPRIMITIVE args{};
      args.PrimitiveType = D3DPT_TRIANGLELIST;
      args.PrimitiveCount = 1;
      CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == S_OK);
   }
   constexpr UINT copy = BufferUploadState::copy_cost + triangle; // What each of them is taken to cost.
   CHECK(io.bufferRenames - renames <= 100 * copy * 8 / (triangles * triangle) + 1 && io.vertexMaps > maps + 60);
   // Once the GPU is done, everything may be written in place again.
   io.drawsInFlight = false;
   const uint64_t completedBefore = std::exchange(completed, ++f.device.submitted);
   CHECK(draw(0) == S_OK);
   const UINT finished = io.bufferRenames, snapshots = io.vertexMaps;
   write(7, Plain);
   for (UINT i = 0; i < triangles; ++i) CHECK(draw(i) == S_OK && io.bufferRenames == finished && io.vertexMaps == snapshots);

   // Nothing is known of new storage. If the application writes whatever it
   // draws first, there is nothing worth a copy: it gets new storage whenever
   // it comes to what is still in use, here after once around the buffer.
   io.drawsInFlight = true;
   const auto renew = [&] {
      CHECK(draw(0) == S_OK);
      write(0, Discard, true);
      const UINT before = io.bufferRenames;
      for (UINT i = 0; io.bufferRenames == before; ++i) CHECK(i < 10 && draw(0) == S_OK);
   };
   renew();
   const UINT around = io.bufferRenames, kept = io.vertexMaps;
   for (UINT i = 1; i < 8 * triangles; ++i) {
      write(i % triangles, Plain);
      CHECK(draw(i % triangles) == S_OK && io.vertexMaps == kept && io.bufferRenames == around + i / triangles);
   }

   // Otherwise copies end when they have cost as much as filling new storage.
   renew();
   for (UINT i = 0; i < 2 * triangles; ++i) CHECK(draw(i % triangles) == S_OK);
   write(7, Plain);
   UINT copies = 0;
   const UINT start = io.bufferRenames;
   while (io.bufferRenames == start) {
      const UINT seen = io.vertexMaps;
      std::copy_n(&model[9 * 7], 9, io.expected.begin());
      D3DDDIARG_DRAWPRIMITIVE args{};
      args.PrimitiveType = D3DPT_TRIANGLELIST;
      args.PrimitiveCount = 1;
      args.VStart = 3 * 7;
      // Which of the two serves this draw shows in its binding.
      f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT first) APIENTRY {
         nativeIo->expectedOffset = D(h)->vb[0].buffer->usage == D3D10_DDI_USAGE_DYNAMIC ? 0 : 7 * 36;
         cpu_draw(h, count, first, 0, false);
      };
      CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == S_OK && ++copies < 2 * triangles);
      CHECK(io.bufferRenames != start || io.vertexMaps == seen + 1);
   }
   CHECK(copies > 1);
   // So do copies of indices.
   std::vector<UINT16> numbers(3 * 2048);
   for (UINT i = 0; i < numbers.size(); ++i) numbers[i] = UINT16(i);
   auto *indices = native_buffer(f, numbers.data(), UINT(numbers.size() * sizeof(numbers[0])), false, 2);
   const D3DDDIARG_SETINDICES bound{indices, 2};
   CHECK(t.pfnSetIndices(device, &bound) == S_OK);
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) APIENTRY {
      nativeIo->expectedOffset = 0;
      nativeIo->expectedIndexOffset = D(h)->indexBuffer->usage == D3D10_DDI_USAGE_DYNAMIC ? D(h)->indexOffset : 6;
      cpu_draw(h, count, start, base, true);
   };
   std::copy_n(&model[9 * 1], 9, io.expected.begin());
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE second{D3DPT_TRIANGLELIST, 0, 0, 3 * triangles, 3, 1};
   CHECK(t.pfnDrawIndexedPrimitive(device, &second) == S_OK && f.device.indexBuffer == R(indices->resource()));

   // A successful status from a completed draw must never request a second draw.
   const auto savedDraw = f.legacy.graphics.pfnDrawIndexed;
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE, UINT, UINT, INT) APIENTRY {
      ++nativeIo->draws;
      nativeIo->owner->error = HRESULT(2);
   };
   const UINT submitted = io.draws;
   CHECK(t.pfnDrawIndexedPrimitive(device, &second) == HRESULT(2));
   CHECK(io.draws == submitted + 1);
   f.legacy.graphics.pfnDrawIndexed = savedDraw;

   D3DDDIARG_LOCK lock{indices};
   lock.Flags.WriteOnly = lock.Flags.RangeValid = 1;
   lock.Range.Offset = lock.Range.Size = 6;
   const D3DDDIARG_UNLOCK unlock{indices};
   CHECK(t.pfnLock(device, &lock) == S_OK && !std::memcmp(lock.pSurfData, &numbers[3], 6) && t.pfnUnlock(device, &unlock) == S_OK);
   const UINT replaced = io.bufferRenames;
   for (copies = 0; io.bufferRenames == replaced; ++copies) {
      const UINT seen = io.indexAppends + io.indexDiscards;
      CHECK(t.pfnDrawIndexedPrimitive(device, &second) == S_OK && copies < 2 * 64);
      CHECK(io.bufferRenames != replaced || io.indexAppends + io.indexDiscards == seen + 1);
   }
   CHECK(copies > 1 && f.device.indexBuffer == R(indices->resource()));
   CHECK(t.pfnDestroyResource(device, indices) == S_OK);

   // A lock inside of one with the promise may ask to discard, with or without
   // the promise. The application may then write what the GPU still reads.
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT first) APIENTRY {
      nativeIo->expectedOffset = D(h)->vb[0].buffer->usage == D3D10_DDI_USAGE_DYNAMIC ? 0 : 9 * 36;
      cpu_draw(h, count, first, 0, false);
   };
   const auto &upload = buffer->bufferUpload;
   for (const bool both : {false, true}) {
      while (draw(9) != S_OK || f.device.vb[0].buffer != R(buffer->resource())) CHECK(++copies < 1000);
      CHECK(upload.lacks(9 * triangle, 10 * triangle).empty());
      D3DDDIARG_LOCK outer{buffer}, inner{buffer};
      outer.Flags.WriteOnly = outer.Flags.NoOverwrite = 1;
      inner.Flags.WriteOnly = inner.Flags.Discard = 1;
      inner.Flags.NoOverwrite = both;
      CHECK(t.pfnLock(device, &outer) == S_OK && t.pfnLock(device, &inner) == S_OK && inner.pSurfData == outer.pSurfData);
      for (UINT i = 0; i < 9; ++i) model[9 * 9 + i] = value();
      std::memcpy(static_cast<BYTE *>(inner.pSurfData) + 9 * triangle, &model[9 * 9], triangle);
      const D3DDDIARG_UNLOCK done{buffer};
      CHECK(t.pfnUnlock(device, &done) == S_OK && t.pfnUnlock(device, &done) == S_OK && !buffer->locked);
      CHECK(upload.busy(upload.lacks(9 * triangle, 10 * triangle)));
      const UINT seen = io.vertexMaps, changed = io.bufferRenames;
      CHECK(draw(9) == S_OK && (io.vertexMaps - seen) + (io.bufferRenames - changed) == 1);
   }
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK && io.mappedBuffers.empty());
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   completed = completedBefore;
   f.device.submitted = 0;
}

// The runtime says when it creates a buffer whether the application may draw
// while it keeps a lock of it. A lock inside another one succeeds whatever it
// asks for, but it cannot give this to a buffer which does not have it.
void native_locked_draws()
{
   NativeFixture f;
   auto &t = f.table;
   auto &io = f.io;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) APIENTRY {
      nativeIo->expectedIndexOffset = D(h)->indexOffset + 2 * start; // Copies are anywhere in the ring.
      cpu_draw(h, count, start, base, true);
   };
   io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const UINT16 numbers[]{0, 1, 2};
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE args{D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1};
   UINT drawn = 0;
   const auto draw = [&](HRESULT expected) {
      drawn += expected == S_OK;
      return t.pfnDrawIndexedPrimitive(device, &args) == expected && io.indexedDraws == drawn;
   };
   for (const bool able : {false, true})
      for (const bool index : {false, true}) {
         auto *vertices = native_buffer(f, io.expected.data(), sizeof(io.expected), false, 0, able || index);
         auto *indices = native_buffer(f, numbers, sizeof(numbers), false, 2, able || !index), *held = index ? indices : vertices;
         const D3DDDIARG_SETSTREAMSOURCE stream{0, vertices, 0, 12};
         const D3DDDIARG_SETINDICES bound{indices, 2};
         CHECK(t.pfnSetStreamSource(device, &stream) == S_OK && t.pfnSetIndices(device, &bound) == S_OK && draw(S_OK));
         const auto lock = [&](bool asks) {
            D3DDDIARG_LOCK l{held};
            l.Flags.ReadOnly = 1;
            l.Flags.MightDrawFromLocked = asks;
            return t.pfnLock(device, &l);
         };
         const auto unlock = [&] {
            const D3DDDIARG_UNLOCK u{held};
            return t.pfnUnlock(device, &u) == S_OK;
         };
         const HRESULT expected = able ? S_OK : D3DERR_INVALIDCALL;
         CHECK(lock(true) == (able ? S_OK : E_INVALIDARG) && held->locked == able && held->allowLockedDraw == able);
         if (able) CHECK(draw(S_OK) && unlock());
         CHECK(lock(false) == S_OK && !held->allowLockedDraw && draw(D3DERR_INVALIDCALL));
         CHECK(lock(true) == S_OK && held->allowLockedDraw == able && draw(expected));
         CHECK(lock(false) == S_OK && held->allowLockedDraw == able && draw(expected));
         CHECK(unlock() && unlock() && held->locked && held->allowLockedDraw == able && draw(expected));
         CHECK(unlock() && !held->locked && !held->allowLockedDraw && draw(S_OK));
         CHECK(t.pfnDestroyResource(device, vertices) == S_OK && t.pfnDestroyResource(device, indices) == S_OK);
      }
}

// An application may lock a buffer again before it unlocks it. After the first
// lock none may fail, and the driver learns of what was written with the last
// Unlock: anything between the first and the last byte of all the locks.
void native_nested_locks()
{
   constexpr UINT size = 1024;
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   std::vector<BYTE> bytes(size, 0x11), memory(size, 0x22);
   auto *own = native_buffer(f, bytes.data(), size), *external = native_buffer(f, memory.data(), size, true);
   own->bufferUpload.created(size); // As if a draw had read all of it.
   CHECK(!external->bufferUpload.ready && external->bufferData() == memory.data());
   const auto lock = [&](Surface *buffer, D3DDDI_LOCKFLAGS flags, UINT offset, UINT count, UINT subresource = 0) {
      D3DDDIARG_LOCK args{};
      args.hResource = buffer;
      args.SubResourceIndex = subresource;
      args.Flags = flags;
      args.Range.Offset = offset;
      args.Range.Size = count;
      const HRESULT hr = t.pfnLock(device, &args);
      const UINT start = flags.RangeValid ? std::min(offset, size) : 0;
      CHECK(SUCCEEDED(hr) ? args.pSurfData == buffer->bufferData() + start && args.Pitch == size && args.SlicePitch == size : !args.pSurfData);
      return hr;
   };
   const auto unlock = [&](Surface *buffer, UINT flags = 0) {
      D3DDDIARG_UNLOCK args{};
      args.hResource = buffer;
      args.Flags.Value = flags;
      return t.pfnUnlock(device, &args);
   };
   D3DDDI_UNLOCKFLAGS notified{};
   notified.NotifyOnly = 1;
   std::minstd_rand random(45);
   const auto pick = [&](UINT n) { return UINT(random() % n); };
   const auto any = [&] { return UINT(random() << 16 ^ random()); };

   // What the first lock refuses leaves nothing locked.
   constexpr auto named = [](auto set) { D3DDDI_LOCKFLAGS flags{}; set(flags); return flags; };
   const D3DDDI_LOCKFLAGS refused[]{
      named([](auto &l) { l.ReadOnly = l.WriteOnly = 1; }), named([](auto &l) { l.ReadOnly = l.Discard = 1; }),
      named([](auto &l) { l.ReadOnly = l.NoOverwrite = 1; }), named([](auto &l) { l.Discard = l.NoOverwrite = 1; }),
      named([](auto &l) { l.AreaValid = 1; }), named([](auto &l) { l.BoxValid = 1; }), named([](auto &l) { l.Reserved = 1; })};
   const auto ranged = named([](auto &l) { l.RangeValid = 1; });
   for (Surface *buffer : {own, external}) {
      for (const auto &flags : refused) CHECK(lock(buffer, flags, 0, 0) == E_INVALIDARG);
      CHECK(lock(buffer, ranged, size, 0) == E_INVALIDARG && lock(buffer, ranged, 0, size + 1) == E_INVALIDARG);
      CHECK(lock(buffer, ranged, 1, size) == E_INVALIDARG && lock(buffer, ranged, UINT_MAX, 1) == E_INVALIDARG);
      CHECK(lock(buffer, ranged, 0, 4, 1) == E_INVALIDARG && !buffer->locked && unlock(buffer) == E_INVALIDARG);
   }
   CHECK(lock(own, named([](auto &l) { l.NotifyOnly = 1; }), 0, 0) == E_INVALIDARG && !own->locked && missing(own).empty());

   for (UINT round = 0; round < 4000; ++round) {
      Surface *buffer = pick(4) ? own : external;
      const UINT locks = 1 + pick(4);
      UINT first = size, end = 0;
      bool write = false, discard = false;
      const uint64_t version = buffer->bufferUpload.contentVersion;
      for (UINT i = 0; i < locks; ++i) {
         D3DDDI_LOCKFLAGS flags{};
         UINT offset = pick(size), count = pick(size - offset + 1);
         if (i) { // Anything goes, also what the first lock would refuse.
            flags.Value = any();
            if (!pick(3)) offset = any();
            if (!pick(3)) count = pick(2) ? any() : UINT_MAX - pick(size);
         } else {
            const UINT kind = pick(5);
            flags.RangeValid = pick(4) != 0;
            flags.NoOverwrite = kind == 0;
            flags.Discard = kind == 1;
            flags.ReadOnly = kind >= 3;
            flags.NotifyOnly = buffer == external;
         }
         CHECK(lock(buffer, flags, offset, count) == S_OK && buffer->locked);
         const UINT start = flags.RangeValid ? std::min(offset, size) : 0;
         first = std::min(first, start);
         end = std::max(end, flags.RangeValid && count && count < size - start ? start + count : size);
         write |= !flags.ReadOnly;
         discard |= flags.Discard;
      }
      const auto before = missing(buffer);
      CHECK(before == (discard && buffer == own ? Ranges{{0, size}} : Ranges{}));
      for (UINT i = 0; i < locks; ++i) {
         CHECK(buffer->locked && buffer->bufferUpload.contentVersion == version && missing(buffer) == before);
         CHECK(unlock(buffer, ~0u) == E_INVALIDARG && (buffer == external || unlock(buffer, notified.Value) == E_INVALIDARG));
         CHECK(unlock(buffer, buffer == external ? notified.Value : 0) == S_OK);
      }
      CHECK(!buffer->locked && unlock(buffer) == E_INVALIDARG && buffer->bufferUpload.contentVersion == version + write);
      CHECK(missing(buffer) == (buffer != own ? Ranges{} : discard ? Ranges{{0, size}} : write ? Ranges{{first, end}} : Ranges{}));
      own->bufferUpload.uploaded(own->bufferUpload.lacks(0, size));
   }

   // The loss of the device stops the first lock, but not those after it.
   CHECK(lock(own, {}, 0, 0) == S_OK);
   f.device.lost = D3DDDIERR_DEVICEREMOVED;
   CHECK(lock(own, ranged, 8, 8) == S_OK && lock(external, {}, 0, 0) == D3DDDIERR_DEVICEREMOVED && !external->locked);
   CHECK(unlock(own) == S_OK && own->locked && unlock(own) == D3DDDIERR_DEVICEREMOVED && !own->locked && missing(own) == (Ranges{{0, size}}));
   f.device.lost = S_OK;
   own->bufferUpload.ready = false; // There is no storage which could be destroyed.
}

// Draws read their vertices when the GPU gets to them, and until then nobody
// may change what they were given. Up to three streams, often of the same
// buffer, which is written in every way between the draws, also while they
// come: the application may hold several locks at a time.
void native_buffer_streams(uint32_t seed)
{
   // Those of a pool are larger than what a chore uploads at once.
   const UINT size = seed % 2 ? 4096 : 3 * BufferUploadState::chore_bytes, spread = seed % 2 ? 256 : size / 5;
   static constexpr UINT sizes[]{12, 8, 16};
   struct Read { uint64_t seq; const Resource *buffer; size_t at; std::vector<BYTE> bytes; };
   static struct {
      std::vector<Read> reads;                   // Of draws which the GPU has yet to make.
      std::array<std::vector<BYTE>, 3> vertices; // What the next draw gets from each stream.
      UINT draws;
      void check(const Resource *buffer) const {
         const auto &bytes = nativeIo->memory.at(const_cast<Resource *>(buffer));
         for (const Read &r : reads)
            if (r.buffer == buffer) CHECK(!std::memcmp(bytes.data() + r.at, r.bytes.data(), r.bytes.size()));
      }
   } gpu;
   gpu = {};
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   const uint64_t completedBefore = completed;
   completed = 0;
   f.adapter.vk.caps.maxPointSize = 64;
   f.adapter.vk.caps.pointClippingUserOnly = true;
   f.legacy.graphics.pfnDynamicIABufferMapDiscard = [](D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT sub, D3D10_DDI_MAP mode,
                                                       UINT flags, D3D10DDI_MAPPED_SUBRESOURCE *out) APIENTRY {
      gpu.check(R(r)); // The draws so far keep the old storage.
      gpu.reads.erase(std::remove_if(gpu.reads.begin(), gpu.reads.end(), [&](const Read &read) { return read.buffer == R(r); }),
                      gpu.reads.end());
      cpu_map(h, r, sub, mode, flags, out);
   };
   f.legacy.graphics.pfnDynamicIABufferUnmap = [](D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE r, UINT sub) APIENTRY {
      unmap_buffer(h, r, sub);
      gpu.check(R(r));
   };
   static const auto fetch = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base, bool indexed) {
      auto *d = D(h);
      CHECK(d->inputLayout && d->inputLayout->count == 3);
      for (UINT i = 0; i < 3; ++i) {
         const auto &element = d->inputLayout->elements[i];
         const auto &vb = d->vb[element.InputSlot];
         CHECK(element.InputSlot == i && vb.buffer && gpu.vertices[i].size() == count * sizes[i]);
         vb.buffer->sliceLastUse = d->recordingSeq();
         const auto &bytes = nativeIo->memory.at(vb.buffer);
         for (UINT k = 0; k < count; ++k) {
            UINT16 index = 0;
            if (indexed) std::memcpy(&index, nativeIo->memory.at(d->indexBuffer).data() + d->indexOffset + 2 * (start + k), 2);
            const size_t at = vb.offset + size_t(indexed ? int64_t(index) + base : start + k) * vb.stride + element.AlignedByteOffset;
            const BYTE *want = gpu.vertices[i].data() + k * sizes[i];
            CHECK(at + sizes[i] <= bytes.size() && !std::memcmp(bytes.data() + at, want, sizes[i]));
            gpu.reads.push_back({d->recordingSeq(), vb.buffer, at, {want, want + sizes[i]}});
         }
      }
      if (indexed) d->indexBuffer->sliceLastUse = d->recordingSeq();
      ++gpu.draws;
   };
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT start) APIENTRY { fetch(h, count, start, 0, false); };
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) APIENTRY {
      fetch(h, count, start, base, true);
   };
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000005, 0x900f0001,
      0x0200001f, 0x80010005, 0x900f0002, 0x02000001, 0xc00f0000, 0x90e40000,
      0x03000002, 0xe00f0000, 0x90e40001, 0x90e40002, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT elements[]{
      {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
      {1, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
      {2, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1}};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 3;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, elements) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);

   const auto pick = [&](uint32_t n) { seed = seed * 1103515245 + 12345; return (seed >> 16) % n; };
   struct Held { BYTE *data; UINT first, bytes; bool promise, write; };
   struct { Surface *surface; std::vector<BYTE> bytes; std::vector<std::pair<UINT, UINT>> promised; std::vector<Held> held; } buffers[2];
   const auto fill = [&](BYTE *at, UINT bytes) { while (bytes--) *at++ = BYTE(1 + pick(0x90)); }; // Neither marker.
   for (auto &b : buffers) {
      b.bytes.resize(size);
      fill(b.bytes.data(), size);
      b.surface = native_buffer(f, b.bytes.data(), size);
   }
   std::array<UINT16, 256> numbers;
   for (UINT i = 0; i < numbers.size(); ++i) numbers[i] = UINT16(i);
   auto *indices = native_buffer(f, numbers.data(), sizeof(numbers), false, 2);
   const D3DDDIARG_SETINDICES bound{indices, 2};
   CHECK(t.pfnSetIndices(device, &bound) == S_OK);
   struct { UINT buffer, offset, stride; } streams[3];
   const auto bind = [&](UINT i) {
      streams[i] = {pick(3) == 0, 4 * pick(spread), 4 * (sizes[i] / 4 + pick(4))};
      const D3DDDIARG_SETSTREAMSOURCE args{i, buffers[streams[i].buffer].surface, streams[i].offset, streams[i].stride};
      CHECK(t.pfnSetStreamSource(device, &args) == S_OK);
   };
   for (UINT i = 0; i < 3; ++i) bind(i);
   UINT together = 0, drawnLocked = 0, nested = 0, settled = 0, resumed = 0;
   bool quiet[2]{};
   for (UINT step = 0; step < 12000; ++step) {
      // For some time nobody has or asks for a lock.
      const bool locks = step / 1000 % 3 != 2;
      const UINT what = locks ? pick(20) : pick(20) ? 9 + pick(11) : pick(3);
      for (auto &b : buffers)
         for (; !locks && !b.held.empty(); b.held.pop_back()) {
            const D3DDDIARG_UNLOCK unlock{b.surface};
            CHECK(t.pfnUnlock(device, &unlock) == S_OK);
         }
      for (UINT i = 0; i < 2; ++i) {
         const bool now = buffers[i].surface->bufferUpload.settled();
         CHECK(!now || missing(buffers[i].surface).empty());
         settled += now && !quiet[i];
         resumed += !now && quiet[i];
         quiet[i] = now;
      }
      if (what < 3) bind(what);
      else if (what < 9) {
         auto &b = buffers[pick(4) == 0];
         if (b.held.empty() || (b.held.size() < 3 && !pick(3))) {
            // The first lock may not ask for both D3DLOCK_DISCARD and D3DLOCK_NOOVERWRITE.
            const UINT bytes = 4 * (1 + pick(200)), first = 4 * pick((size - bytes) / 4 + 1), kind = pick(b.held.empty() ? 6 : 7);
            D3DDDIARG_LOCK lock{};
            lock.hResource = b.surface;
            lock.Flags.RangeValid = lock.Flags.MightDrawFromLocked = 1;
            lock.Range.Offset = first;
            lock.Range.Size = bytes;
            lock.Flags.NoOverwrite = kind < 2 || kind == 6;
            lock.Flags.Discard = kind == 2 || kind == 6;
            lock.Flags.ReadOnly = kind == 5;
            CHECK(t.pfnLock(device, &lock) == S_OK && !std::memcmp(lock.pSurfData, &b.bytes[first], bytes));
            if (kind >= 2) b.promised.clear();
            nested += !b.held.empty();
            b.held.push_back({static_cast<BYTE *>(lock.pSurfData), first, bytes, kind < 2, kind != 5});
         }
         const auto lock = b.held.begin() + pick(UINT(b.held.size()));
         const bool used = lock->promise && std::any_of(b.promised.begin(), b.promised.end(),
                                       [&](const auto &r) { return r.first < lock->first + lock->bytes && lock->first < r.second; });
         if (lock->write && !used) { // Otherwise the promise allows nothing but the same bytes.
            fill(&b.bytes[lock->first], lock->bytes);
            std::memcpy(lock->data, &b.bytes[lock->first], lock->bytes);
         }
         if (pick(3)) {
            b.held.erase(lock);
            const D3DDDIARG_UNLOCK unlock{b.surface};
            CHECK(t.pfnUnlock(device, &unlock) == S_OK);
         }
      } else if (what == 9) {
         if (pick(2)) ++f.device.submitted; // The GPU has some or all of it behind it.
         completed = f.device.submitted - pick(UINT(f.device.submitted - completed) + 1);
         gpu.reads.erase(std::remove_if(gpu.reads.begin(), gpu.reads.end(), [](const Read &r) { return r.seq <= completed; }),
                         gpu.reads.end());
      } else {
         const bool points = pick(3) == 0, indexed = !points && pick(2); // Points take the long way.
         const UINT primitives = 1 + pick(5), count = points ? primitives : 3 * primitives;
         const auto type = points ? D3DPT_POINTLIST : D3DPT_TRIANGLELIST;
         UINT room = UINT_MAX;
         for (UINT i = 0; i < 3; ++i) room = std::min(room, (size - streams[i].offset - sizes[i]) / streams[i].stride + 1);
         const UINT first = pick(room - count + 1);
         for (UINT i = 0; i < 3; ++i) {
            auto &b = buffers[streams[i].buffer];
            const UINT from = streams[i].offset + first * streams[i].stride, last = from + (count - 1) * streams[i].stride;
            gpu.vertices[i].clear();
            for (UINT at = from; at <= last; at += streams[i].stride)
               gpu.vertices[i].insert(gpu.vertices[i].end(), &b.bytes[at], &b.bytes[at] + sizes[i]);
            b.promised.emplace_back(from, last + sizes[i]);
            together += i && streams[i].buffer == streams[0].buffer;
            drawnLocked += !b.held.empty();
         }
         const UINT draws = gpu.draws;
         if (indexed) {
            const UINT start = pick(UINT(numbers.size()) - count + 1);
            const D3DDDIARG_DRAWINDEXEDPRIMITIVE args{type, INT(first) - INT(start), start, count, start, primitives};
            CHECK(t.pfnDrawIndexedPrimitive(device, &args) == S_OK);
         } else {
            D3DDDIARG_DRAWPRIMITIVE args{};
            args.PrimitiveType = type;
            args.PrimitiveCount = primitives;
            args.VStart = first;
            CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == S_OK);
         }
         CHECK(gpu.draws == draws + 1);
      }
   }
   CHECK(gpu.draws > 2500 && together > 2500 && drawnLocked > 1000 && nested > 100 && settled > 1 && resumed > 1);
   CHECK(f.io.bufferUpdates > 300 && f.io.bufferRenames > 20 && f.io.vertexMaps > 100);
   completed = completedBefore;
   f.device.submitted = 0;
}

void native_draw_controls()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   // Registers may come before any shader.
   const FLOAT zero[4]{};
   const D3DDDIARG_SETVERTEXSHADERCONST early{0, 1};
   const D3DDDIARG_SETVERTEXSHADERCONST empty{256, 0}, pastEnd{256, 1}, overflow{1, UINT32_MAX};
   shader_cache_fail_next_new();
   // None of these calls may consume the pending allocation failure.
   CHECK(t.pfnSetVertexShaderConst(device, &empty, nullptr) == S_OK && !f.legacy.shaderState);
   CHECK(t.pfnSetVertexShaderConst(device, &pastEnd, zero) == E_INVALIDARG && !f.legacy.shaderState);
   CHECK(t.pfnSetVertexShaderConst(device, &overflow, zero) == E_INVALIDARG && !f.legacy.shaderState);
   CHECK(t.pfnSetVertexShaderConst(device, &early, nullptr) == E_INVALIDARG && !f.legacy.shaderState);
   CHECK(t.pfnSetVertexShaderConst(device, &early, zero) == E_OUTOFMEMORY && !f.legacy.shaderState);
   CHECK(t.pfnSetVertexShaderConst(device, &early, zero) == S_OK && f.legacy.shaderState);
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x03000005, 0xc00f0000, 0x90e40000, 0xa0e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK);
   CHECK(t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto source = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, source.data()) == S_OK);
   FLOAT scale[]{1, 1, 1, 1}, color[]{0.25f, 0.5f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK && t.pfnSetPixelShaderConst(device, &pc, color) == S_OK);
   const INT integers[]{-1, 2, -3, 4};
   const BOOL booleans[]{2, -1};
   D3DDDIARG_SETVERTEXSHADERCONSTI vi{15, 1};
   D3DDDIARG_SETVERTEXSHADERCONSTB vb{14, 2};
   D3DDDIARG_SETPIXELSHADERCONSTI pi{15, 1};
   D3DDDIARG_SETPIXELSHADERCONSTB pb{14, 2};
   CHECK(t.pfnSetVertexShaderConstI(device, &vi, integers) == S_OK && t.pfnSetPixelShaderConstI(device, &pi, integers) == S_OK);
   CHECK(t.pfnSetVertexShaderConstB(device, &vb, booleans) == S_OK && t.pfnSetPixelShaderConstB(device, &pb, booleans) == S_OK);
   CHECK(t.pfnSetVertexShaderConst(device, &vc, nullptr) == E_INVALIDARG);
   D3DDDIARG_SETPIXELSHADERCONST invalid{224, 1};
   CHECK(t.pfnSetPixelShaderConst(device, &invalid, color) == E_INVALIDARG);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.draws == 1);
   auto *vsFloat = f.device.stage[STAGE_VS].cb[UINT(ShaderBuffer::Float)];
   auto *psFloat = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(vsFloat && psFloat && !std::memcmp(f.io.memory.at(vsFloat).data(), scale, sizeof(scale)));
   CHECK(!std::memcmp(f.io.memory.at(psFloat).data(), color, sizeof(color)));
   const UINT compiled = creates, maps = f.io.cbMapAttempts;
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK && t.pfnSetPixelShaderConst(device, &pc, color) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && creates == compiled && f.io.cbMapAttempts == maps);
   scale[0] = 0.5f;
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == maps + 1 && creates == compiled);
   scale[1] = 0.5f;
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK);
   f.io.failConstantMap = true;
   const UINT beforeFailure = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == beforeFailure);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == maps + 3);
   CHECK(!std::memcmp(f.io.memory.at(vsFloat).data(), scale, sizeof(scale))); // Failed upload stayed dirty.
   scale[2] = color[0] = 0.125f; // The pixel shader's registers do not hide that failure either.
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK && t.pfnSetPixelShaderConst(device, &pc, color) == S_OK);
   f.io.failConstantMap = true;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == beforeFailure + 1);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.draws == beforeFailure + 2);
   CHECK(!std::memcmp(f.io.memory.at(vsFloat).data(), scale, sizeof(scale)) &&
         !std::memcmp(f.io.memory.at(psFloat).data(), color, sizeof(color)));
   // A successful vertex upload must survive a failed pixel upload and retry.
   scale[2] = color[0] = 0.25f;
   CHECK(t.pfnSetVertexShaderConst(device, &vc, scale) == S_OK && t.pfnSetPixelShaderConst(device, &pc, color) == S_OK);
   f.io.failReplacementAt = f.io.cbMapAttempts + 2;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == beforeFailure + 2);
   CHECK(f.io.cbMapAttempts == f.io.failReplacementAt && !std::memcmp(f.io.memory.at(vsFloat).data(), scale, sizeof(scale)));
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.draws == beforeFailure + 3);
   CHECK(!std::memcmp(f.io.memory.at(vsFloat).data(), scale, sizeof(scale)) &&
         !std::memcmp(f.io.memory.at(psFloat).data(), color, sizeof(color)));
   const UINT uploads = f.io.cbMapAttempts;
   D3DDDIARG_VIEWPORTINFO viewport{0, 0, 48, 32};
   CHECK(t.pfnSetViewport(device, &viewport) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == uploads);
   CHECK(f.device.viewports[0].Width == 48 && f.device.viewports[0].Height == 32 && creates == compiled);
   CHECK(f.device.scissors[0].left == 0 && f.device.scissors[0].top == 0 &&
      f.device.scissors[0].right == 48 && f.device.scissors[0].bottom == 32);
   const uint16_t indices[]{2, 0, 1};
   f.io.expected = {0, 1, 0.5f, -1, -1, 0.5f, 1, -1, 0.5f};
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 indexed{};
   indexed.PrimitiveType = D3DPT_TRIANGLELIST;
   indexed.PrimitiveCount = 1;
   indexed.NumVertices = 3;
   CHECK(t.pfnDrawIndexedPrimitive2(device, &indexed, 2, indices, nullptr) == S_OK && creates == compiled);
   CHECK(t.pfnSetVertexShaderDecl(device, (HANDLE)(uintptr_t)0xdead) == E_INVALIDARG);
   CHECK(t.pfnDeleteVertexShaderDecl(device, (HANDLE)(uintptr_t)0xdead) == E_INVALIDARG);
   CHECK(t.pfnSetPixelShader(device, nullptr) == S_OK);
   f.io.expected = source;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK); // Native VS + generated fixed PS.
   CHECK(f.device.stage[STAGE_VS].cb[UINT(ShaderBuffer::Float)] == vsFloat &&
      !std::memcmp(f.io.memory.at(vsFloat).data(), scale, sizeof(scale)));
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK && !f.device.inputLayout);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL);
   auto wide = element;
   wide.Offset = 4096;
   D3DDDIARG_CREATEVERTEXSHADERDECL wideDecl{};
   wideDecl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &wideDecl, &wide) == S_OK);
   CHECK(t.pfnSetVertexShaderDecl(device, wideDecl.ShaderHandle) == S_OK);
   std::vector<BYTE> wideSource(3 * 8192);
   for (UINT i = 0; i < 3; ++i) std::memcpy(wideSource.data() + 8192 * i + 4096, source.data() + 3 * i, 12);
   D3DDDIARG_SETSTREAMSOURCEUM wideStream{0, 8192};
   CHECK(t.pfnSetStreamSourceUm(device, &wideStream, wideSource.data()) == S_OK);
   const UINT beforeWide = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.draws == beforeWide + 1);
   CHECK(f.device.inputLayout->elements[0].AlignedByteOffset == 0 && f.device.vb[0].stride == 12);
   CHECK(t.pfnDeleteVertexShaderDecl(device, wideDecl.ShaderHandle) == S_OK);
}

// The GPU copy of a register bank has to hold what the shaders read of it, and
// need not hold more. The storage reads 0xcd wherever nothing was written.
void native_constant_ranges()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   constexpr UINT position = 0x90e40000, output = 0xc00f0000, end = 0xffff;
   const auto dcl = {0x0200001fu, 0x80000000u, 0x900f0000u};
   const auto shader = [&](std::initializer_list<UINT> body) {
      std::vector<UINT> code{0xfffe0200};
      code.insert(code.end(), dcl);
      code.insert(code.end(), body);
      code.push_back(end);
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{UINT(code.size() * sizeof(UINT))};
      CHECK(t.pfnCreateVertexShaderFunc(device, &v, code.data()) == S_OK);
      return v.ShaderHandle;
   };
   constexpr UINT mul = 0x03000005, add = 0x03000002, mov = 0x02000001, mova = 0x0200002e, r0 = 0x800f0000, r0xyzw = 0x80e40000;
   const auto c = [](UINT number) { return 0xa0e40000u | number; };
   const HANDLE narrow = shader({mul, output, position, c(0)});
   const HANDLE wide = shader({mul, r0, position, c(0), add, output, r0xyzw, c(9)});
   const HANDLE relative = shader({mova, 0xb0010000, 0x90000000, mul, r0, position, c(0), 0x04000002, output, r0xyzw, 0xa0e42001, 0xb0000000});
   const HANDLE integer = shader({mul, output, position, c(0), 0x0200001b, 0xf0000800, 0xf0e40002, 0x1d}); // loop aL, i2
   const HANDLE defined = shader({0x05000051, 0xa00f001e, 0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000, // def c30
                                  mul, r0, position, c(0), mul, output, r0xyzw, c(30)});
   const UINT pixel[]{0xffff0200, mov, 0x800f0800, c(0), end};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(pixel)};
   CHECK(t.pfnCreatePixelShader(device, &p, pixel) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, f.io.expected.data()) == S_OK);

   std::array<FLOAT, 256 * 4> values{};
   FLOAT next = 1;
   const auto set = [&](UINT first, UINT count) {
      for (UINT i = 4 * first; i < 4 * (first + count); ++i) values[i] = next++;
      const D3DDDIARG_SETVERTEXSHADERCONST args{first, count};
      CHECK(t.pfnSetVertexShaderConst(device, &args, &values[4 * first]) == S_OK);
   };
   const auto bank = [&](ShaderBuffer slot) -> const std::vector<BYTE> & {
      return f.io.memory.at(f.device.stage[STAGE_VS].cb[UINT(slot)]);
   };
   // How much of the float bank a draw left in its buffer, 0 if it kept the old one.
   const auto draw = [&](HANDLE vertex, UINT reads) -> UINT {
      CHECK(t.pfnSetVertexShaderFunc(device, vertex) == S_OK);
      const D3DDDIARG_DRAWPRIMITIVE args{D3DPT_TRIANGLELIST, 0, 1};
      const UINT maps = f.io.cbMapAttempts;
      CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == S_OK && f.io.cbMapAttempts <= maps + 1);
      const auto &bytes = bank(ShaderBuffer::Float);
      CHECK(bytes.size() == sizeof(values));
      for (UINT number = 0; number < 256; ++number)
         if (number == 0 || number + 1 == reads || reads == 256)
            CHECK(!std::memcmp(&bytes[16 * number], &values[4 * number], 16));
      if (f.io.cbMapAttempts == maps) return 0;
      UINT written = UINT(bytes.size());
      while (written && bytes[written - 1] == 0xcd) --written;
      CHECK(!(written & 15) && !std::memcmp(bytes.data(), values.data(), written));
      return written / 16;
   };
   set(0, 256);
   const D3DDDIARG_DRAWPRIMITIVE first{D3DPT_TRIANGLELIST, 0, 1};
   CHECK(t.pfnSetVertexShaderFunc(device, narrow) == S_OK && t.pfnDrawPrimitive(device, &first, nullptr) == S_OK); // Pixel constants, too.
   CHECK(!draw(narrow, 1));
   set(1, 255);
   CHECK(!draw(narrow, 1));       // None of these is read.
   CHECK(draw(wide, 10) == 10);   // The same bank, read further.
   CHECK(!draw(narrow, 1) && !draw(wide, 10) && !draw(defined, 1)); // c30 is part of the code.
   set(10, 246);
   CHECK(!draw(wide, 10));
   set(5, 1);
   CHECK(!draw(narrow, 1) && draw(wide, 10) == 10); // Only names c0 and c9, but the copy ends at c4.
   CHECK(draw(relative, 256) == 256 && !draw(wide, 10));
   set(255, 1);
   CHECK(!draw(wide, 10) && draw(relative, 256) == 256);

   // A second draw which reads further into the same values needs another copy
   // once. After that the first one takes along what the second will read, but
   // not for much longer than there are such draws.
   const auto settle = [&](UINT extent) {
      for (UINT i = 0; i < 9; ++i) {
         set(0, 1);
         const UINT now = draw(narrow, 1);
         CHECK(now && now <= (extent + 1) / 2);
         extent = now;
      }
      CHECK(extent == 1);
   };
   settle(256);
   for (UINT i = 0; i < 6; ++i) {
      set(0, 1);
      CHECK(draw(narrow, 1) == (i ? 10 : 1) && draw(wide, 10) == (i ? 0 : 10));
   }
   set(0, 1);
   CHECK(draw(narrow, 1) == 10);
   settle(10);
   // Unless the values change in between: then each copies what it reads.
   for (UINT i = 0; i < 4; ++i) {
      set(0, 1);
      CHECK(draw(narrow, 1) == 1);
      set(9, 1);
      CHECK(draw(wide, 10) == 10);
   }

   // Values set again are not a change, and only the changed end of a longer
   // range counts as one.
   const D3DDDIARG_SETVERTEXSHADERCONST all{0, 256};
   CHECK(t.pfnSetVertexShaderConst(device, &all, values.data()) == S_OK && !draw(wide, 10));
   values[4 * 12] = next++;
   CHECK(t.pfnSetVertexShaderConst(device, &all, values.data()) == S_OK && !draw(wide, 10));
   values[4 * 9 + 3] = next++;
   CHECK(t.pfnSetVertexShaderConst(device, &all, values.data()) == S_OK && draw(wide, 10) == 10);

   // A failure leaves everything pending, also what comes before the change:
   // the old copy may be gone. Mapped as the other banks it is for sure if
   // there is a buffer without any memory.
   const D3DDDIARG_DRAWPRIMITIVE args{D3DPT_TRIANGLELIST, 0, 1};
   UINT draws = f.io.draws;
   // Retry the same wide shader after a discard failed with new storage.
   f.legacy.replaceConstants = nullptr;
   set(9, 1);
   f.io.failConstantMap = true;
   CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == E_OUTOFMEMORY && f.io.draws == draws && !f.io.failConstantMap);
   CHECK(draw(wide, 10) == 10);
   draws = f.io.draws;

   // A narrower shader must restore even the unchanged prefix on retry.
   for (UINT i = 0; i < 3; ++i) {
      set(9, 1);
      f.legacy.replaceConstants = i ? nullptr : cpu_replace;
      bool &fault = i < 2 ? f.io.failConstantMap : f.io.emptyConstantMap;
      fault = true;
      CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == E_OUTOFMEMORY && f.io.draws == draws && !fault);
      CHECK(draw(narrow, 1) && draw(wide, 10) <= 10);
      draws = f.io.draws;
   }
   f.legacy.replaceConstants = cpu_replace;

   // A bank which no shader has read so far has no buffer.
   const D3DDDIARG_SETVERTEXSHADERCONSTB b0{0, 1};
   const BOOL yes = TRUE;
   const size_t resources = f.io.memory.size();
   CHECK(!draw(narrow, 1) && t.pfnSetVertexShaderConstB(device, &b0, &yes) == S_OK && !draw(narrow, 1));
   CHECK(f.io.memory.size() == resources && !f.device.stage[STAGE_VS].cb[UINT(ShaderBuffer::Bool)]);

   // The other banks count their own registers.
   const INT loop[]{1, 0, 1, 7};
   const D3DDDIARG_SETVERTEXSHADERCONSTI i2{2, 1}, i3{3, 1};
   CHECK(t.pfnSetVertexShaderConstI(device, &i2, loop) == S_OK && t.pfnSetVertexShaderFunc(device, integer) == S_OK);
   UINT maps = f.io.cbMapAttempts;
   CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == S_OK && f.io.cbMapAttempts == maps + 1);
   const auto &integers = bank(ShaderBuffer::Int);
   CHECK(integers.size() == 256 && !std::memcmp(&integers[32], loop, 16) && integers[48] == 0xcd && integers[255] == 0xcd);
   CHECK(t.pfnSetVertexShaderConstI(device, &i3, loop) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == S_OK && f.io.cbMapAttempts == maps + 1);
   const INT longer[]{2, 1, 0, 3};
   CHECK(t.pfnSetVertexShaderConstI(device, &i2, longer) == S_OK);
   draws = f.io.draws;
   f.io.failConstantMap = true;
   CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == E_OUTOFMEMORY && f.io.draws == draws && !f.io.failConstantMap);
   CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == S_OK && !std::memcmp(&integers[32], longer, 16));
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
}

Surface &native_texture(NativeFixture &f)
{
   auto *texture = new Surface{};
   texture->owner = &f.legacy;
   texture->width = texture->height = 2;
   texture->format = DXGI_FORMAT_B8G8R8A8_UNORM;
   texture->levels = 1;
   texture->texture = std::make_unique<TextureLevel[]>(1);
   auto &level = texture->texture[0];
   level.width = level.height = 2;
   level.pitch = 8;
   level.owned = std::make_unique<BYTE[]>(16);
   level.bytes = level.owned.get();
   std::memset(level.bytes, 0x5a, 16);
   auto *image = new (texture->image) Resource();
   image->dev = &f.device;
   image->dim = D3D10DDIRESOURCE_TEXTURE2D;
   image->kind = ResKind::Image;
   image->width = image->height = 2;
   image->format = texture->format;
   CHECK(f.io.memory.emplace(image, std::vector<BYTE>(16, 0x5a)).second);
   auto *view = new (texture->view) View();
   view->dev = &f.device;
   view->res = image;
   view->format = texture->format;
   register_surface(&f.legacy, texture);
   return *texture;
}

// All that a draw hands to the common device apart from vertices and indices,
// with the contents of what the device only points to.
std::vector<BYTE> handed_over(const NativeFixture &f)
{
   std::vector<BYTE> out;
   const auto add = [&](const auto &value) {
      static_assert(std::is_trivially_copyable_v<std::remove_reference_t<decltype(value)>>);
      const auto *bytes = reinterpret_cast<const BYTE *>(&value);
      out.insert(out.end(), bytes, bytes + sizeof(value));
   };
   const auto &d = f.device;
   for (UINT s : {STAGE_VS, STAGE_GS, STAGE_PS}) {
      const auto &stage = d.stage[s];
      add(stage.shader);
      if (!stage.shader) continue; // What is bound beside it has no effect.
      add(stage.srv); add(stage.sampler); add(stage.cb); add(stage.cbOffset); add(stage.cbBytes);
      for (auto *buffer : stage.cb) {
         if (!buffer) continue;
         const auto &contents = f.io.memory.at(buffer);
         out.insert(out.end(), contents.begin(), contents.end());
      }
   }
   add(d.inputLayout); add(d.rasterizer); add(d.depthStencil); add(d.blend);
   add(d.rasterizer->desc); add(d.rasterizer->legacyCenterSamples); add(d.rasterizer->legacySmoothLine);
   add(d.rasterizer->exactUnormBias); add(d.rasterizer->depthBiasUnorm);
   add(d.depthStencil->desc); add(d.stencilRef);
   add(d.blend->desc); add(d.blend->equations); add(d.blendFactor); add(d.sampleMask);
   add(d.viewports[0]); add(d.scissors[0]);
   return out;
}
// Counts the calls of one function of the common device.
template<auto member> struct Counted {
   static inline UINT calls;
   static inline std::decay_t<decltype(std::declval<D3D10DDI_DEVICEFUNCS &>().*member)> function;
   template<typename... Args> static void APIENTRY call(Args... args) { ++calls; function(args...); }
   static void install(D3D10DDI_DEVICEFUNCS &table) { calls = 0; function = table.*member; table.*member = call; }
   static void remove(D3D10DDI_DEVICEFUNCS &table) { table.*member = function; }
};

// Each render state belongs to the parameters whose update() knows it, if to
// any, and the call answers what that says about the value.
void render_state_groups()
{
   NativeFixture f;
   FragmentParameters fragment;
   PointParameters points;
   DepthParameters depth;
   BlendParameters blend;
   const auto listed = [](const auto &states, UINT state) { return std::count(std::begin(states), std::end(states), state) == 1; };
   const D3DDDIARG_RENDERSTATE first{D3DDDIRENDERSTATETYPE(D3DRS_ZENABLE), depth.enabled};
   CHECK(f.table.pfnSetRenderState(&f.legacy, &first) == S_OK && f.legacy.stale == STALE_ALL); // Creates what keeps them.
   UINT known = 0;
   for (UINT round = 0; round < 2; ++round) {
      for (UINT state = 0; state < 300; ++state) {
         for (UINT value : {0u, 1u, 2u, 3u, 4u, 7u, 8u, 9u, 13u, 15u, 16u, 0xffu, 0x3f000000u, 0x40000000u, 0xbf800000u, 0x7fc00000u, ~0u}) {
            const auto a = fragment.update(state, value);
            const auto b = points.update(state, value);
            const auto c = depth.update(state, value);
            const auto d = blend.update(state, value);
            CHECK(listed(FragmentParameters::states, state) == (a != FragmentUpdate::Unhandled));
            CHECK(listed(PointParameters::states, state) == (b != PointUpdate::Unhandled));
            CHECK(listed(DepthParameters::states, state) == (c != DepthUpdate::Unhandled));
            CHECK(listed(BlendParameters::states, state) == (d != BlendUpdate::Unhandled));
            const UINT groups = (a != FragmentUpdate::Unhandled) + (b != PointUpdate::Unhandled) +
               (c != DepthUpdate::Unhandled) + (d != BlendUpdate::Unhandled);
            CHECK(groups <= 1);
            if (!groups) continue;
            ++known;
            const HRESULT expected = a == FragmentUpdate::Invalid || b == PointUpdate::Invalid || c == DepthUpdate::Invalid ||
               d == BlendUpdate::Invalid ? E_INVALIDARG : c == DepthUpdate::Unsupported || d == BlendUpdate::Unsupported ?
               D3DERR_NOTAVAILABLE : S_OK;
            const D3DDDIARG_RENDERSTATE args{D3DDDIRENDERSTATETYPE(state), value};
            f.legacy.stale = 0;
            CHECK(f.table.pfnSetRenderState(&f.legacy, &args) == expected);
            // Changes of these say so, whatever draws next.
            const bool changed = c == DepthUpdate::Changed || d == BlendUpdate::Changed;
            CHECK(f.legacy.stale == (!changed ? 0 : c == DepthUpdate::Changed ? STALE_DEPTH : STALE_BLEND));
         }
      }
   }
   CHECK(f.legacy.fragment.alpha_words() == fragment.alpha_words() && f.legacy.fragment.fog_words() == fragment.fog_words());
   for (UINT i = 0; i < 2; ++i) CHECK(f.legacy.points.words(i, 64) == points.words(i, 64));
   std::printf("%u render states are dispatched to their parameters\n", known);
}


// A draw repeats only the set-up whose inputs changed since the previous one.
// Everything else has to be in place: compare with a draw which looks at all.
void native_state_reuse()
{
   NativeFixture f;
   auto &t = f.table;
   const HANDLE device = &f.legacy;
   auto &caps = f.adapter.vk.caps;
   caps.bresenhamLines = caps.geometryShader = caps.depthClamp = caps.exactUnormDepthBias = caps.instanceDivisor = true;
   static UINT firstVertex;
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE, UINT, UINT first) APIENTRY { ++nativeIo->draws; firstVertex = first; };
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE, UINT, UINT, INT) APIENTRY { ++nativeIo->draws; };

   // Both stages read float, integer and boolean constants and textures.
   HANDLE vertex[2]{}, pixel[2]{};
   for (UINT i = 0; i < 2; ++i) {
      const UINT vs[]{0xfffe0300,
         0x0200001f, 0x80000000, 0x900f0000,                     // dcl_position v0
         0x0200001f, 0x80000000, 0xe00f0000,                     // dcl_position o0
         0x0200001f, 0x80000005, 0xe00f0001,                     // dcl_texcoord o1
         0x0200001f, 0x90000000, 0xa00f0800,                     // dcl_2d s0
         0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40800,         // texldl r0, c0, s0
         0x01000026, 0xf0e40000,                                 // rep i0
         0x03000002, 0x800f0000, 0x80e40000, 0xa0e40001,         // add r0, r0, c1
         0x00000027,                                             // endrep
         0x01000028, 0xe0e40800,                                 // if b0
         0x03000002, 0x800f0000, 0x80e40000, 0xa0e40002 + i,     // add r0, r0, c2 or c3
         0x0000002b,                                             // endif
         0x03000005, 0xe00f0000, 0x90e40000, 0x80e40000,         // mul o0, v0, r0
         0x02000001, 0xe00f0001, 0x80e40000, 0xffff};            // mov o1, r0
      const UINT ps[]{0xffff0300,
         0x0200001f, 0x80000005, 0x900f0000,                     // dcl_texcoord v0
         0x0200001f, 0x90000000, 0xa00f0800,                     // dcl_2d s0
         0x0200001f, 0x90000000, 0xa00f0801,                     // dcl_2d s1
         0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800,         // texld r0, v0, s0
         0x03000042, 0x800f0001, 0x90e40000, 0xa0e40801,         // texld r1, v0, s1
         0x03000005, 0x800f0000, 0x80e40000, 0x80e40001,         // mul r0, r0, r1
         0x01000026, 0xf0e40000,                                 // rep i0
         0x03000002, 0x800f0000, 0x80e40000, 0xa0e40001,         // add r0, r0, c1
         0x00000027,                                             // endrep
         0x01000028, 0xe0e40800,                                 // if b0
         0x03000002, 0x800f0000, 0x80e40000, 0xa0e40002 + i,     // add r0, r0, c2 or c3
         0x0000002b,                                             // endif
         0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}; // mul oC0, r0, c0
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
      D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
      vertex[i] = v.ShaderHandle;
      pixel[i] = p.ShaderHandle;
   }
   HANDLE layouts[2]{};
   for (UINT i = 0; i < 2; ++i) {
      const D3DDDIVERTEXELEMENT element{0, WORD(4 * i), D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
      decl.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK);
      layouts[i] = decl.ShaderHandle;
   }
   Surface *textures[3]{};
   for (auto *&texture : textures) {
      D3DDDI_SURFACEINFO info{};
      info.Width = info.Height = 4;
      D3DDDIARG_CREATERESOURCE2 create{};
      create.Format = D3DDDIFMT_A8R8G8B8;
      create.Pool = D3DDDIPOOL_VIDEOMEMORY;
      create.pSurfList = &info;
      create.SurfCount = create.MipLevels = 1;
      create.Flags.Texture = 1;
      CHECK(t.pfnCreateResource2(device, &create) == S_OK);
      texture = static_cast<Surface *>(create.hResource);
   }
   const float vertices[2][16]{{-1, -1, .5f, 1, 1, -1, .5f, 1, 0, 1, .5f, 1}, {-1, 1, .5f, 1, 1, 1, .5f, 1, 0, -1, .5f, 1}};
   const UINT16 numbers[2][4]{{0, 1, 2, 0}, {2, 1, 0, 0}};
   Surface *streams[2]{}, *indices[2]{};
   for (UINT i = 0; i < 2; ++i) {
      streams[i] = native_buffer(f, vertices[i], sizeof(vertices[i]));
      indices[i] = native_buffer(f, numbers[i], sizeof(numbers[i]), false, 2);
   }
   Surface depth{};
   depth.owner = &f.legacy;
   depth.depthTarget = depth.stencil = true;
   depth.width = 96;
   depth.height = 64;
   depth.format = DXGI_FORMAT_D24_UNORM_S8_UINT;
   new (depth.view) View{};
   register_surface(&f.legacy, &depth);

   const auto stream = [&](Surface *buffer) {
      const D3DDDIARG_SETSTREAMSOURCE args{0, buffer, 0, 16};
      return t.pfnSetStreamSource(device, &args);
   };
   const auto index = [&](Surface *buffer) {
      const D3DDDIARG_SETINDICES args{buffer, 2};
      return t.pfnSetIndices(device, &args);
   };
   const auto state = [&](D3DRENDERSTATETYPE id, UINT value) {
      const D3DDDIARG_RENDERSTATE args{D3DDDIRENDERSTATETYPE(id), value};
      return t.pfnSetRenderState(device, &args);
   };
   const auto stage = [&](UINT sampler, D3DDDITEXTURESTAGESTATETYPE id, UINT value) {
      const D3DDDIARG_TEXTURESTAGESTATE args{sampler, id, value};
      return t.pfnSetTextureStageState(device, &args);
   };
   const auto bits = [](float value) { UINT result; std::memcpy(&result, &value, sizeof(result)); return result; };
   const auto draw = [&](D3DPRIMITIVETYPE type = D3DPT_TRIANGLELIST) {
      const D3DDDIARG_DRAWPRIMITIVE args{type, 0, 1};
      return t.pfnDrawPrimitive(device, &args, nullptr);
   };

   std::vector<bool> covered(sizeof(D3DDDI_DEVICEFUNCS) / sizeof(void *));
#define SLOT(member) (offsetof(D3DDDI_DEVICEFUNCS, member) / sizeof(void *))
   // Draws without indices leave a change of the index buffer to later ones.
   const auto stale_now = [&]() { return f.legacy.stale == STALE_ALL ? uint32_t(STALE_ALL) : f.legacy.stale & ~STALE_INDICES; };
   // The state after a normal draw has to be the one after a complete draw,
   // which in turn finds nothing left to upload or create.
   const auto complete = [&]() {
      CHECK(!stale_now());
      const auto reused = handed_over(f);
      const UINT maps = f.io.cbMapAttempts, samplers = f.io.samplerCreates, compiled = creates;
      f.changed();
      CHECK(draw() == S_OK && !stale_now());
      CHECK(f.io.cbMapAttempts == maps && f.io.samplerCreates == samplers && creates == compiled);
      return handed_over(f) == reused;
   };
   UINT steps = 0;
   const auto step = [&](UINT slot, uint32_t stale, UINT dirty, auto &&call, bool visible = true, bool repeated = false) {
      ++steps;
      covered[slot] = true;
      CHECK(!stale_now());
      const auto before = handed_over(f);
      f.device.dirty = 0;
      CHECK(call() == S_OK);
      if (stale_now() != stale) std::fprintf(stderr, "step %u leaves %08x stale, not %08x\n", steps, stale_now(), stale);
      CHECK(stale_now() == stale);
      CHECK(draw() == S_OK && !stale_now() && (f.device.dirty & dirty) == dirty);
      if ((handed_over(f) != before) != visible) std::fprintf(stderr, "step %u: wrong effect\n", steps);
      CHECK((handed_over(f) != before) == visible);
      CHECK(complete());
      if (!marks_changes(slot)) return;
      CHECK(call() == S_OK);
      if (repeated) CHECK(stale_now() == stale && draw() == S_OK);
      CHECK(!stale_now()); // Nothing changes any more.
   };
   const auto unseen = [&](UINT slot, uint32_t stale, auto &&call) { step(slot, stale, 0, call, false); };

   CHECK(f.legacy.stale == STALE_ALL);
   CHECK(t.pfnSetVertexShaderFunc(device, vertex[0]) == S_OK && t.pfnSetPixelShader(device, pixel[0]) == S_OK);
   CHECK(t.pfnSetVertexShaderDecl(device, layouts[0]) == S_OK && stream(streams[0]) == S_OK && index(indices[0]) == S_OK);
   CHECK(t.pfnSetTexture(device, 0, textures[0]) == S_OK && t.pfnSetTexture(device, 1, textures[0]) == S_OK);
   CHECK(t.pfnSetTexture(device, D3DVERTEXTEXTURESAMPLER0, textures[0]) == S_OK);
   const D3DDDIARG_SETDEPTHSTENCIL bindDepth{&depth};
   const RECT scissor{8, 8, 40, 40};
   CHECK(t.pfnSetDepthStencil(device, &bindDepth) == S_OK && t.pfnSetScissorRect(device, &scissor) == S_OK);
   CHECK(draw() == S_OK && !stale_now() && complete());

   // Constants of both stages.
   const D3DDDIARG_SETVERTEXSHADERCONST vf{1, 1};
   const D3DDDIARG_SETVERTEXSHADERCONSTI vi{0, 1};
   const D3DDDIARG_SETVERTEXSHADERCONSTB vb{0, 1};
   const D3DDDIARG_SETPIXELSHADERCONST pf{1, 1};
   const D3DDDIARG_SETPIXELSHADERCONSTI pi{0, 1};
   const D3DDDIARG_SETPIXELSHADERCONSTB pb{0, 1};
   const FLOAT number[]{1, 2, 3, 4};
   const INT count[]{3, 0, 0, 0};
   const BOOL yes = TRUE;
   step(SLOT(pfnSetVertexShaderConst), STALE_VERTEX_REGISTERS, 0, [&] { return t.pfnSetVertexShaderConst(device, &vf, number); });
   step(SLOT(pfnSetVertexShaderConstI), STALE_VERTEX_REGISTERS, 0, [&] { return t.pfnSetVertexShaderConstI(device, &vi, count); });
   step(SLOT(pfnSetVertexShaderConstB), STALE_VERTEX_REGISTERS, 0, [&] { return t.pfnSetVertexShaderConstB(device, &vb, &yes); });
   step(SLOT(pfnSetPixelShaderConst), STALE_PIXEL_REGISTERS, 0, [&] { return t.pfnSetPixelShaderConst(device, &pf, number); });
   step(SLOT(pfnSetPixelShaderConstI), STALE_PIXEL_REGISTERS, 0, [&] { return t.pfnSetPixelShaderConstI(device, &pi, count); });
   step(SLOT(pfnSetPixelShaderConstB), STALE_PIXEL_REGISTERS, 0, [&] { return t.pfnSetPixelShaderConstB(device, &pb, &yes); });
   // Each bank is a buffer of its own, which stays bound. Only what changed is written again.
   static decltype(f.legacy.graphics.pfnVsSetConstantBuffers) bindVertex, bindPixel;
   static UINT bindings;
   bindVertex = f.legacy.graphics.pfnVsSetConstantBuffers;
   bindPixel = f.legacy.graphics.pfnPsSetConstantBuffers;
   bindings = 0;
   f.legacy.graphics.pfnVsSetConstantBuffers = [](D3D10DDI_HDEVICE h, UINT slot, UINT count, const D3D10DDI_HRESOURCE *buffers) APIENTRY {
      ++bindings;
      bindVertex(h, slot, count, buffers);
   };
   f.legacy.graphics.pfnPsSetConstantBuffers = [](D3D10DDI_HDEVICE h, UINT slot, UINT count, const D3D10DDI_HRESOURCE *buffers) APIENTRY {
      ++bindings;
      bindPixel(h, slot, count, buffers);
   };
   const auto uploads = [&] {
      const UINT maps = f.io.cbMapAttempts;
      CHECK(draw() == S_OK && complete());
      return f.io.cbMapAttempts - maps;
   };
   const FLOAT reversed[]{4, 3, 2, 1};
   const INT twice[]{2, 0, 0, 0};
   const BOOL no = FALSE;
   const D3DDDIARG_SETVERTEXSHADERCONST unread{200, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vf, reversed) == S_OK && uploads() == 1 && !uploads());
   CHECK(t.pfnSetVertexShaderConstI(device, &vi, twice) == S_OK && uploads() == 1);
   CHECK(t.pfnSetPixelShaderConstB(device, &pb, &no) == S_OK && uploads() == 1);
   CHECK(t.pfnSetPixelShaderConstI(device, &pi, twice) == S_OK && t.pfnSetPixelShaderConst(device, &pf, reversed) == S_OK);
   CHECK(t.pfnSetVertexShaderConstB(device, &vb, &no) == S_OK && uploads() == 3);
   CHECK(t.pfnSetVertexShaderConst(device, &unread, reversed) == S_OK && !uploads() && !bindings);
   f.legacy.graphics.pfnVsSetConstantBuffers = bindVertex;
   f.legacy.graphics.pfnPsSetConstantBuffers = bindPixel;

   // Textures and samplers, and one sampler which no shader reads.
   constexpr uint32_t vertexSampler = STALE_TEXTURE << pixel_sampler_count;
   const auto texture = [&](UINT sampler, Surface *surface) {
      return [&t, device, sampler, surface] { return t.pfnSetTexture(device, sampler, surface); };
   };
   const uint32_t vertexTextures = dirty_textures(STAGE_VS), pixelTextures = dirty_textures(STAGE_PS);
   step(SLOT(pfnSetTexture), STALE_TEXTURE, pixelTextures, texture(0, textures[1]));
   step(SLOT(pfnSetTexture), STALE_TEXTURE << 1, pixelTextures, texture(1, textures[2]));
   step(SLOT(pfnSetTexture), vertexSampler, vertexTextures, texture(D3DVERTEXTEXTURESAMPLER0, textures[1]));
   // None is another kind, which the sampler constants tell and shaders may depend on.
   constexpr uint32_t pixelKind = STALE_SHADERS | STALE_PIXEL_CONSTANTS, vertexKind = STALE_SHADERS | STALE_VERTEX_CONSTANTS;
   step(SLOT(pfnSetTexture), pixelKind | STALE_TEXTURE, pixelTextures, texture(0, nullptr));
   step(SLOT(pfnSetTexture), pixelKind | STALE_TEXTURE, pixelTextures, texture(0, textures[0]));
   step(SLOT(pfnSetTexture), vertexKind | vertexSampler, vertexTextures, texture(D3DVERTEXTEXTURESAMPLER0, nullptr));
   step(SLOT(pfnSetTexture), vertexKind | vertexSampler, vertexTextures, texture(D3DVERTEXTEXTURESAMPLER0, textures[2]));
   const UINT stages = SLOT(pfnSetTextureStageState);
   step(stages, STALE_TEXTURE, pixelTextures, [&] { return stage(0, D3DDDITSS_MINFILTER, D3DTEXF_LINEAR); });
   step(stages, STALE_TEXTURE << 1, pixelTextures, [&] { return stage(1, D3DDDITSS_ADDRESSU, D3DTADDRESS_CLAMP); });
   step(stages, vertexSampler, vertexTextures, [&] { return stage(D3DVERTEXTEXTURESAMPLER0, D3DDDITSS_ADDRESSV, D3DTADDRESS_CLAMP); });
   step(stages, STALE_TEXTURE, pixelTextures, [&] { return stage(0, D3DDDITSS_SRGBTEXTURE, 1); });
   step(stages, STALE_TEXTURE, pixelTextures, [&] { return stage(0, D3DDDITSS_SRGBTEXTURE, 0); });
   step(stages, STALE_PIXEL_CONSTANTS, 0, [&] { return stage(1, D3DDDITSS_TEXTURETRANSFORMFLAGS, D3DTTFF_PROJECTED | D3DTTFF_COUNT4); });
   unseen(stages, 0, [&] { return stage(1, D3DDDITSS_TEXTURETRANSFORMFLAGS, D3DTTFF_PROJECTED | D3DTTFF_COUNT3); });
   unseen(stages, STALE_TEXTURE << 5, [&] { return stage(5, D3DDDITSS_MINFILTER, D3DTEXF_LINEAR); });
   step(SLOT(pfnSetTexture), pixelKind | STALE_TEXTURE << 5, 0, texture(5, textures[0])); // The sampler constants describe it.

   // Render states, by what they reach.
   const UINT states = SLOT(pfnSetRenderState);
   const auto render = [&](uint32_t stale, UINT dirty, D3DRENDERSTATETYPE id, UINT value) {
      step(states, stale, dirty, [&, id, value] { return state(id, value); });
   };
   // Constants of ours, for the stages which read them.
   const auto readers = [&](ShaderBuffer bank) {
      uint32_t stale = 0;
      if (f.device.stage[STAGE_VS].shader->cbMask >> uint32_t(bank) & 1) stale |= STALE_VERTEX_CONSTANTS;
      if (f.device.stage[STAGE_PS].shader->cbMask >> uint32_t(bank) & 1) stale |= STALE_PIXEL_CONSTANTS;
      return stale;
   };
   CHECK(readers(ShaderBuffer::AlphaTest) == STALE_PIXEL_CONSTANTS && readers(ShaderBuffer::ClipPlanes) == STALE_VERTEX_CONSTANTS);
   CHECK(readers(ShaderBuffer::Point) & STALE_VERTEX_CONSTANTS && !readers(ShaderBuffer::Fog));
   unseen(states, STALE_PIXEL_CONSTANTS, [&] { return state(D3DRS_ALPHAFUNC, D3DCMP_GREATER); }); // Until the test is on.
   render(STALE_PIXEL_CONSTANTS, 0, D3DRS_ALPHATESTENABLE, TRUE);
   render(STALE_PIXEL_CONSTANTS, 0, D3DRS_ALPHAREF, 0x40);
   render(STALE_VERTEX_CONSTANTS, 0, D3DRS_CLIPPLANEENABLE, 1);
   render(readers(ShaderBuffer::Point), 0, D3DRS_POINTSIZE, bits(4));
   unseen(states, 0, [&] { return state(D3DRS_FOGCOLOR, 0x123456); }); // Shader model 3 does its own fog.
   CHECK(state(D3DRS_ALPHAREF, 0x41) == S_OK && uploads() == 1);
   CHECK(state(D3DRS_ALPHAREF, 0x40) == S_OK && state(D3DRS_CLIPPLANEENABLE, 3) == S_OK && uploads() == 2);
   CHECK(state(D3DRS_CLIPPLANEENABLE, 1) == S_OK && t.pfnSetVertexShaderConst(device, &vf, number) == S_OK && uploads() == 2);
   CHECK(t.pfnSetVertexShaderConst(device, &vf, reversed) == S_OK && uploads() == 1);
   render(STALE_DEPTH, DIRTY_DEPTH_STENCIL, D3DRS_ZENABLE, TRUE);
   render(STALE_DEPTH, DIRTY_DEPTH_STENCIL, D3DRS_ZFUNC, D3DCMP_LESS);
   render(STALE_DEPTH, DIRTY_DEPTH_STENCIL, D3DRS_ZWRITEENABLE, FALSE);
   render(STALE_DEPTH, DIRTY_DEPTH_STENCIL, D3DRS_STENCILENABLE, TRUE);
   render(STALE_DEPTH, DIRTY_DEPTH_STENCIL, D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
   render(STALE_DEPTH, DIRTY_DEPTH_STENCIL, D3DRS_STENCILREF, 7);
   render(STALE_BLEND, DIRTY_BLEND, D3DRS_ALPHABLENDENABLE, TRUE);
   render(STALE_BLEND, DIRTY_BLEND, D3DRS_SRCBLEND, D3DBLEND_BLENDFACTOR);
   render(STALE_BLEND, DIRTY_BLEND, D3DRS_DESTBLEND, D3DBLEND_ONE);
   render(STALE_BLEND, DIRTY_BLEND, D3DRS_BLENDFACTOR, 0x80402010);
   render(STALE_BLEND, DIRTY_BLEND, D3DRS_COLORWRITEENABLE, 7);
   render(STALE_RASTERIZER, DIRTY_RASTERIZER, D3DRS_CULLMODE, D3DCULL_CW);
   render(STALE_RASTERIZER, DIRTY_RASTERIZER, D3DRS_CULLMODE, D3DCULL_NONE);
   render(STALE_RASTERIZER, DIRTY_SCISSORS, D3DRS_SCISSORTESTENABLE, TRUE);
   render(STALE_RASTERIZER, DIRTY_SCISSORS, D3DRS_SCISSORTESTENABLE, FALSE);
   render(STALE_RASTERIZER, DIRTY_RASTERIZER, D3DRS_DEPTHBIAS, bits(.125f));
   render(STALE_RASTERIZER, DIRTY_RASTERIZER, D3DRS_SLOPESCALEDEPTHBIAS, bits(2));
   render(STALE_RASTERIZER, DIRTY_RASTERIZER, D3DRS_MULTISAMPLEANTIALIAS, FALSE);
   unseen(states, STALE_BLEND, [&] { return state(D3DRS_MULTISAMPLEMASK, 1); }); // The target has one sample.
   // Any number of changes binds their part once, and nothing else.
   using SetViewports = Counted<&D3D10DDI_DEVICEFUNCS::pfnSetViewports>;
   using SetRasterizer = Counted<&D3D10DDI_DEVICEFUNCS::pfnSetRasterizerState>;
   using SetDepth = Counted<&D3D10DDI_DEVICEFUNCS::pfnSetDepthStencilState>;
   using SetBlend = Counted<&D3D10DDI_DEVICEFUNCS::pfnSetBlendState>;
   const auto binds = [&](UINT rasterizer, UINT depthStencil, UINT blend, UINT dirty, UINT viewport = 0) {
      SetViewports::install(f.legacy.graphics);
      SetRasterizer::install(f.legacy.graphics);
      SetDepth::install(f.legacy.graphics);
      SetBlend::install(f.legacy.graphics);
      for (UINT i = 0; i < 2; ++i) CHECK(draw() == S_OK);
      CHECK(SetViewports::calls == viewport && SetRasterizer::calls == rasterizer);
      CHECK(SetDepth::calls == depthStencil && SetBlend::calls == blend);
      SetViewports::remove(f.legacy.graphics);
      SetRasterizer::remove(f.legacy.graphics);
      SetDepth::remove(f.legacy.graphics);
      SetBlend::remove(f.legacy.graphics);
      CHECK(f.device.dirty == dirty && complete());
      f.device.dirty = 0;
   };
   f.device.dirty = 0;
   binds(0, 0, 0, 0);
   CHECK(state(D3DRS_ZFUNC, D3DCMP_ALWAYS) == S_OK && state(D3DRS_ZWRITEENABLE, TRUE) == S_OK && state(D3DRS_STENCILREF, 9) == S_OK);
   binds(0, 1, 0, DIRTY_DEPTH_STENCIL);
   CHECK(f.device.depthStencil->desc.DepthFunc == D3D10_DDI_COMPARISON_ALWAYS && f.device.stencilRef == 9 &&
         f.device.depthStencil->desc.DepthWriteMask == D3D10_DDI_DEPTH_WRITE_MASK_ALL);
   CHECK(state(D3DRS_SRCBLEND, D3DBLEND_ZERO) == S_OK && state(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR) == S_OK);
   binds(0, 0, 1, DIRTY_BLEND);
   CHECK(f.device.blend->equations[0].srcColorBlendFactor == VK_BLEND_FACTOR_ZERO &&
         f.device.blend->equations[0].dstColorBlendFactor == VK_BLEND_FACTOR_SRC_COLOR);
   CHECK(state(D3DRS_CULLMODE, D3DCULL_CCW) == S_OK && state(D3DRS_SCISSORTESTENABLE, TRUE) == S_OK);
   binds(1, 0, 0, DIRTY_RASTERIZER | DIRTY_SCISSORS);
   CHECK(state(D3DRS_SCISSORTESTENABLE, FALSE) == S_OK && state(D3DRS_ZFUNC, D3DCMP_LESS) == S_OK && state(D3DRS_BLENDFACTOR, 5) == S_OK);
   binds(1, 1, 1, DIRTY_SCISSORS | DIRTY_DEPTH_STENCIL | DIRTY_BLEND);
   // One which goes back before anything is drawn is a change like any other.
   CHECK(state(D3DRS_ZFUNC, D3DCMP_ALWAYS) == S_OK && state(D3DRS_ZFUNC, D3DCMP_LESS) == S_OK);
   binds(0, 1, 0, DIRTY_DEPTH_STENCIL);
   unseen(states, 0, [&] { return state(D3DRS_LASTPIXEL, FALSE); });              // For lines, see below.
   unseen(states, 0, [&] { return state(D3DRS_DITHERENABLE, TRUE); });

   // The viewport, which also limits the scissor, and its range of depths.
   const auto viewport = [&t, device](DWORD x, DWORD y, DWORD width, DWORD height) {
      return [&t, device, x, y, width, height] {
         const D3DDDIARG_VIEWPORTINFO args{x, y, width, height};
         return t.pfnSetViewport(device, &args);
      };
   };
   const auto depths = [&t, device](float first, float last) {
      return [&t, device, first, last] {
         const D3DDDIARG_ZRANGE args{first, last};
         return t.pfnSetZRange(device, &args);
      };
   };
   const auto cut = [&t, device](LONG left, LONG top, LONG right, LONG bottom) {
      return [&t, device, left, top, right, bottom] {
         const RECT args{left, top, right, bottom};
         return t.pfnSetScissorRect(device, &args);
      };
   };
   const auto scissor_is = [&](LONG left, LONG top, LONG right, LONG bottom) {
      const auto &now = f.device.scissors[0];
      return now.left == left && now.top == top && now.right == right && now.bottom == bottom;
   };
   const UINT views = SLOT(pfnSetViewport), ranges = SLOT(pfnSetZRange), cuts = SLOT(pfnSetScissorRect);
   step(views, STALE_VIEWPORT | STALE_RASTERIZER, DIRTY_VIEWPORTS | DIRTY_SCISSORS, viewport(4, 4, 32, 32));
   CHECK(scissor_is(4, 4, 36, 36));
   step(ranges, STALE_VIEWPORT, DIRTY_VIEWPORTS, depths(.25f, 1));
   step(ranges, STALE_VIEWPORT, DIRTY_VIEWPORTS, depths(.25f, .75f));
   unseen(cuts, 0, cut(8, 8, 48, 24)); // Until the test is on.
   CHECK(scissor_is(4, 4, 36, 36));
   render(STALE_RASTERIZER, DIRTY_SCISSORS, D3DRS_SCISSORTESTENABLE, TRUE);
   CHECK(scissor_is(8, 8, 36, 24));
   step(cuts, STALE_RASTERIZER, DIRTY_SCISSORS, cut(8, 8, 20, 48));
   CHECK(scissor_is(8, 8, 20, 36));
   step(views, STALE_VIEWPORT | STALE_RASTERIZER, DIRTY_VIEWPORTS | DIRTY_SCISSORS, viewport(0, 10, 16, 16));
   CHECK(scissor_is(8, 10, 16, 26));
   f.device.dirty = 0;
   CHECK(viewport(2, 2, 40, 40)() == S_OK && depths(0, .5f)() == S_OK && cut(4, 4, 8, 8)() == S_OK && cut(4, 4, 9, 9)() == S_OK);
   binds(1, 0, 0, DIRTY_VIEWPORTS | DIRTY_SCISSORS, 1);
   CHECK(depths(0, 1)() == S_OK);
   binds(0, 0, 0, DIRTY_VIEWPORTS, 1);
   CHECK(cut(8, 8, 40, 40)() == S_OK);
   binds(1, 0, 0, DIRTY_SCISSORS);
   for (UINT side = 0; side < 4; ++side) { // Each of them counts.
      LONG v[4]{2, 2, 40, 40}, r[4]{8, 8, 40, 40};
      for (UINT i = 0; i <= side; ++i) --v[i], --r[i];
      step(views, STALE_VIEWPORT | STALE_RASTERIZER, DIRTY_VIEWPORTS, viewport(v[0], v[1], v[2], v[3]));
      step(cuts, STALE_RASTERIZER, DIRTY_SCISSORS, cut(r[0], r[1], r[2], r[3]));
      CHECK(scissor_is(r[0], r[1], std::min(r[2], v[0] + v[2]), std::min(r[3], v[1] + v[3])));
   }
   CHECK(viewport(0, 0, 0, 0)() == E_INVALIDARG && viewport(90, 0, 32, 32)() == D3DERR_INVALIDCALL && depths(.5f, .25f)() == E_INVALIDARG && !stale_now());
   render(STALE_RASTERIZER, DIRTY_SCISSORS, D3DRS_SCISSORTESTENABLE, FALSE);

   // Clip planes, of which only those that are on count.
   const auto plane = [&t, device](UINT i, float distance) {
      return [&t, device, i, distance] {
         const D3DDDIARG_SETCLIPPLANE args{i, {1, 2, 3, distance}};
         return t.pfnSetClipPlane(device, &args);
      };
   };
   CHECK(f.legacy.clip.mask == 1);
   step(SLOT(pfnSetClipPlane), STALE_VERTEX_CONSTANTS, 0, plane(0, 4));
   unseen(SLOT(pfnSetClipPlane), STALE_VERTEX_CONSTANTS, plane(3, 4));
   CHECK(plane(0, 5)() == S_OK && uploads() == 1 && plane(6, 5)() == E_INVALIDARG && !stale_now());

   // Shaders and vertex layouts, and vertices.
   step(SLOT(pfnSetVertexShaderFunc), STALE_SHADERS, dirty_shader(STAGE_VS), [&] { return t.pfnSetVertexShaderFunc(device, vertex[1]); });
   step(SLOT(pfnSetPixelShader), STALE_SHADERS, dirty_shader(STAGE_PS), [&] { return t.pfnSetPixelShader(device, pixel[1]); });
   step(SLOT(pfnSetVertexShaderDecl), STALE_SHADERS, DIRTY_VERTEX_INPUT, [&] { return t.pfnSetVertexShaderDecl(device, layouts[1]); });
   unseen(SLOT(pfnSetStreamSource), STALE_STREAMS, [&] { return stream(streams[1]); });
   CHECK(f.device.vb[0].buffer == R(streams[1]->resource()));
   // The driver does not know when the memory changes, so it never belongs to
   // what is in place already.
   const D3DDDIARG_SETSTREAMSOURCEUM user{0, 16};
   CHECK(t.pfnSetStreamSourceUm(device, &user, vertices[0]) == S_OK && f.legacy.stale & STALE_STREAMS);
   for (UINT i = 0; i < 2; ++i) CHECK(draw() == S_OK && f.legacy.stale & STALE_STREAMS && !(f.legacy.stale & ~STALE_BUFFERS));
   covered[SLOT(pfnSetStreamSourceUm)] = true;
   CHECK(f.device.vb[0].buffer != R(streams[1]->resource()) && stream(nullptr) == S_OK && draw() == D3DERR_INVALIDCALL);
   CHECK(stream(streams[1]) == S_OK && draw() == S_OK);
   CHECK(f.device.vb[0].buffer == R(streams[1]->resource()) && complete());
   const D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1};
   for (UINT i = 0; i < 2; ++i) {
      unseen(SLOT(pfnSetIndices), 0, [&] { return index(indices[i]); });
      CHECK(f.legacy.stale == STALE_INDICES);
      unseen(SLOT(pfnDrawIndexedPrimitive), 0, [&] { return t.pfnDrawIndexedPrimitive(device, &indexed); });
      CHECK(t.pfnDrawIndexedPrimitive(device, &indexed) == S_OK && f.device.indexBuffer == R(indices[i]->resource()));
      CHECK(!f.legacy.stale && index(indices[i]) == S_OK && !f.legacy.stale);
   }
   for (UINT i = 0; i < 2; ++i) { // The vertices stay in place.
      CHECK(t.pfnSetIndicesUm(device, 2, numbers[i]) == S_OK && f.legacy.stale & STALE_INDICES);
      CHECK(t.pfnDrawIndexedPrimitive(device, &indexed) == S_OK && f.legacy.stale & STALE_INDICES);
      const BYTE *used = f.io.memory.at(f.device.indexBuffer).data() + f.device.indexOffset;
      CHECK(f.device.indexBuffer != R(indices[1]->resource()) && !std::memcmp(used, numbers[i], 3 * sizeof(numbers[i][0])));
   }
   // Instances take indices. Another number of them is up to the draw alone.
   static UINT instances;
   f.legacy.graphics.pfnDrawIndexedInstanced = [](D3D10DDI_HDEVICE, UINT, UINT count, UINT, INT, UINT) APIENTRY {
      ++nativeIo->draws;
      instances = count;
   };
   const auto frequency = [&](UINT stream, UINT value) {
      const D3DDDIARG_SETSTREAMSOURCEFREQ args{stream, value};
      return t.pfnSetStreamSourceFreq(device, &args);
   };
   const auto draw_indexed = [&] { return t.pfnDrawIndexedPrimitive(device, &indexed); };
   constexpr uint32_t rates = STALE_SHADERS | STALE_STREAMS; // Which streams the shader may take that way.
   CHECK(index(indices[1]) == S_OK && draw_indexed() == S_OK && !f.legacy.stale);
   for (UINT i = 0; i < 2; ++i) {
      CHECK(frequency(0, D3DSTREAMSOURCE_INDEXEDDATA | 3) == S_OK && stale_now() == rates && draw() == D3DERR_NOTAVAILABLE);
      const UINT before = f.io.draws;
      CHECK(draw_indexed() == S_OK && f.io.draws == before + 1 && instances == 3);
      CHECK(draw() == D3DERR_NOTAVAILABLE && f.io.draws == before + 1);
      CHECK(draw_indexed() == S_OK && !(f.legacy.stale & ~STALE_BUFFERS));
      const uint32_t left = f.legacy.stale;
      CHECK(frequency(0, D3DSTREAMSOURCE_INDEXEDDATA | 5) == S_OK && f.legacy.stale == left && draw_indexed() == S_OK && instances == 5);
      // This layout has nothing in the other stream.
      CHECK(frequency(1, D3DSTREAMSOURCE_INSTANCEDATA | 2) == S_OK && f.legacy.stale == (left | rates) && draw_indexed() == S_OK);
      CHECK(frequency(0, 1) == S_OK && f.legacy.stale & STALE_SHADERS && draw_indexed() == S_OK && f.io.draws == before + 5);
      CHECK(frequency(1, 1) == S_OK && f.legacy.stale & STALE_SHADERS && draw() == S_OK && !f.legacy.stale && complete());
   }
   unseen(SLOT(pfnSetStreamSourceFreq), 0, [&] { return frequency(0, 1); });
   unseen(SLOT(pfnSetStreamSourceFreq), rates, [&] { return frequency(2, D3DSTREAMSOURCE_INSTANCEDATA | 1); }); // Of no use here.
   unseen(SLOT(pfnSetStreamSourceFreq), rates, [&] { return frequency(2, 1); });
   CHECK(frequency(0, 0) == E_INVALIDARG && frequency(0, 2) == D3DERR_NOTAVAILABLE && !stale_now());
   CHECK(index(nullptr) == S_OK && t.pfnDrawIndexedPrimitive(device, &indexed) == D3DERR_INVALIDCALL && draw() == S_OK);
   unseen(SLOT(pfnSetIndicesUm), 0, [&] { return t.pfnSetIndicesUm(device, 2, numbers[1]); });
   const D3DDDIARG_DRAWPRIMITIVE plain{D3DPT_TRIANGLELIST, 0, 1};
   unseen(SLOT(pfnDrawPrimitive), 0, [&] { return t.pfnDrawPrimitive(device, &plain, nullptr); });
   const D3DDDIARG_DRAWPRIMITIVE2 plain2{D3DPT_TRIANGLELIST, 0, 1};
   // Bound in a way of its own, so the next draw does that again.
   step(SLOT(pfnDrawPrimitive2), STALE_STREAMS, 0, [&] { return t.pfnDrawPrimitive2(device, &plain2); }, false, true);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 indexed2{};
   indexed2.PrimitiveType = D3DPT_TRIANGLELIST;
   indexed2.NumVertices = 3;
   indexed2.PrimitiveCount = 1;
   step(SLOT(pfnDrawIndexedPrimitive2), STALE_STREAMS, 0,
        [&] { return t.pfnDrawIndexedPrimitive2(device, &indexed2, 2, numbers[0], nullptr); }, false, true);
   // They start or read their indices where the buffers which are bound do not say.
   const D3DDDIARG_DRAWPRIMITIVE2 second{D3DPT_TRIANGLELIST, 16, 1};
   CHECK(index(indices[1]) == S_OK);
   for (UINT i = 0; i < 4; ++i) {
      const auto &vb = f.device.vb[0];
      if (i & 1) f.legacy.stale = STALE_ALL;
      CHECK(t.pfnDrawPrimitive2(device, &second) == S_OK && vb.buffer == R(streams[1]->resource()) && vb.offset + firstVertex * vb.stride == 16);
      if (i & 1) f.legacy.stale = STALE_ALL;
      CHECK(t.pfnDrawIndexedPrimitive2(device, &indexed2, 2, numbers[0], nullptr) == S_OK && f.device.indexBuffer != R(indices[1]->resource()));
      CHECK(!std::memcmp(f.io.memory.at(f.device.indexBuffer).data() + f.device.indexOffset, numbers[0], 3 * sizeof(numbers[0][0])));
   }
   CHECK(draw() == S_OK && complete());
   const D3DDDIARG_WINFO w{0, 1};
   unseen(SLOT(pfnUpdateWInfo), 0, [&] { return t.pfnUpdateWInfo(device, &w); });

   // All vertices in one place, but no more of them than Direct3D has.
   const D3DDDIARG_SETSTREAMSOURCE same{0, streams[1], 0, 0};
   D3DDDIARG_DRAWINDEXEDPRIMITIVE many{D3DPT_TRIANGLELIST, 0, 0, max_vertex_index + 1, 0, 1};
   CHECK(index(indices[1]) == S_OK && t.pfnSetStreamSource(device, &same) == S_OK);
   for (UINT i = 0; i < 2; ++i) CHECK(t.pfnDrawIndexedPrimitive(device, &many) == S_OK && !f.legacy.stale);
   CHECK(f.device.vb[0].buffer == R(streams[1]->resource()) && !f.device.vb[0].stride);
   ++many.NumVertices;
   const UINT drawn = f.io.draws;
   for (UINT i = 0; i < 2; ++i) CHECK(t.pfnDrawIndexedPrimitive(device, &many) == E_INVALIDARG && f.io.draws == drawn);
   // What lies too far into a vertex for the GPU is copied to other offsets.
   BYTE farData[2056]{};
   std::memcpy(farData + 2044, vertices[0], 12);
   const D3DDDIVERTEXELEMENT farElement{0, 2044, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL farLayout{};
   farLayout.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &farLayout, &farElement) == S_OK);
   Surface *farStream = native_buffer(f, farData, sizeof(farData));
   const D3DDDIARG_SETSTREAMSOURCE farSource{0, farStream, 0, 0};
   CHECK(t.pfnSetVertexShaderDecl(device, farLayout.ShaderHandle) == S_OK && t.pfnSetStreamSource(device, &farSource) == S_OK);
   for (UINT i = 0; i < 2; ++i) {
      CHECK(draw() == S_OK);
      const auto &bound = f.device.vb[0];
      CHECK(bound.buffer != R(farStream->resource()) && !std::memcmp(f.io.memory.at(bound.buffer).data() + bound.offset, vertices[0], 12));
   }
   CHECK(t.pfnSetVertexShaderDecl(device, layouts[1]) == S_OK && stream(streams[1]) == S_OK && draw() == S_OK && complete());

   // Locks of buffers matter to these only, and of textures where they are bound.
   f.legacy.stale = 0;
   for (Surface *surface : {streams[1], indices[1], textures[0], textures[1], textures[2]}) {
      const uint32_t stale = surface == streams[1] ? STALE_STREAMS : surface == indices[1] ? STALE_INDICES :
         surface == textures[0] ? STALE_TEXTURE | STALE_TEXTURE << 5 :
         surface == textures[2] ? STALE_TEXTURE << 1 | vertexSampler : 0;
      D3DDDIARG_LOCK lock{surface};
      const D3DDDIARG_UNLOCK unlock{surface};
      surface->lockable = true;
      // Changed vertices would find their storage in use and be copied.
      if (surface->isBuffer()) lock.Flags.ReadOnly = 1;
      else lock.Flags.WriteOnly = 1;
      CHECK(!f.legacy.stale && t.pfnLock(device, &lock) == S_OK && f.legacy.stale == stale);
      f.legacy.stale = 0;
      CHECK(t.pfnUnlock(device, &unlock) == S_OK && f.legacy.stale == stale);
      f.changed();
      CHECK(draw() == S_OK && complete());
      f.legacy.stale = 0;
   }
   // Whether these are locked is among the first things a draw looks at.
   D3DDDIARG_LOCK lockDepth{&depth};
   lockDepth.Flags.ReadOnly = 1;
   CHECK(t.pfnLock(device, &lockDepth) == D3DERR_INVALIDCALL && f.legacy.stale == STALE_ALL);
   f.changed();
   CHECK(draw() == S_OK);
   covered[SLOT(pfnLock)] = covered[SLOT(pfnUnlock)] = true;

   // Fixed-function pixels: their constants, and what selects another shader.
   CHECK(t.pfnSetPixelShader(device, nullptr) == S_OK && stale_now() == STALE_SHADERS);
   CHECK(stage(0, D3DDDITSS_COLOROP, D3DTOP_MODULATE) == S_OK && stage(0, D3DDDITSS_COLORARG1, D3DTA_TFACTOR) == S_OK);
   CHECK(stage(0, D3DDDITSS_COLORARG2, D3DTA_CONSTANT) == S_OK && draw() == S_OK && complete());
   CHECK(readers(ShaderBuffer::Fog) == STALE_PIXEL_CONSTANTS); // Shader model 3 does its own fog.
   render(STALE_PIXEL_CONSTANTS, 0, D3DRS_FOGENABLE, TRUE);
   render(STALE_PIXEL_CONSTANTS, 0, D3DRS_FOGCOLOR, 0x102030);
   render(STALE_PIXEL_CONSTANTS, 0, D3DRS_TEXTUREFACTOR, 0x11223344);
   CHECK(state(D3DRS_TEXTUREFACTOR, 0x44332211) == S_OK && uploads() == 1);
   CHECK(state(D3DRS_FOGCOLOR, 0x302010) == S_OK && uploads() == 1);
   step(stages, STALE_PIXEL_CONSTANTS, 0, [&] { return stage(0, D3DDDITSS_CONSTANT, 0x55667788); });
   unseen(stages, STALE_PIXEL_CONSTANTS, [&] { return stage(0, D3DDDITSS_BUMPENVMAT00, bits(.5f)); }); // Not read here.
   step(stages, STALE_SHADERS, dirty_shader(STAGE_PS), [&] { return stage(0, D3DDDITSS_COLOROP, D3DTOP_ADD); });
   render(STALE_SHADERS, dirty_shader(STAGE_PS), D3DRS_SPECULARENABLE, TRUE);
   unseen(stages, 0, [&] { return stage(0, D3DDDITSS_TEXCOORDINDEX, 1); }); // The vertex shader's business here.
   // Going back to earlier combinations neither generates nor compiles again.
   // Whatever comes to the same program shares its shader.
   auto *added = f.device.stage[STAGE_PS].shader;
   UINT known = creates;
   step(stages, STALE_SHADERS, dirty_shader(STAGE_PS), [&] { return stage(0, D3DDDITSS_COLOROP, D3DTOP_SELECTARG1); });
   auto *first = f.device.stage[STAGE_PS].shader;
   CHECK(creates > known);
   known = creates;
   unseen(stages, STALE_SHADERS, [&] { return stage(0, D3DDDITSS_COLORARG2, D3DTA_DIFFUSE); }); // Not an operand of the first.
   unseen(stages, STALE_SHADERS, [&] { return stage(1, D3DDDITSS_COLORARG2, D3DTA_TFACTOR); }); // Of a stage that is off.
   CHECK(f.device.stage[STAGE_PS].shader == first && stage(0, D3DDDITSS_COLORARG2, D3DTA_CONSTANT) == S_OK);
   for (UINT i = 0; i < 3; ++i) {
      CHECK(stage(0, D3DDDITSS_COLOROP, D3DTOP_ADD) == S_OK && draw() == S_OK && f.device.stage[STAGE_PS].shader == added);
      CHECK(stage(0, D3DDDITSS_COLOROP, D3DTOP_SELECTARG1) == S_OK && draw() == S_OK && f.device.stage[STAGE_PS].shader == first);
   }
   CHECK(creates == known && complete());
   // The same for generated vertices.
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITIONT, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL transformed{};
   transformed.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &transformed, &element) == S_OK);
   CHECK(t.pfnSetVertexShaderDecl(device, transformed.ShaderHandle) == S_OK && draw() == S_OK && complete());
   CHECK(creates > known);
   known = creates;
   unseen(stages, STALE_SHADERS, [&] { return stage(0, D3DDDITSS_TEXCOORDINDEX, 2); }); // The layout has no coordinates.
   // They undo the viewport and do not take instances.
   step(views, STALE_VIEWPORT | STALE_RASTERIZER | STALE_VERTEX_CONSTANTS, DIRTY_VIEWPORTS | DIRTY_SCISSORS, viewport(0, 0, 64, 32));
   step(ranges, STALE_VIEWPORT | STALE_VERTEX_CONSTANTS, DIRTY_VIEWPORTS, depths(0, .5f));
   CHECK(viewport(0, 0, 32, 64)() == S_OK && uploads() == 1 && depths(0, 1)() == S_OK && uploads() == 1);
   CHECK(index(indices[1]) == S_OK && frequency(0, D3DSTREAMSOURCE_INDEXEDDATA | 3) == S_OK && f.legacy.stale == STALE_ALL);
   CHECK(draw_indexed() == D3DERR_NOTAVAILABLE && frequency(0, 1) == S_OK && draw_indexed() == S_OK && draw() == S_OK && complete());
   CHECK(creates == known && t.pfnSetVertexShaderDecl(device, layouts[0]) == S_OK && draw() == S_OK && complete());
   CHECK(t.pfnSetPixelShader(device, pixel[0]) == S_OK && draw() == S_OK && complete());
   unseen(stages, 0, [&] { return stage(0, D3DDDITSS_COLOROP, D3DTOP_MODULATE); }); // Of no use to an application's shader.
   // Queries count what is drawn between their calls, but change nothing about it.
   static UINT began, ended, asked; began = ended = asked = 0;
   f.legacy.graphics.pfnCreateQuery = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_CREATEQUERY *, D3D10DDI_HQUERY query,
                                         D3D10DDI_HRTQUERY) APIENTRY {
      new (query.pDrvPrivate) Query{D(h)};
   };
   f.legacy.graphics.pfnDestroyQuery = [](D3D10DDI_HDEVICE, D3D10DDI_HQUERY query) APIENTRY {
      static_cast<Query *>(query.pDrvPrivate)->~Query();
   };
   f.legacy.graphics.pfnQueryBegin = [](D3D10DDI_HDEVICE, D3D10DDI_HQUERY) APIENTRY { ++began; };
   f.legacy.graphics.pfnQueryEnd = [](D3D10DDI_HDEVICE, D3D10DDI_HQUERY query) APIENTRY {
      static_cast<Query *>(query.pDrvPrivate)->state = QueryState::Ended;
      ++ended;
   };
   f.legacy.graphics.pfnQueryGetData = [](D3D10DDI_HDEVICE h, D3D10DDI_HQUERY, void *data, UINT bytes, UINT flags) APIENTRY {
      CHECK(bytes == sizeof(UINT64) && flags == D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
      const UINT64 count = 77;
      std::memcpy(data, &count, sizeof(count));
      if (!(asked++ & 1)) nativeIo->owner->error = DXGI_DDI_ERR_WASSTILLDRAWING;
   };
   install_query_functions(&t);
   D3DDDIARG_CREATEQUERY counted{D3DDDIQUERYTYPE_OCCLUSION};
   CHECK(t.pfnCreateQuery(device, &counted) == S_OK && draw() == S_OK);
   D3DDDIARG_ISSUEQUERY begin{counted.hQuery}, end{counted.hQuery};
   begin.Flags.Begin = end.Flags.End = 1;
   DWORD visible = 0;
   const D3DDDIARG_GETQUERYDATA ask{counted.hQuery, &visible};
   unseen(SLOT(pfnIssueQuery), 0, [&] { return t.pfnIssueQuery(device, &begin); });
   unseen(SLOT(pfnIssueQuery), 0, [&] { return t.pfnIssueQuery(device, &end); });
   CHECK(began == 2 && ended == 2 && t.pfnGetQueryData(device, &ask) == S_FALSE && !stale_now());
   unseen(SLOT(pfnGetQueryData), 0, [&] { const HRESULT hr = t.pfnGetQueryData(device, &ask); ++asked; return hr; });
   CHECK(asked == 5 && visible == 77);
   const D3DDDIARG_ISSUEQUERY neither{counted.hQuery};
   CHECK(t.pfnIssueQuery(device, &neither) == E_INVALIDARG && !stale_now());
   CHECK(t.pfnDestroyQuery(device, counted.hQuery) == S_OK && draw() == S_OK);

   // Other targets leave everything to the next draw, the same ones nothing.
   const auto marks_all = [&](HRESULT hr) { CHECK(hr == S_OK && f.legacy.stale == STALE_ALL && draw() == S_OK && complete()); };
   const D3DDDIARG_SETDEPTHSTENCIL noDepth{}, notDepth{streams[0]};
   const D3DDDIARG_SETRENDERTARGET unused{1};
   marks_all(t.pfnSetDepthStencil(device, &noDepth));
   CHECK(t.pfnSetDepthStencil(device, &noDepth) == S_OK && !stale_now());
   marks_all(t.pfnSetDepthStencil(device, &bindDepth));
   CHECK(t.pfnSetDepthStencil(device, &bindDepth) == S_OK && t.pfnSetDepthStencil(device, &notDepth) == D3DERR_INVALIDCALL && !stale_now());
   CHECK(t.pfnSetRenderTarget(device, &unused) == S_OK && !stale_now());
   // The common device may have taken a part of what it refused.
   const auto bindTargets = f.legacy.graphics.pfnSetRenderTargets;
   for (UINT i = 0; i < 2; ++i) {
      f.legacy.targets[1] = i ? &f.target : nullptr; // Another one to be removed.
      f.legacy.graphics.pfnSetRenderTargets = [](D3D10DDI_HDEVICE, const D3D10DDI_HRENDERTARGETVIEW *, UINT, UINT,
                                                 D3D10DDI_HDEPTHSTENCILVIEW) APIENTRY { nativeIo->owner->error = E_OUTOFMEMORY; };
      CHECK((i ? t.pfnSetRenderTarget(device, &unused) : t.pfnSetDepthStencil(device, &noDepth)) == E_OUTOFMEMORY);
      CHECK(f.legacy.stale == STALE_ALL && f.legacy.depthTarget == &depth && (!i || f.legacy.targets[1] == &f.target));
      f.legacy.graphics.pfnSetRenderTargets = bindTargets;
      f.legacy.targets[1] = nullptr;
      CHECK(draw() == S_OK && complete());
   }
   covered[SLOT(pfnSetDepthStencil)] = covered[SLOT(pfnSetRenderTarget)] = true;
   for (UINT slot = 0; slot < covered.size(); ++slot) CHECK(!marks_changes(slot) || covered[slot]);

   // What is refused changes nothing.
   const D3DDDIARG_SETVERTEXSHADERCONST beyond{256, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &beyond, number) == E_INVALIDARG && state(D3DRS_CULLMODE, 9) == E_INVALIDARG);
   CHECK(t.pfnSetTexture(device, 0, &t) == D3DERR_INVALIDCALL && t.pfnSetPixelShader(device, &t) == E_INVALIDARG);
   CHECK(state(D3DRS_CLIPPLANEENABLE, 64) == E_INVALIDARG && !stale_now());

   // A line has a state of its own. It must neither leave it to the triangles
   // which follow nor take over theirs.
   CHECK(state(D3DRS_LASTPIXEL, TRUE) == S_OK && !stale_now());
   const auto triangles = handed_over(f);
   for (UINT i = 0; i < 2; ++i) {
      CHECK(draw(D3DPT_LINELIST) == S_OK && f.legacy.stale == STALE_ALL && handed_over(f) != triangles);
      CHECK(f.device.stage[STAGE_GS].shader && draw() == S_OK && handed_over(f) == triangles && complete());
   }

   // After a failure the next draw starts over, whatever the failed one did.
   const auto fails = [&](bool &fault, HRESULT hr) {
      const UINT draws = f.io.draws;
      CHECK(hr == S_OK && f.legacy.stale && !(f.legacy.stale & ~STALE_PARTS));
      fault = true;
      CHECK(draw() == E_OUTOFMEMORY && !fault && f.io.draws == draws && f.legacy.stale == STALE_ALL);
      CHECK(draw() == S_OK && complete());
   };
   const FLOAT others[]{5, 6, 7, 8};
   fails(f.io.failConstantMap, t.pfnSetVertexShaderConst(device, &vf, others));
   fails(f.io.failConstantMap, t.pfnSetPixelShaderConst(device, &pf, others));
   CHECK(t.pfnSetPixelShaderConst(device, &pf, number) == S_OK); // Which does not hide what fails before it.
   fails(f.io.failConstantMap, t.pfnSetVertexShaderConst(device, &vf, number));
   fails(f.io.failSamplerCreate, stage(1, D3DDDITSS_MAGFILTER, D3DTEXF_LINEAR));
   fails(f.io.failViewCreate, stage(1, D3DDDITSS_SRGBTEXTURE, 1));
   // Refused for its vertices after the state was handed over.
   const D3DDDIARG_SETSTREAMSOURCE beyondEnd{0, streams[0], sizeof(vertices[0]) - 16, 16};
   CHECK(t.pfnSetVertexShaderConst(device, &vf, number) == S_OK && t.pfnSetStreamSource(device, &beyondEnd) == S_OK);
   CHECK(draw() == E_INVALIDARG && stream(streams[0]) == S_OK && draw() == S_OK && complete());
#undef SLOT

   CHECK(t.pfnSetDepthStencil(device, &noDepth) == S_OK);
   unregister_surface(&f.legacy, &depth);
   reinterpret_cast<View *>(depth.view)->~View();
   std::printf("draws after %u single changes equal complete draws\n", steps);
}

// Another shader, of the application or generated from stage state, finds in
// place what earlier ones read as well. Switches in any order, with all kinds
// of changes and failures in between: every draw has to have what the API
// bound, whichever draw brought it.
void native_shader_switches(UINT seed)
{
   NativeFixture f;
   auto &t = f.table;
   const HANDLE device = &f.legacy;
   auto &caps = f.adapter.vk.caps;
   caps.bresenhamLines = caps.geometryShader = caps.depthClamp = caps.instanceDivisor = true;
   static UINT drawnInstances;
   drawnInstances = 0;
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE, UINT, UINT) APIENTRY { ++nativeIo->draws; };
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE, UINT, UINT, INT) APIENTRY { ++nativeIo->draws; drawnInstances = 0; };
   f.legacy.graphics.pfnDrawIndexedInstanced = [](D3D10DDI_HDEVICE, UINT, UINT count, UINT, INT, UINT) APIENTRY {
      ++nativeIo->draws;
      drawnInstances = count;
   };
   std::mt19937 random(seed);
   const auto pick = [&](UINT n) { return UINT(random() % n); };

   constexpr UINT unread = 3, any = dynamic_texture_dimension, vertexPrograms = 7, programs = vertexPrograms + 8;
   constexpr UINT undeclared = vertexPrograms - 1; // Can be created and bound, but no draw takes it.
   constexpr UINT projecting = programs - 2;       // From here on they divide by the last coordinate, if told to.
   struct Program {
      std::vector<UINT> code;
      UINT dimension[2]; // Of the textures which it reads from its first two samplers.
      HANDLE handle;
   } program[programs]{
      {{0xfffe0300,
         0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000, // dcl_position v0; dcl_position o0
         0x0200001f, 0x80000005, 0xe00f0001,                                     // dcl_texcoord o1
         0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0xa0e40000, 0xffff}, {unread, unread}},
      // Writes the same, but reads registers of all banks, and more of them.
      {{0xfffe0300,
         0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
         0x0200001f, 0x80000005, 0xe00f0001,
         0x02000001, 0x800f0000, 0xa0e40009,                                     // mov r0, c9
         0x01000026, 0xf0e40001, 0x03000002, 0x800f0000, 0x80e40000, 0xa0e40001, 0x00000027, // rep i1; add r0, r0, c1; endrep
         0x01000028, 0xe0e40802, 0x03000002, 0x800f0000, 0x80e40000, 0xa0e40002, 0x0000002b, // if b2; add r0, r0, c2; endif
         0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff}, {unread, unread}},
      // Textures, and a color for the pixel shader.
      {{0xfffe0300,
         0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
         0x0200001f, 0x80000005, 0xe00f0001, 0x0200001f, 0x8000000a, 0xe00f0002, // dcl_texcoord o1; dcl_color o2
         0x0200001f, 0x90000000, 0xa00f0800,                                     // dcl_2d s0
         0x0300005f, 0x800f0000, 0xa0e40003, 0xa0e40800,                         // texldl r0, c3, s0
         0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000,
         0x02000001, 0xe00f0002, 0xa0e40000, 0xffff}, {0, unread}},
      {{0xfffe0300,
         0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
         0x0200001f, 0x80000005, 0xe00f0001,
         0x0200001f, 0x98000000, 0xa00f0800, 0x0200001f, 0x90000000, 0xa00f0801, // dcl_cube s0; dcl_2d s1
         0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40800, 0x0300005f, 0x800f0001, 0xa0e40000, 0xa0e40801,
         0x02000001, 0xe00f0000, 0x90e40000, 0x03000002, 0xe00f0001, 0x80e40000, 0x80e40001, 0xffff}, {1, 0}},
      {{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,                          // mov oPos, v0; mov oT0, c2
         0x02000001, 0xc00f0000, 0x90e40000, 0x02000001, 0xe00f0000, 0xa0e40002, 0xffff}, {unread, unread}},
      // Reads another stream and no register at all.
      {{0xfffe0300,
         0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000005, 0x900f0001, // dcl_position v0; dcl_texcoord v1
         0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
         0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x90e40001, 0xffff}, {unread, unread}},
      {{0xfffe0101, 1, 0xc00f0000, 0x90e40000, 0xffff}, {unread, unread}},       // mov oPos, v0 without any dcl

      {{0xffff0300,
         0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x90000000, 0xa00f0800, // dcl_texcoord v0; dcl_2d s0
         0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800, 0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}, {0, unread}},
      {{0xffff0300,                                                              // The same with another instruction.
         0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x90000000, 0xa00f0800,
         0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800, 0x03000002, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}, {0, unread}},
      {{0xffff0300,
         0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x98000000, 0xa00f0800, // dcl_cube s0
         0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800, 0x03000005, 0x800f0800, 0x80e40000, 0xa0e40006, 0xffff}, {1, unread}},
      {{0xffff0300,
         0x0200001f, 0x80000005, 0x900f0000,
         0x0200001f, 0x90000000, 0xa00f0800, 0x0200001f, 0x90000000, 0xa00f0801, // dcl_2d s0; dcl_2d s1
         0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800, 0x03000042, 0x800f0001, 0x90e40000, 0xa0e40801,
         0x03000005, 0x800f0000, 0x80e40000, 0x80e40001,
         0x01000026, 0xf0e40000, 0x03000002, 0x800f0000, 0x80e40000, 0xa0e40001, 0x00000027,
         0x01000028, 0xe0e40800, 0x03000002, 0x800f0000, 0x80e40000, 0xa0e40002, 0x0000002b,
         0x02000001, 0x800f0800, 0x80e40000, 0xffff}, {0, 0}},
      {{0xffff0300,
         0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0xa0000000, 0xa00f0801, // dcl_volume s1
         0x03000042, 0x800f0000, 0x90e40000, 0xa0e40801, 0x03000005, 0x800f0800, 0x80e40000, 0xa0e40002, 0xffff}, {unread, 2}},
      {{0xffff0300, 0x02000001, 0x800f0800, 0xa0e40003, 0xffff}, {unread, unread}}, // mov oC0, c3
      // These do not say what they read: tex t0 and one more.
      {{0xffff0101, 0x42, 0xb00f0000, 1, 0x800f0000, 0xb0e40000, 0xffff}, {any, unread}},
      {{0xffff0101, 0x42, 0xb00f0000, 0x42, 0xb00f0001, 5, 0x800f0000, 0xb0e40000, 0xb0e40001, 0xffff}, {any, any}},
   };
   const auto create = [&](UINT i) {
      if (i < vertexPrograms) {
         D3DDDIARG_CREATEVERTEXSHADERFUNC args{UINT(program[i].code.size() * 4)};
         CHECK(t.pfnCreateVertexShaderFunc(device, &args, program[i].code.data()) == S_OK);
         program[i].handle = args.ShaderHandle;
      } else {
         D3DDDIARG_CREATEPIXELSHADER args{UINT(program[i].code.size() * 4)};
         CHECK(t.pfnCreatePixelShader(device, &args, program[i].code.data()) == S_OK);
         program[i].handle = args.ShaderHandle;
      }
   };
   for (UINT i = 0; i < programs; ++i) create(i);

   constexpr UINT vertexLayouts = 4, transformed = 2; // From here on the vertices are, so their shader is generated.
   const std::vector<D3DDDIVERTEXELEMENT> elements[vertexLayouts]{
      {{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0}},
      {{0, 4, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
       {1, 4, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0}},
      {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITIONT, 0}},
      {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITIONT, 0},
       {1, 0, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
       {1, 4, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
       {1, 12, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 1}}};
   HANDLE layouts[vertexLayouts];
   const auto create_layout = [&](UINT i) {
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
      decl.NumVertexElements = UINT(elements[i].size());
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, elements[i].data()) == S_OK);
      layouts[i] = decl.ShaderHandle;
   };
   for (UINT i = 0; i < vertexLayouts; ++i) create_layout(i);
   const float vertices[16]{-1, -1, .5f, 1, 1, -1, .5f, 1, 0, 1, .5f, 1};
   Surface *buffers[3];
   for (auto *&buffer : buffers) buffer = native_buffer(f, vertices, sizeof(vertices));
   const UINT16 numbers[4]{0, 1, 2, 0};
   Surface *indices = native_buffer(f, numbers, sizeof(numbers), false, 2);
   const D3DDDIARG_SETINDICES bindIndices{indices, 2};
   CHECK(t.pfnSetIndices(device, &bindIndices) == S_OK);
   Surface *textures[6]{}; // Two flat ones, two cubes, a volume and none.
   for (UINT i = 0; i < 5; ++i) {
      const UINT dimension = i / 2;
      D3DDDI_SURFACEINFO surfaces[6]{};
      D3DDDIARG_CREATERESOURCE2 args{};
      args.Format = D3DDDIFMT_A8R8G8B8;
      args.Pool = D3DDDIPOOL_VIDEOMEMORY;
      args.MipLevels = args.Flags.Texture = 1;
      args.SurfCount = dimension == 1 ? 6 : 1;
      args.Flags.CubeMap = dimension == 1;
      args.Flags.Volume = dimension == 2;
      args.pSurfList = surfaces;
      for (auto &surface : surfaces) surface = {2, 2, dimension == 2 ? 2u : 1u};
      CHECK(t.pfnCreateResource2(device, &args) == S_OK);
      textures[i] = static_cast<Surface *>(args.hResource);
      textures[i]->lockable = true;
   }

   // What the API bound; stage 0 is the vertex shader.
   constexpr UINT none = programs;
   UINT bound[2]{none, none}, layout = 0;
   struct { Surface *texture; bool srgb, linear, clamp; } sampled[2][2]{};
   Surface *stream[2]{};
   ShaderConstants registers;
   const auto bind = [&](UINT stage, UINT i) {
      bound[stage] = i;
      const HANDLE handle = i == none ? nullptr : program[i].handle;
      CHECK((stage ? t.pfnSetPixelShader : t.pfnSetVertexShaderFunc)(device, handle) == S_OK);
   };
   const auto sampler = [](UINT stage, UINT i) { return stage ? i : D3DVERTEXTEXTURESAMPLER0 + i; };
   const auto bind_texture = [&](UINT stage, UINT i, Surface *texture) {
      sampled[stage][i].texture = texture;
      CHECK(t.pfnSetTexture(device, sampler(stage, i), texture) == S_OK);
   };
   const auto filter = [&](UINT stage, UINT i, UINT what) {
      auto &s = sampled[stage][i];
      bool &flag = what == 0 ? s.srgb : what == 1 ? s.linear : s.clamp;
      flag = !flag;
      const D3DDDIARG_TEXTURESTAGESTATE args{sampler(stage, i),
         what == 0 ? D3DDDITSS_SRGBTEXTURE : what == 1 ? D3DDDITSS_MAGFILTER : D3DDDITSS_ADDRESSU,
         what == 0 ? UINT(flag) : what == 1 ? UINT(flag ? D3DTEXF_LINEAR : D3DTEXF_POINT) :
         UINT(flag ? D3DTADDRESS_CLAMP : D3DTADDRESS_WRAP)};
      CHECK(t.pfnSetTextureStageState(device, &args) == S_OK);
   };
   const auto constants = [&](UINT stage, UINT bank, UINT first, UINT count, const void *data) {
      CHECK(registers.update(ShaderStage(stage), ShaderBuffer(bank), first, count, data) != ConstantUpdate::Invalid);
      const D3DDDIARG_SETVERTEXSHADERCONST vf{first, count};
      const D3DDDIARG_SETVERTEXSHADERCONSTI vi{first, count};
      const D3DDDIARG_SETVERTEXSHADERCONSTB vb{first, count};
      const D3DDDIARG_SETPIXELSHADERCONST pf{first, count};
      const D3DDDIARG_SETPIXELSHADERCONSTI pi{first, count};
      const D3DDDIARG_SETPIXELSHADERCONSTB pb{first, count};
      const auto *f4 = static_cast<const FLOAT *>(data);
      const auto *i4 = static_cast<const INT *>(data);
      const auto *b1 = static_cast<const BOOL *>(data);
      CHECK((stage ? bank == 0 ? t.pfnSetPixelShaderConst(device, &pf, f4) : bank == 1 ? t.pfnSetPixelShaderConstI(device, &pi, i4) :
                     t.pfnSetPixelShaderConstB(device, &pb, b1) :
                     bank == 0 ? t.pfnSetVertexShaderConst(device, &vf, f4) : bank == 1 ? t.pfnSetVertexShaderConstI(device, &vi, i4) :
                     t.pfnSetVertexShaderConstB(device, &vb, b1)) == S_OK);
   };
   const auto bind_layout = [&](UINT i) {
      layout = i;
      CHECK(t.pfnSetVertexShaderDecl(device, layouts[i]) == S_OK);
   };
   const auto bind_stream = [&](UINT i, Surface *buffer) {
      stream[i] = buffer;
      const D3DDDIARG_SETSTREAMSOURCE args{i, buffer, 0, 16};
      CHECK(t.pfnSetStreamSource(device, &args) == S_OK);
   };
   const auto state = [&](D3DRENDERSTATETYPE id, UINT value) {
      const D3DDDIARG_RENDERSTATE args{D3DDDIRENDERSTATETYPE(id), value};
      CHECK(t.pfnSetRenderState(device, &args) == S_OK);
   };
   bool indexed = false; // Whether draws are.
   const auto draw = [&](D3DPRIMITIVETYPE type = D3DPT_TRIANGLELIST) {
      if (indexed) {
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE args{type, 0, 0, 3, 0, 1};
         return t.pfnDrawIndexedPrimitive(device, &args);
      }
      const D3DDDIARG_DRAWPRIMITIVE args{type, 0, 1};
      return t.pfnDrawPrimitive(device, &args, nullptr);
   };
   // How often, and after how many instances the second stream goes on.
   UINT instances = 0, divisor = 0;
   const auto frequency = [&](UINT i, UINT value) {
      const D3DDDIARG_SETSTREAMSOURCEFREQ args{i, value};
      CHECK(t.pfnSetStreamSourceFreq(device, &args) == S_OK);
   };
   const auto repeat = [&](UINT count) {
      instances = count;
      frequency(0, count ? D3DSTREAMSOURCE_INDEXEDDATA | count : 1);
   };
   const auto divide = [&](UINT by) {
      divisor = by;
      frequency(1, by ? D3DSTREAMSOURCE_INSTANCEDATA | by : 1);
   };

   // What generated shaders come from, beginning with the defaults of Direct3D.
   FixedPixelKey combiners;
   combiners.stages[0].color[0] = D3DTOP_MODULATE;
   combiners.stages[0].alpha[0] = D3DTOP_SELECTARG1;
   UINT coordinates[fixed_texture_stages]{0, 1, 2, 3, 4, 5, 6, 7}, transforms[fixed_texture_stages]{};
   float pixelFloats[fixed_luminance_register + fixed_texture_stages][4]{{1, 1, 1, 1}}, vertexFloats[2][4];
   const auto combiner = [&](UINT i, D3DDDITEXTURESTAGESTATETYPE id, UINT value) {
      auto &s = combiners.stages[i];
      switch (id) {
      case D3DDDITSS_COLOROP: s.color[0] = value; break;
      case D3DDDITSS_COLORARG1: s.color[1] = value; break;
      case D3DDDITSS_COLORARG2: s.color[2] = value; break;
      case D3DDDITSS_COLORARG0: s.color[3] = value; break;
      case D3DDDITSS_ALPHAOP: s.alpha[0] = value; break;
      case D3DDDITSS_ALPHAARG1: s.alpha[1] = value; break;
      case D3DDDITSS_ALPHAARG2: s.alpha[2] = value; break;
      case D3DDDITSS_ALPHAARG0: s.alpha[3] = value; break;
      case D3DDDITSS_RESULTARG: s.result = value; break;
      case D3DDDITSS_TEXCOORDINDEX: coordinates[i] = value & 0xffff; break; // Texture coordinates are generated elsewhere.
      case D3DDDITSS_TEXTURETRANSFORMFLAGS: transforms[i] = value; break;
      case D3DDDITSS_BUMPENVMAT00: case D3DDDITSS_BUMPENVMAT01: case D3DDDITSS_BUMPENVMAT10: case D3DDDITSS_BUMPENVMAT11:
         std::memcpy(&pixelFloats[fixed_bump_register + i][id - D3DDDITSS_BUMPENVMAT00], &value, sizeof(value)); break;
      case D3DDDITSS_BUMPENVLSCALE: case D3DDDITSS_BUMPENVLOFFSET:
         std::memcpy(&pixelFloats[fixed_luminance_register + i][id - D3DDDITSS_BUMPENVLSCALE], &value, sizeof(value)); break;
      default: CHECK(!"known to this model");
      }
      const D3DDDIARG_TEXTURESTAGESTATE args{i, id, value};
      CHECK(t.pfnSetTextureStageState(device, &args) == S_OK);
   };
   const auto factor = [&](UINT value) {
      for (UINT i = 0; i < 4; ++i) pixelFloats[fixed_factor_register][i] = float(value >> (i == 3 ? 24 : 16 - 8 * i) & 255) / 255;
      state(D3DRS_TEXTUREFACTOR, value);
   };
   const auto stage_constant = [&](UINT stage, UINT value) {
      for (UINT i = 0; i < 4; ++i) pixelFloats[fixed_stage_register + stage][i] = float(value >> (i == 3 ? 24 : 16 - 8 * i) & 255) / 255;
      const D3DDDIARG_TEXTURESTAGESTATE args{stage, D3DDDITSS_CONSTANT, value};
      CHECK(t.pfnSetTextureStageState(device, &args) == S_OK);
   };
   const auto specular = [&](bool enable) {
      combiners.specular = enable;
      state(D3DRS_SPECULARENABLE, enable);
   };
   D3DDDIARG_VIEWPORTINFO viewport{0, 0, 32, 32};
   D3DDDIARG_ZRANGE range{0, 1};
   const auto view = [&] { // Numbers without any rounding.
      const float floats[2][4]{{2.f / viewport.Width, -2.f / viewport.Height, 1 / (range.MaxZ - range.MinZ), 0},
         {-1 - 2.f * viewport.X / viewport.Width, 1 + 2.f * viewport.Y / viewport.Height, -range.MinZ / (range.MaxZ - range.MinZ), 0}};
      std::memcpy(vertexFloats, floats, sizeof(floats));
      const uint32_t before = f.legacy.stale;
      CHECK(t.pfnSetViewport(device, &viewport) == S_OK && t.pfnSetZRange(device, &range) == S_OK);
      CHECK(!((f.legacy.stale ^ before) & ~(STALE_VIEWPORT | STALE_RASTERIZER | STALE_VERTEX_CONSTANTS)));
   };
   view();
   const auto generated = [&](UINT stage) { return stage ? bound[1] == none : layout >= transformed; };
   const auto generated_code = [&](UINT stage) {
      if (stage) {
         FixedPixelKey key = combiners;
         for (UINT i = 0; i < fixed_texture_stages; ++i) {
            const auto *texture = i < 2 ? sampled[1][i].texture : nullptr;
            key.stages[i].dimension = texture ? texture->textureDimension() + 2 : 0;
            // The application's vertex shader has put the divisor last.
            key.stages[i].projected = !(transforms[i] & D3DTTFF_PROJECTED) ? 0 :
               layout < transformed || !(transforms[i] & 7) ? 4 : transforms[i] & 7;
         }
         return fixed_pixel_code(key);
      }
      FixedTransformedKey key;
      for (const auto &element : elements[layout]) {
         if (element.Usage == D3DDECLUSAGE_COLOR) key.colors |= 1u << element.UsageIndex;
         if (element.Usage == D3DDECLUSAGE_TEXCOORD) key.coordinates |= 1u << element.UsageIndex;
      }
      for (UINT i = 0; i < fixed_texture_stages; ++i) {
         key.coordinateIndex[i] = coordinates[i];
         if (bound[1] != none && bound[1] >= projecting && transforms[i] & D3DTTFF_PROJECTED)
            key.projected[i] = transforms[i] & 7 ? transforms[i] & 7 : 4;
      }
      return fixed_transformed_vertex_code(key);
   };

   // Whether the shader takes the textures which are bound.
   const auto fits = [&](UINT stage, UINT i) {
      for (UINT s = 0; s < 2 && i != none; ++s) {
         const UINT dimension = program[i].dimension[s];
         const auto *texture = sampled[stage][s].texture;
         if (dimension < unread && texture && texture->textureDimension() != dimension) return false;
      }
      return true;
   };
   const auto expected = [&] {
      const bool own = layout < transformed;
      if ((instances && (!indexed || !own)) || (own && (bound[0] == none || bound[0] == undeclared))) return D3DERR_NOTAVAILABLE;
      // Data of instances goes to shaders which read that stream only if there are any.
      const bool feeds = divisor && (own ? layout == 1 && bound[0] == undeclared - 1 : layout > transformed);
      return (!own || fits(0, bound[0])) && fits(1, bound[1]) && (instances || !feeds) ? S_OK : D3DERR_INVALIDCALL;
   };
   // Pixel shaders as they were created, and which of them were drawn like that.
   std::map<std::vector<uint32_t>, std::shared_ptr<const ShaderSource>> originals;
   UINT unlinked = 0, linked = 0;
   const auto verify = [&] {
      auto &d = f.device;
      const auto *vertex = d.stage[STAGE_VS].shader;
      CHECK(vertex && !d.stage[STAGE_GS].shader);
      for (UINT stage = 0; stage < 2; ++stage) {
         const bool fixed = generated(stage);
         const auto &s = d.stage[stage ? STAGE_PS : STAGE_VS];
         CHECK(s.shader && s.shader->legacy->code() == (fixed ? generated_code(stage) : program[bound[stage]].code));
         if (stage) {
            // As it was created, or as it follows a vertex shader which does
            // not write just what it reads.
            const auto &code = s.shader->legacy->code();
            auto &original = originals[code];
            ShaderError error;
            if (!original) original = ShaderSource::snapshot(code.data(), code.size() * 4, ShaderStage::Pixel, error);
            const auto outputs = vertex->legacy->reflection();
            const bool created = pixel_takes_over(*original->reflection(), *outputs);
            const auto wanted = created ? original : ShaderSource::link_pixel(original, outputs->outputs);
            CHECK(s.shader->legacy->identity() == wanted->identity());
            ++(created ? unlinked : linked);
         }
         const auto reflection = s.shader->legacy->reflection();
         for (uint32_t banks = s.shader->cbMask & 7; banks; banks &= banks - 1) {
            const UINT bank = __builtin_ctz(banks), used = reflection->usedBytes[bank];
            const bool own = fixed && !bank; // Not the registers, which the application may set all the same.
            const void *values = !own ? registers.data(ShaderStage(stage), ShaderBuffer(bank)) : stage ? pixelFloats : vertexFloats;
            CHECK(s.cb[bank] && used && (!own || used <= (stage ? sizeof(pixelFloats) : sizeof(vertexFloats))));
            CHECK(!std::memcmp(f.io.memory.at(s.cb[bank]).data(), values, used));
         }
         for (UINT i = 0; i < 2; ++i) {
            const auto &sampling = sampled[stage][i];
            const auto *texture = sampling.texture;
            const UINT dimension = shader_texture_dimension(i, s.shader->srvMask);
            CHECK(!fixed ? dimension == program[bound[stage]].dimension[i] :
                  dimension == unread || (texture && texture->textureDimension() == dimension));
            if (dimension == unread) continue;
            for (UINT kind = 0; kind < 3; ++kind) {
               if (dimension != any && dimension != kind) continue;
               const auto *view = !texture || texture->textureDimension() != kind ? nullptr :
                  reinterpret_cast<const View *>(sampling.srgb ? texture->srgbView : texture->view);
               CHECK(s.srv[shader_texture_slot(i, kind)] == view);
            }
            const auto &description = f.io.samplerDescriptions.at(s.sampler[i]);
            CHECK(bool(UINT(description.Filter) & 4) == sampling.linear);
            CHECK(description.AddressU == (sampling.clamp ? D3D10_DDI_TEXTURE_ADDRESS_CLAMP : D3D10_DDI_TEXTURE_ADDRESS_WRAP));
            if (dimension == any) CHECK(s.shader->cbMask >> UINT(ShaderBuffer::Sampler) & 1);
            if (!(s.shader->cbMask >> UINT(ShaderBuffer::Sampler) & 1)) continue;
            UINT words[4];
            std::memcpy(words, f.io.memory.at(s.cb[UINT(ShaderBuffer::Sampler)]).data() + i * 28, sizeof(words));
            CHECK(words[0] == (texture ? shader_sampler_type(texture->textureDimension()) : 0) && words[3] == !texture);
            CHECK(words[2] == (stage && transforms[i] & D3DTTFF_PROJECTED));
         }
      }
      CHECK(!indexed || (d.indexBuffer == R(indices->resource()) && drawnInstances == instances));
      CHECK(d.inputLayout && d.inputLayout->registerMask == vertex->inputRegisters);
      for (UINT i = 0; i < d.inputLayout->count; ++i) {
         const auto &element = d.inputLayout->elements[i];
         // Positions, then what the programs above declare or, in generated
         // ones, two colors and the coordinates.
         const UINT input = element.InputRegister, colors = layout < transformed ? 0 : 2;
         const UINT usage = !input ? layout < transformed ? D3DDECLUSAGE_POSITION : D3DDECLUSAGE_POSITIONT :
            input <= colors ? D3DDECLUSAGE_COLOR : D3DDECLUSAGE_TEXCOORD;
         const UINT index = !input ? 0 : input <= colors ? input - 1 : input - 1 - colors;
         const auto wanted = std::find_if(elements[layout].begin(), elements[layout].end(),
                                          [&](const auto &e) { return UINT(e.Usage) == usage && e.UsageIndex == index; });
         if (wanted == elements[layout].end()) continue; // The declaration does not have it.
         const auto &vb = d.vb[element.InputSlot];
         CHECK(element.InputSlot == wanted->Stream && element.AlignedByteOffset == wanted->Offset);
         const UINT rate = element.InputSlot ? divisor : 0;
         CHECK(element.InputSlotClass == (rate ? D3D10_DDI_INPUT_PER_INSTANCE_DATA : D3D10_DDI_INPUT_PER_VERTEX_DATA));
         CHECK(element.InstanceDataStepRate == rate);
         CHECK(vb.buffer == R(stream[wanted->Stream]->resource()) && vb.stride == 16 && !vb.offset);
      }
   };
   // As in native_state_reuse(): a complete draw finds nothing to do.
   const auto complete = [&] {
      const auto reused = handed_over(f);
      const UINT maps = f.io.cbMapAttempts, samplers = f.io.samplerCreates, compiled = creates;
      f.changed();
      CHECK(draw() == S_OK && handed_over(f) == reused);
      CHECK(f.io.cbMapAttempts == maps && f.io.samplerCreates == samplers && creates == compiled);
   };

   for (UINT i = 0; i < 2; ++i) bind_stream(i, buffers[i]);
   bind_layout(0);
   bind(0, 0);
   bind(1, vertexPrograms);
   bind_texture(1, 0, textures[0]);
   CHECK(draw() == S_OK);
   verify();
   complete();

   // One after another without any other change, and only what each needs.
   using SetTextures = Counted<&D3D10DDI_DEVICEFUNCS::pfnPsSetShaderResources>;
   using SetSamplers = Counted<&D3D10DDI_DEVICEFUNCS::pfnPsSetSamplers>;
   using SetVertexTextures = Counted<&D3D10DDI_DEVICEFUNCS::pfnVsSetShaderResources>;
   using SetVertexConstants = Counted<&D3D10DDI_DEVICEFUNCS::pfnVsSetConstantBuffers>;
   using SetPixelConstants = Counted<&D3D10DDI_DEVICEFUNCS::pfnPsSetConstantBuffers>;
   using SetVertexShader = Counted<&D3D10DDI_DEVICEFUNCS::pfnVsSetShader>;
   using SetPixelShader = Counted<&D3D10DDI_DEVICEFUNCS::pfnPsSetShader>;
   using SetLayout = Counted<&D3D10DDI_DEVICEFUNCS::pfnIaSetInputLayout>;
   using SetBlend = Counted<&D3D10DDI_DEVICEFUNCS::pfnSetBlendState>;
   SetTextures::install(f.legacy.graphics);
   SetSamplers::install(f.legacy.graphics);
   SetVertexTextures::install(f.legacy.graphics);
   SetVertexConstants::install(f.legacy.graphics);
   SetPixelConstants::install(f.legacy.graphics);
   SetVertexShader::install(f.legacy.graphics);
   SetPixelShader::install(f.legacy.graphics);
   SetLayout::install(f.legacy.graphics);
   SetBlend::install(f.legacy.graphics);
   struct Work { UINT textures, vertexTextures, constants, uploads, layouts = 0; };
   const auto costs = [&](Work work, UINT vertexShaders, UINT pixelShaders) {
      SetTextures::calls = SetSamplers::calls = SetVertexTextures::calls = SetVertexConstants::calls = SetPixelConstants::calls = 0;
      SetVertexShader::calls = SetPixelShader::calls = SetLayout::calls = SetBlend::calls = 0;
      const UINT maps = f.io.cbMapAttempts;
      CHECK(f.legacy.stale & STALE_SHADERS && !(f.legacy.stale & ~(STALE_PARTS | STALE_SHADERS)));
      CHECK(draw() == S_OK && !(f.legacy.stale & ~STALE_INDICES));
      verify();
      CHECK(SetTextures::calls == work.textures && SetSamplers::calls == work.textures);
      CHECK(SetVertexTextures::calls == work.vertexTextures);
      CHECK(SetVertexConstants::calls + SetPixelConstants::calls == work.constants && f.io.cbMapAttempts - maps == work.uploads);
      CHECK(SetVertexShader::calls == vertexShaders && SetPixelShader::calls == pixelShaders);
      CHECK(SetLayout::calls == work.layouts && !SetBlend::calls);
   };
   const UINT pixel = vertexPrograms;
   bind(1, pixel + 1);
   costs({}, 0, 1);
   bind(1, pixel);
   costs({}, 0, 1);
   bind(1, pixel + 3); // Reads one more texture and other banks.
   costs({1, 0, 2, 2 + 1}, 0, 1);
   for (UINT i = 0; i < 2; ++i) {
      bind(1, pixel);
      costs({}, 0, 1);
      bind(1, pixel + 3);
      costs({}, 0, 1);
      bind(1, pixel + 5); // No texture at all.
      costs({0, 0, 0, i ? 0u : 1u}, 0, 1);
      bind(1, pixel + 3);
      costs({}, 0, 1);
   }
   bind(1, pixel);
   bind_texture(1, 1, textures[1]); // Of another kind than none, so the sampler constants change, but only they.
   costs({0, 0, 0, 1}, 0, 1);
   bind(1, pixel + 3);
   costs({1, 0, 0, 0}, 0, 1);
   bind(1, pixel);
   bind_texture(1, 1, textures[0]); // Read by neither of the next two draws.
   costs({}, 0, 1);
   bind(1, pixel + 1);
   costs({}, 0, 1);
   bind(1, pixel + 3);
   costs({1, 0, 0, 0}, 0, 1);
   bind_texture(1, 0, textures[1]);
   bind(1, pixel + 1);
   costs({1, 0, 0, 0}, 0, 1);
   const FLOAT number[]{1, 2, 3, 4};
   constants(1, 0, 1, 1, number); // Unread as well, until the last one.
   bind(1, pixel);
   costs({}, 0, 1);
   bind(1, pixel + 3);
   costs({0, 0, 0, 1}, 0, 1);
   // Vertex shaders which write what it reads leave the pixel shader alone.
   bind(0, 1);
   costs({0, 0, 2, 2 + 1}, 1, 0);
   bind(0, 0);
   costs({}, 1, 0);
   bind(0, 1);
   costs({}, 1, 0);
   bind(0, 2); // Writes a color as well. The first one which reads the sampler constants.
   costs({0, 1, 1, 1}, 1, 0);
   bind(0, 1);
   costs({}, 1, 0);
   bind(0, 2);
   costs({}, 1, 0);
   // Had a flat texture before, but now there is a cube.
   bind_texture(1, 0, textures[2]);
   bind(1, pixel + 2);
   CHECK(draw() == S_OK);
   verify();
   bind(1, pixel);
   CHECK((f.legacy.stale & ~STALE_INDICES) == STALE_SHADERS && draw() == D3DERR_INVALIDCALL && f.legacy.stale == STALE_ALL);
   bind_texture(1, 0, textures[0]);
   CHECK(draw() == S_OK);
   verify();
   complete();
   // The common device refuses one.
   const auto set = SetPixelShader::function;
   SetPixelShader::function = [](D3D10DDI_HDEVICE, D3D10DDI_HSHADER) APIENTRY { nativeIo->owner->error = E_OUTOFMEMORY; };
   bind(1, pixel + 1);
   const UINT complete_ = f.io.draws;
   CHECK(draw() == E_OUTOFMEMORY && f.io.draws == complete_ && f.legacy.stale == STALE_ALL);
   SetPixelShader::function = set;
   CHECK(draw() == S_OK);
   verify();
   complete();
   // One which cannot be used, after a complete draw as well as after a refused one.
   bind(0, undeclared);
   CHECK((f.legacy.stale & ~STALE_INDICES) == STALE_SHADERS && draw() == D3DERR_NOTAVAILABLE && f.legacy.stale == STALE_ALL);
   CHECK(draw() == D3DERR_NOTAVAILABLE);
   bind(0, 2);
   CHECK(draw() == S_OK);
   verify();
   complete();
   // The kind which counts is the last one of all that were bound, whichever
   // the shaders since have read.
   for (UINT i = 0; i < 2; ++i) {
      bind_texture(1, 0, nullptr);
      bind(1, pixel + 2);
      CHECK(draw() == S_OK);
      verify();
      if (!i) bind(1, pixel + 5);
      bind_texture(1, 0, textures[0]);
      if (i) bind(1, pixel);
      CHECK(draw() == S_OK);
      verify();
      bind(1, pixel + 2);
      CHECK((f.legacy.stale & ~STALE_INDICES) == STALE_SHADERS && draw() == D3DERR_INVALIDCALL);
   }

   // Generated pixel shaders have constants of their own instead of registers.
   bind(0, 0);
   bind(1, pixel);
   CHECK(draw() == S_OK);
   verify();
   bind(1, none);
   costs({0, 0, 1, 1}, 0, 1); // The fog of older shaders.
   combiner(0, D3DDDITSS_COLOROP, D3DTOP_ADD);
   costs({}, 0, 1);
   combiner(0, D3DDDITSS_COLORARG2, D3DTA_TFACTOR);
   costs({0, 0, 1, 1}, 0, 1);
   for (UINT i = 0; i < 2; ++i) {
      bind(1, pixel);
      costs({0, 0, 1, 0}, 0, 1);
      bind(1, none);
      costs({0, 0, 1, 0}, 0, 1);
      combiner(0, D3DDDITSS_COLOROP, D3DTOP_MODULATE);
      costs({}, 0, 1);
      combiner(0, D3DDDITSS_COLOROP, D3DTOP_ADD);
      costs({}, 0, 1);
   }
   factor(0x40302010);
   combiner(0, D3DDDITSS_COLORARG2, D3DTA_TFACTOR | 32);
   costs({0, 0, 0, 1}, 0, 1);
   combiner(1, D3DDDITSS_COLOROP, D3DTOP_SELECTARG1); // The first one which reads the second texture.
   costs({1, 0, 0, 0}, 0, 1);
   // Another shader and sampler constants for another kind of texture, and no
   // stage from one on whose color starts from none.
   bind_texture(1, 1, textures[2]);
   costs({1, 0, 0, 1}, 0, 1);
   bind_texture(1, 1, nullptr);
   costs({0, 0, 0, 1}, 0, 1);
   bind_texture(1, 0, nullptr);
   costs({}, 0, 1);
   bind_texture(1, 1, textures[0]);
   costs({}, 0, 0);
   bind_texture(1, 0, textures[1]);
   costs({2, 0, 0, 1}, 0, 1);
   // Other vertices for the same shader.
   for (UINT i = 0; i < 2; ++i) {
      bind_layout(1);
      costs({0, 0, 0, 0, 1}, 0, 0);
      bind_layout(0);
      costs({0, 0, 0, 0, 1}, 0, 0);
   }
   // Transformed ones, whose shader follows the layout and the stages.
   bind_layout(2);
   CHECK(f.legacy.stale == STALE_ALL && draw() == S_OK);
   verify();
   for (UINT i = 0; i < 2; ++i) {
      bind_layout(3);
      costs({0, 0, 0, 0, 1}, 1, 0);
      combiner(0, D3DDDITSS_TEXCOORDINDEX, 1);
      costs({0, 0, 0, 0, 1}, 1, 0);
      combiner(0, D3DDDITSS_TEXCOORDINDEX, 0);
      costs({0, 0, 0, 0, 1}, 1, 0);
      bind_layout(2);
      costs({0, 0, 0, 0, 1}, 1, 0);
   }
   complete();

   constexpr UINT operations = 1500;
   UINT switches = 0, draws = 0, refused = 0, failures = 0, own = 0, repeated = 0;
   const D3DDDITEXTURESTAGESTATETYPE arguments[]{D3DDDITSS_COLORARG1, D3DDDITSS_COLORARG2, D3DDDITSS_COLORARG0,
      D3DDDITSS_ALPHAARG1, D3DDDITSS_ALPHAARG2};
   const UINT combinations[]{D3DTOP_DISABLE, D3DTOP_SELECTARG1, D3DTOP_MODULATE, D3DTOP_ADD, D3DTOP_BUMPENVMAP, D3DTOP_LERP};
   const UINT operands[]{D3DTA_TEXTURE, D3DTA_CURRENT, D3DTA_TFACTOR, 6 /* D3DTA_CONSTANT */, D3DTA_SPECULAR, D3DTA_TEXTURE | 16};
   const UINT projections[]{0, 2, D3DTTFF_PROJECTED, D3DTTFF_PROJECTED | 2, D3DTTFF_PROJECTED | 3, D3DTTFF_PROJECTED | 4};
   for (UINT operation = 0; operation < operations; ++operation) {
      for (UINT changes = pick(4); changes; --changes) {
         const UINT stage = pick(2), i = pick(2);
         switch (pick(26)) {
         default: {
            UINT next;
            do next = stage ? vertexPrograms + pick(programs - vertexPrograms) : pick(vertexPrograms);
            while ((!fits(stage, next) || next == undeclared) && pick(12));
            bind(stage, stage && !pick(3) ? none : next);
            break;
         }
         case 0: if (stage || !pick(8)) bind(stage, none); break;
         case 1: case 2: bind_texture(stage, i, textures[pick(2)]); break;
         case 3: if (!pick(5) || (stage && bound[1] == none)) bind_texture(stage, i, textures[pick(6)]); break;
         case 14: case 15: case 16: {
            const UINT where = pick(5) / 2;
            switch (pick(8)) {
            default: combiner(where, D3DDDITSS_COLOROP, combinations[pick(6)]); break;
            case 3: combiner(where, D3DDDITSS_ALPHAOP, combinations[pick(4)]); break;
            case 4: combiner(where, arguments[pick(5)], operands[pick(6)]); break;
            case 5: combiner(where, D3DDDITSS_TEXCOORDINDEX, pick(2) | pick(2) << 16); break;
            case 6: combiner(where, D3DDDITSS_TEXTURETRANSFORMFLAGS, projections[pick(6)]); break;
            case 7: combiner(where, D3DDDITSS_RESULTARG, pick(3) ? D3DTA_CURRENT : D3DTA_TEMP); break;
            }
            break;
         }
         case 18: if (pick(2)) repeat(pick(3) ? 0 : 1 + pick(3)); else divide(pick(4) ? 0 : 1 + pick(2)); break;
         case 19: {
            const RECT cut{LONG(4 * pick(3)), 2, LONG(20 + 4 * pick(3)), 20};
            const D3DDDIARG_SETCLIPPLANE plane{pick(3), {1, 0, 0, float(pick(3))}};
            Surface *texture = textures[pick(2)];
            D3DDDIARG_LOCK lock{texture};
            const D3DDDIARG_UNLOCK unlock{texture};
            lock.Flags.WriteOnly = 1;
            switch (pick(4)) {
            case 0: CHECK(t.pfnSetScissorRect(device, &cut) == S_OK); break;
            case 1: state(D3DRS_SCISSORTESTENABLE, pick(2)); break;
            case 2: CHECK(t.pfnSetClipPlane(device, &plane) == S_OK); break;
            case 3: CHECK(t.pfnLock(device, &lock) == S_OK && t.pfnUnlock(device, &unlock) == S_OK); break;
            }
            break;
         }
         case 17: {
            const float number = float(pick(3));
            UINT bits;
            std::memcpy(&bits, &number, sizeof(bits));
            switch (pick(6)) {
            case 0: factor(pick(3) * 0x10203040u); break;
            case 1: stage_constant(pick(3), pick(3) * 0x01020304u); break;
            case 2: specular(pick(2)); break;
            case 3: combiner(pick(3), D3DDDITEXTURESTAGESTATETYPE(D3DDDITSS_BUMPENVMAT00 + pick(4)), bits); break;
            case 4: combiner(pick(3), D3DDDITEXTURESTAGESTATETYPE(D3DDDITSS_BUMPENVLSCALE + pick(2)), bits); break;
            default:
               if (pick(2)) break;
               viewport = {4 * pick(3), 4 * pick(3), 16u << pick(2), 16u << pick(2)};
               range = {pick(2) * .25f, .75f};
               if (range.MinZ == 0) range.MaxZ = pick(2) ? 1 : .5f;
               view();
               break;
            }
            break;
         }
         case 4: case 5: filter(stage, i, pick(3)); break;
         case 6: case 7: case 8: {
            const UINT bank = pick(5) < 3 ? 0 : 1 + pick(2);
            const UINT first = pick(bank ? 4 : 12), count = 1 + pick(4);
            UINT data[16];
            for (UINT &value : data) value = pick(3);
            constants(stage, bank, first, count, data);
            break;
         }
         case 9: state(D3DRS_ALPHABLENDENABLE, pick(2)); break;
         case 10:
            switch (pick(5)) {
            case 0: state(D3DRS_FOGENABLE, pick(2)); break;
            case 1: state(D3DRS_ALPHAREF, pick(200)); break;
            case 2: state(D3DRS_ALPHATESTENABLE, pick(2)); break;
            case 3: state(D3DRS_CLIPPLANEENABLE, pick(3)); break;
            default: factor(pick(100)); break;
            }
            break;
         case 11: if (pick(2)) bind_layout(pick(4) ? pick(2) : transformed + pick(2)); else bind_stream(i, buffers[pick(3)]); break;
         case 12: { // The next object may get the same address.
            if (pick(3)) break;
            const UINT old = pick(programs), stage_ = old >= vertexPrograms;
            const auto remove = stage_ ? t.pfnDeletePixelShader : t.pfnDeleteVertexShaderFunc;
            CHECK(remove(device, program[old].handle) == S_OK);
            CHECK((stage_ ? t.pfnSetPixelShader : t.pfnSetVertexShaderFunc)(device, program[old].handle) == E_INVALIDARG);
            CHECK(remove(device, program[old].handle) == E_INVALIDARG);
            create(old);
            if (bound[stage_] == old) bind(stage_, old);
            break;
         }
         case 13: {
            if (pick(3)) break;
            const UINT old = pick(vertexLayouts);
            CHECK(t.pfnDeleteVertexShaderDecl(device, layouts[old]) == S_OK);
            CHECK(t.pfnSetVertexShaderDecl(device, layouts[old]) == E_INVALIDARG);
            CHECK(t.pfnDeleteVertexShaderDecl(device, layouts[old]) == E_INVALIDARG);
            create_layout(old);
            if (layout == old) bind_layout(old);
            break;
         }
         }
      }
      indexed = pick(4) ? instances != 0 : pick(2);
      const HRESULT result = expected();
      const bool ignored = instances && !indexed; // Refused before anything is touched.
      if (!pick(20)) CHECK(draw(D3DPT_LINELIST) == result && (ignored || f.legacy.stale == STALE_ALL)); // With shaders of its own.
      bool *const faults[]{&f.io.failConstantMap, &f.io.failSamplerCreate, &f.io.failViewCreate};
      bool *const fault = pick(5) ? nullptr : faults[pick(3)];
      if (fault) *fault = true;
      const bool compiles = !fault && !pick(40);
      if (compiles) backendResult = VK_ERROR_OUT_OF_HOST_MEMORY;
      switches += f.legacy.stale & STALE_SHADERS && !(f.legacy.stale & ~(STALE_PARTS | STALE_SHADERS));
      const UINT before = f.io.draws;
      HRESULT hr = draw();
      const bool failed = (fault && !*fault) || (compiles && hr == E_OUTOFMEMORY);
      if (fault) *fault = false;
      backendResult = VK_SUCCESS;
      if (failed) {
         ++failures;
         CHECK(hr == E_OUTOFMEMORY && f.io.draws == before && f.legacy.stale == STALE_ALL);
         if (pick(2)) continue; // More changes before the next one.
         hr = draw();
      }
      CHECK(hr == result && f.io.draws == before + (hr == S_OK));
      if (hr != S_OK) {
         ++refused;
         CHECK(ignored || f.legacy.stale == STALE_ALL);
         continue;
      }
      ++draws;
      own += generated(0) || generated(1);
      repeated += instances != 0;
      CHECK(!(f.legacy.stale & ~(instances ? STALE_BUFFERS : STALE_INDICES))); // Each draw of instances binds its streams.
      verify();
      if (!pick(3)) complete();
   }
   std::printf("%u draws, %u with generated shaders, %u of instances, after %u switches of shaders have what the API bound, "
               "%u refused, %u failed; %u times with the pixel shader as created, %u linked\n", draws, own, repeated, switches,
               refused, failures, unlinked, linked);
   CHECK(unlinked > operations / 4 && linked > operations / 20);
   CHECK(switches > operations / 6 && draws > operations / 2 && refused > operations / 60 && failures > 1);
   CHECK(own > operations / 4 && repeated > operations / 100);
   CHECK(own > operations / 5);
}

void native_texture_controls()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000, 0x02000001, 0xe00f0000, 0xa0e40000, 0xffff};
   const UINT ps[]{0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0x90000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK);
   CHECK(t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto source = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, source.data()) == S_OK);
   const FLOAT uv[]{0.25f, 0.75f, 0, 1}, tint[]{0.5f, 0.25f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, uv) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.samplerCreates == 1 && !f.device.stage[STAGE_PS].srv[0] && f.device.stage[STAGE_PS].sampler[0]);
   auto *parameters = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Sampler)];
   auto *color = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(parameters && color);
   const auto samplerWord = [&](UINT i) {
      const auto &bytes = f.io.memory.at(parameters);
      CHECK(size_t(i + 1) * 4 <= bytes.size());
      UINT value;
      std::memcpy(&value, bytes.data() + i * 4, 4);
      return value;
   };
   CHECK(samplerWord(0) == 0 && samplerWord(1) == 0 && samplerWord(2) == 0 && samplerWord(3) == 1);
   CHECK(samplerWord(4) == 0 && samplerWord(5) == 1 && samplerWord(6) == 0x3f800000);
   CHECK(!std::memcmp(f.io.memory.at(color).data(), tint, sizeof(tint)));
   const UINT compiled = creates;

   // Registered CPU transport; creation is fake, destruction is the real DDI.
   auto &texture = native_texture(f);
   auto &level = texture.texture[0];
   auto *view = reinterpret_cast<View *>(texture.view);
   CHECK(t.pfnSetTexture(device, 0, (HANDLE)(uintptr_t)0xdead) == D3DERR_INVALIDCALL);
   texture.system = true;
   CHECK(t.pfnSetTexture(device, 0, &texture) == D3DERR_INVALIDCALL);
   texture.system = false;
   CHECK(t.pfnSetTexture(device, 1, &texture) == S_OK && t.pfnSetTexture(device, 1, nullptr) == S_OK);
   CHECK(t.pfnSetTexture(device, 0, &texture) == S_OK);
   texture.needsTextureUpload = true;
   level.pendingUpload = {0, 0, 2, 2};
   f.io.failTextureUpload = true;
   const UINT beforeUploadFailure = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == beforeUploadFailure);
   CHECK(texture.needsTextureUpload && !IsRectEmpty(&level.pendingUpload));
   const UINT maps = f.io.cbMapAttempts;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.textureUploads == 2);
   CHECK(!texture.needsTextureUpload && IsRectEmpty(&level.pendingUpload) && samplerWord(3) == 0);
   CHECK(f.device.stage[STAGE_PS].srv[0] == view && f.io.samplerCreates == 1 && creates == compiled);
   CHECK(!std::memcmp(f.io.memory.at(color).data(), tint, sizeof(tint))); // Not the fixed-function combiner CB0.
   CHECK(t.pfnSetTexture(device, 0, &texture) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.cbMapAttempts == maps && f.io.textureUploads == 2 && f.io.samplerCreates == 1 && creates == compiled);

   D3DDDIARG_TEXTURESTAGESTATE filter{0, D3DDDITSS_MINFILTER, D3DTEXF_LINEAR};
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK);
   f.io.failSamplerCreate = true;
   const UINT beforeSamplerFailure = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == beforeSamplerFailure);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.samplerCreates == 2 && !f.io.samplerDestroys);
   CHECK(UINT(f.io.lastSampler.Filter) == (sampler_non_seamless_cube_bit | 0x10) && f.io.cbMapAttempts == maps && creates == compiled);
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.samplerCreates == 2 && f.io.cbMapAttempts == maps && creates == compiled);
   Sampler *linear = f.device.stage[STAGE_PS].sampler[0];
   filter.Value = D3DTEXF_POINT;
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].sampler[0] != linear);
   filter.Value = D3DTEXF_LINEAR;
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].sampler[0] == linear && f.io.samplerCreates == 2);
   texture.lockable = true;
   D3DDDIARG_LOCK lock{&texture};
   lock.Flags.ReadOnly = 1;
   const D3DDDIARG_UNLOCK unlock{&texture};
   CHECK(t.pfnLock(device, &lock) == S_OK && texture.lockedLevels == 1);
   const UINT beforeLocked = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeLocked);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && !texture.lockedLevels);
   CHECK(t.pfnSetTexture(device, 0, nullptr) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(samplerWord(3) == 1 && !f.device.stage[STAGE_PS].srv[0] && f.io.cbMapAttempts == maps + 1);
   CHECK(creates == compiled && !std::memcmp(f.io.memory.at(color).data(), tint, sizeof(tint)));

   CHECK(t.pfnSetTexture(device, 0, &texture) == S_OK);
   for (UINT dimension : {3u, 4u}) { // Do not bind the 2D view as cube/volume.
      std::vector<UINT> other(std::begin(ps), std::end(ps));
      other[5] = 0x80000000 | (dimension << 27);
      D3DDDIARG_CREATEPIXELSHADER unsupported{UINT(other.size() * 4)};
      CHECK(t.pfnCreatePixelShader(device, &unsupported, other.data()) == S_OK);
      CHECK(t.pfnSetPixelShader(device, unsupported.ShaderHandle) == S_OK);
      const UINT before = f.io.draws;
      const HRESULT expected = D3DERR_INVALIDCALL;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == expected && f.io.draws == before);
      CHECK(t.pfnDeletePixelShader(device, unsupported.ShaderHandle) == S_OK);
   }
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   CHECK(t.pfnDestroyResource(device, &texture) == S_OK && !f.legacy.surfaces);
}

void native_cube_controls()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   std::array<D3DDDI_SURFACEINFO, 18> info{};
   std::array<std::vector<BYTE>, 18> initial;
   for (UINT sub = 0; sub < info.size(); ++sub) {
      const UINT width = 4 >> (sub % 3);
      initial[sub].assign(width * width * 4, BYTE(0x10 + sub));
      info[sub] = {width, width, 1, initial[sub].data(), width * 4, 0};
   }
   D3DDDIARG_CREATERESOURCE2 desc{};
   desc.Format = D3DDDIFMT_A8R8G8B8;
   desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
   desc.Flags.CubeMap = 1; // CubeMap alone must route to the texture creator.
   desc.MipLevels = 3;
   desc.SurfCount = UINT(info.size());
   desc.pSurfList = info.data();
   --desc.SurfCount;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   ++desc.SurfCount;
   info[0].Height = 2;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   info[0].Height = 4;
   info[17].Width = 2;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts && !f.legacy.surfaces);
   info[17].Width = 1;
   f.io.failImageCreate = true;
   CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && f.io.images.empty() && !f.legacy.surfaces);
   f.io.failViewCreate = true;
   CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && f.io.images.empty() && f.io.imageCreates == f.io.imageDestroys);
   CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
   auto *cube = static_cast<Surface *>(desc.hResource);
   auto *image = static_cast<Resource *>(cube->resource().pDrvPrivate);
   auto *view = reinterpret_cast<View *>(cube->view);
   CHECK(cube->cube && cube->levels == 3 && cube->subresources() == 18 && image->arraySize == 6);
   CHECK(f.io.imageViews.at(view) == D3D10DDIRESOURCE_TEXTURECUBE);
   auto &pixels = f.io.images.at(image);
   for (UINT sub = 0; sub < 18; ++sub) {
      const auto &level = cube->texture[sub];
      CHECK(level.width == (4u >> (sub % 3)) && level.pitch == level.width * 4 && level.owned);
      CHECK(pixels[sub] == initial[sub] && !std::memcmp(level.bytes, initial[sub].data(), pixels[sub].size()));
   }
   initial[17][0] ^= 0xff;
   CHECK(cube->texture[17].bytes[0] == 0x21 && pixels[17][0] == 0x21); // Owned, not borrowed VIDEO data.

   const UINT vs[]{0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0x98000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff};
   const UINT ps[]{0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x98000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto vertices = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, vertices.data()) == S_OK);
   const FLOAT direction[]{1, 0, 0, 0}, tint[]{0.5f, 0.25f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, direction) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK); // Null cube is still a qualified static cube shader.
   CHECK(!f.device.stage[STAGE_PS].srv[46] && !f.device.stage[STAGE_VS].srv[10]);
   CHECK(t.pfnSetTexture(device, 15, cube) == S_OK && t.pfnSetTexture(device, 20, cube) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].srv[46] == view && f.device.stage[STAGE_VS].srv[10] == view);
   CHECK(!f.device.stage[STAGE_PS].srv[45] && !f.device.stage[STAGE_VS].srv[9]);
   auto *floatBank = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(floatBank && !std::memcmp(f.io.memory.at(floatBank).data(), tint, sizeof(tint)));
   const UINT compiled = creates, maps = f.io.cbMapAttempts, uploads = f.io.textureUploads, samplers = f.io.samplerCreates;
   CHECK(t.pfnSetTexture(device, D3DVERTEXTEXTURESAMPLER3, cube) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(creates == compiled && f.io.cbMapAttempts == maps && f.io.textureUploads == uploads && f.io.samplerCreates == samplers);
   std::vector<UINT> wrong(std::begin(ps), std::end(ps));
   wrong[5] = 0x90000000; // A 2D shader must not read a cube view through the 2D slot.
   D3DDDIARG_CREATEPIXELSHADER twoD{UINT(wrong.size() * 4)};
   CHECK(t.pfnCreatePixelShader(device, &twoD, wrong.data()) == S_OK && t.pfnSetPixelShader(device, twoD.ShaderHandle) == S_OK);
   const UINT beforeMismatch = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeMismatch);
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK && t.pfnDeletePixelShader(device, twoD.ShaderHandle) == S_OK);

   D3DDDIARG_LOCK lock{};
   lock.hResource = cube;
   lock.SubResourceIndex = 2;
   lock.Flags.ReadOnly = 1;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   auto write = lock;
   write.SubResourceIndex = 17;
   write.Flags.ReadOnly = 0;
   CHECK(t.pfnLock(device, &write) == S_OK && cube->lockedLevels == 2 && write.Pitch == 4);
   std::memset(write.pSurfData, 0xfe, 4);
   const UINT beforeLocked = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeLocked);
   D3DDDIARG_UNLOCK unlock{};
   unlock.hResource = cube;
   unlock.SubResourceIndex = 17;
   f.io.failTextureUpload = true;
   CHECK(t.pfnUnlock(device, &unlock) == E_OUTOFMEMORY && cube->needsTextureUpload && cube->lockedLevels == 1);
   CHECK(pixels[17][0] == 0x21 && !IsRectEmpty(&cube->texture[17].pendingUpload));
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeLocked);
   unlock.SubResourceIndex = 2;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && !cube->needsTextureUpload);
   CHECK(pixels[17][0] == 0xfe && IsRectEmpty(&cube->texture[17].pendingUpload) && f.io.imageUpdateSubresources.back() == 17);
   const UINT beforeReadonly = f.io.textureUploads;
   lock.SubResourceIndex = 8;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   unlock.SubResourceIndex = 8;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && f.io.textureUploads == beforeReadonly);
   lock.SubResourceIndex = 18;
   CHECK(t.pfnLock(device, &lock) == D3DERR_INVALIDCALL);
   unlock.SubResourceIndex = 18;
   CHECK(t.pfnUnlock(device, &unlock) == E_INVALIDARG);
   const BYTE replacement[]{0xc8, 0xc8, 0xc8, 0xc8};
   D3DDDIARG_UPDATESUBRESOURCEUP up{};
   up.hResource = cube;
   up.SubResourceIndex = 16;
   up.pSysMemUP = replacement;
   up.RowPitch = 4;
   up.Flags.BoxValid = 1;
   up.DstBox = {1, 0, 2, 1, 0, 1};
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK && pixels[16][4] == 0xc8 && pixels[16][0] == 0x20);
   CHECK(cube->texture[16].bytes[4] == 0xc8 && f.io.imageUpdateSubresources.back() == 16);
   up.SubResourceIndex = 18;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_INVALIDARG);

   // Borrowed SYSTEMMEM cube: padded rows, four mips. Copy face 5 into a
   // three-mip VIDEO cube, starting at source mip 1, not either face's base 0.
   std::array<D3DDDI_SURFACEINFO, 24> sourceInfo{};
   std::array<std::vector<BYTE>, 24> sourceData;
   for (UINT sub = 0; sub < 24; ++sub) {
      const UINT width = 8 >> (sub % 4), pitch = width * 4 + 4;
      sourceData[sub].assign(pitch * width, BYTE(0x40 + sub));
      sourceInfo[sub] = {width, width, 1, sourceData[sub].data(), pitch, 0};
   }
   D3DDDIARG_CREATERESOURCE2 system = desc;
   system.hResource = nullptr;
   system.Pool = D3DDDIPOOL_SYSTEMMEM;
   system.MipLevels = 4;
   system.SurfCount = 24;
   system.pSurfList = sourceInfo.data();
   CHECK(t.pfnCreateResource2(device, &system) == S_OK);
   auto *source = static_cast<Surface *>(system.hResource);
   CHECK(source->cube && source->system && source->subresources() == 24 && !source->texture[23].owned);
   CHECK(source->texture[23].pitch == 8 && t.pfnSetTexture(device, 0, source) == D3DERR_INVALIDCALL);
   D3DDDIARG_TEXBLT1 blt{};
   blt.hSrcResource = source;
   blt.hDstResource = cube;
   blt.CubeMapFace = 5;
   blt.SrcRect = {0, 0, 8, 8};
   lock.SubResourceIndex = 15;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   const UINT beforeBltLocked = f.io.textureUploads;
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL && f.io.textureUploads == beforeBltLocked);
   unlock.SubResourceIndex = 15;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   const auto previous = pixels;
   CHECK(t.pfnTexBlt1(device, &blt) == S_OK);
   for (UINT sub = 0; sub < 18; ++sub) {
      if (sub < 15) CHECK(pixels[sub] == previous[sub]);
      else {
         const UINT from = sub - 15 + 21;
         const auto &level = cube->texture[sub];
         for (UINT y = 0; y < level.height; ++y)
            CHECK(!std::memcmp(pixels[sub].data() + y * level.width * 4,
               sourceData[from].data() + y * sourceInfo[from].SysMemPitch, level.width * 4));
      }
   }
   CHECK(f.io.imageUpdateSubresources[f.io.imageUpdateSubresources.size() - 3] == 15 && f.io.imageUpdateSubresources.back() == 17);
   blt.CubeMapFace = 6;
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL);
   blt.CubeMapFace = 0;
   blt.hSrcResource = &native_texture(f);
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL); // 2D/cube type mismatch.
   blt.hSrcResource = reinterpret_cast<HANDLE>(uintptr_t(1));
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL);
   CHECK(t.pfnDestroyResource(device, source) == S_OK);
   blt.hSrcResource = source;
   CHECK(t.pfnTexBlt1(device, &blt) == D3DERR_INVALIDCALL); // Stale source, compare before dereference.
   CHECK(t.pfnDestroyResource(device, cube) == S_OK && !f.legacy.sampled[15] && !f.legacy.sampled[19]);
   CHECK(!f.device.stage[STAGE_PS].srv[46] && !f.device.stage[STAGE_VS].srv[10]);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK); // Null after destruction, not a stale cube view.
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
}

void native_volume_controls()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   std::array<D3DDDI_SURFACEINFO, 3> info{};
   std::array<std::vector<BYTE>, 3> initial;
   for (UINT mip = 0; mip < 3; ++mip) {
      const UINT w = std::max(1u, 4u >> mip), h = std::max(1u, 3u >> mip), d = std::max(1u, 5u >> mip);
      const UINT row = w * 4 + 4, slice = (h - 1) * row + w * 4 + 8;
      initial[mip].assign(slice * d, 0xcc);
      for (UINT z = 0; z < d; ++z)
         for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
               std::memset(initial[mip].data() + z * slice + y * row + x * 4, BYTE(0x10 + mip * 0x20 + z * 3 + y + x), 4);
      info[mip] = {w, h, d, initial[mip].data(), row, slice};
   }
   D3DDDIARG_CREATERESOURCE2 desc{};
   desc.Format = D3DDDIFMT_A8R8G8B8;
   desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
   desc.Flags.Texture = desc.Flags.Volume = 1;
   desc.MipLevels = desc.SurfCount = 3;
   desc.pSurfList = info.data();
   desc.Flags.CubeMap = 1;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   desc.Flags.CubeMap = 0;
   --desc.SurfCount;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   ++desc.SurfCount;
   info[2].Depth = 2;
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   info[2].Depth = 1;
   info[0].SysMemSlicePitch = 55; // Last addressed row needs 56 bytes, excluding trailing row padding.
   CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
   info[0].SysMemSlicePitch = 64;
   f.io.failImageCreate = true;
   CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && f.io.images.empty() && !f.legacy.surfaces);
   f.io.failViewCreate = true;
   CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && f.io.images.empty() && f.io.imageCreates == f.io.imageDestroys);
   CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
   auto *volume = static_cast<Surface *>(desc.hResource);
   auto *image = static_cast<Resource *>(volume->resource().pDrvPrivate);
   auto *view = reinterpret_cast<View *>(volume->view);
   auto &pixels = f.io.images.at(image);
   CHECK(volume->volume && !volume->cube && volume->subresources() == 3 && image->arraySize == 1 && image->depth == 5);
   CHECK(f.io.imageViews.at(view) == D3D10DDIRESOURCE_TEXTURE3D);
   for (UINT mip = 0; mip < 3; ++mip) {
      const auto &level = volume->texture[mip];
      CHECK(level.depth == std::max(1u, 5u >> mip) && level.slicePitch == level.pitch * level.height && level.owned);
      for (UINT z = 0; z < level.depth; ++z)
         for (UINT y = 0; y < level.height; ++y)
            CHECK(!std::memcmp(pixels[mip].data() + z * level.slicePitch + y * level.pitch,
               initial[mip].data() + z * info[mip].SysMemSlicePitch + y * info[mip].SysMemPitch, level.pitch));
      CHECK(!std::memcmp(level.bytes, pixels[mip].data(), pixels[mip].size()));
   }
   initial[0][0] = 0;
   CHECK(volume->texture[0].bytes[0] == 0x10 && pixels[0][0] == 0x10); // Owned VIDEO storage.

   const UINT vs[]{0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0xa0000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff};
   const UINT ps[]{0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0xa0000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto vertices = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, vertices.data()) == S_OK);
   const FLOAT coordinates[]{0.25f, 0.5f, 0.75f, 0}, tint[]{0.5f, 0.25f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, coordinates) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && !f.device.stage[STAGE_PS].srv[47]);
   CHECK(t.pfnSetTexture(device, 15, volume) == S_OK && t.pfnSetTexture(device, 20, volume) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].srv[47] == view && f.device.stage[STAGE_VS].srv[11] == view);
   CHECK(!f.device.stage[STAGE_PS].srv[45] && !f.device.stage[STAGE_PS].srv[46] && !f.device.stage[STAGE_VS].srv[9] && !f.device.stage[STAGE_VS].srv[10]);
   auto *floatBank = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(floatBank && !std::memcmp(f.io.memory.at(floatBank).data(), tint, sizeof(tint)));
   const UINT compiled = creates, maps = f.io.cbMapAttempts, uploads = f.io.textureUploads, samplers = f.io.samplerCreates;
   CHECK(t.pfnSetTexture(device, D3DVERTEXTEXTURESAMPLER3, volume) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(creates == compiled && f.io.cbMapAttempts == maps && f.io.textureUploads == uploads && f.io.samplerCreates == samplers);
   for (UINT type : {0x90000000u, 0x98000000u}) {
      std::vector<UINT> wrong(std::begin(ps), std::end(ps));
      wrong[5] = type;
      D3DDDIARG_CREATEPIXELSHADER other{UINT(wrong.size() * 4)};
      CHECK(t.pfnCreatePixelShader(device, &other, wrong.data()) == S_OK && t.pfnSetPixelShader(device, other.ShaderHandle) == S_OK);
      const UINT before = f.io.draws;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == before);
      CHECK(t.pfnDeletePixelShader(device, other.ShaderHandle) == S_OK);
   }
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);

   D3DDDIARG_LOCK lock{};
   lock.hResource = volume;
   lock.SubResourceIndex = 1;
   lock.Flags.ReadOnly = 1;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   auto write = lock;
   write.SubResourceIndex = 0;
   write.Flags.ReadOnly = 0;
   write.Flags.BoxValid = 1;
   write.Box = {1, 1, 3, 3, 2, 5};
   CHECK(t.pfnLock(device, &write) == S_OK && volume->lockedLevels == 2 && write.Pitch == 16 && write.SlicePitch == 48);
   CHECK(write.pSurfData == volume->texture[0].bytes + 2 * 48 + 16 + 4);
   for (UINT z = 0; z < 3; ++z)
      for (UINT y = 0; y < 2; ++y)
         std::memset(static_cast<BYTE *>(write.pSurfData) + z * write.SlicePitch + y * write.Pitch, 0xe4, 8);
   const auto beforePending = pixels[0];
   const UINT beforeLocked = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && f.io.draws == beforeLocked);
   D3DDDIARG_UNLOCK unlock{};
   unlock.hResource = volume;
   f.io.failTextureUpload = true;
   CHECK(t.pfnUnlock(device, &unlock) == E_OUTOFMEMORY && volume->needsTextureUpload && pixels[0] == beforePending);
   unlock.SubResourceIndex = 1;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   write.Box = {0, 0, 1, 1, 0, 1};
   CHECK(t.pfnLock(device, &write) == S_OK);
   std::memset(write.pSurfData, 0xd1, 4);
   unlock.SubResourceIndex = 0;
   f.io.failTextureUpload = true;
   CHECK(t.pfnUnlock(device, &unlock) == E_OUTOFMEMORY && pixels[0] == beforePending);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && !volume->needsTextureUpload);
   const auto &unionBox = f.io.imageUpdateBoxes.back();
   CHECK(!unionBox.left && !unionBox.top && !unionBox.front && unionBox.right == 3 && unionBox.bottom == 3 && unionBox.back == 5);
   CHECK(f.io.imageUpdateDepthPitches.back() == 48 && !volume->texture[0].pendingVolumeUpload.back);
   CHECK(!std::memcmp(pixels[0].data(), volume->texture[0].bytes, pixels[0].size()));
   const UINT beforeReadonly = f.io.textureUploads;
   lock.SubResourceIndex = 2;
   CHECK(t.pfnLock(device, &lock) == S_OK);
   unlock.SubResourceIndex = 2;
   CHECK(t.pfnUnlock(device, &unlock) == S_OK && f.io.textureUploads == beforeReadonly);
   lock.Flags.AreaValid = 1;
   CHECK(t.pfnLock(device, &lock) == E_INVALIDARG);
   lock.Flags.AreaValid = 0;
   write.Box = {0, 0, 1, 1, 5, 5};
   CHECK(t.pfnLock(device, &write) == E_INVALIDARG);

   std::array<BYTE, 72> replacement{};
   for (UINT z = 0; z < 3; ++z)
      for (UINT y = 0; y < 2; ++y)
         std::memset(replacement.data() + z * 24 + y * 12, BYTE(0xa0 + z * 4 + y), 8);
   D3DDDIARG_UPDATESUBRESOURCEUP up{};
   up.hResource = volume;
   up.Flags.BoxValid = 1;
   up.DstBox = {1, 0, 3, 2, 1, 4};
   up.pSysMemUP = replacement.data();
   up.RowPitch = 12;
   up.DepthPitch = 24;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK);
   for (UINT z = 0; z < 3; ++z)
      for (UINT y = 0; y < 2; ++y)
         CHECK(!std::memcmp(pixels[0].data() + (z + 1) * 48 + y * 16 + 4, replacement.data() + z * 24 + y * 12, 8));
   const auto beforeUpFailure = pixels[0];
   replacement[0] ^= 0xff;
   f.io.failTextureUpload = true;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_OUTOFMEMORY && pixels[0] == beforeUpFailure);
   CHECK(!std::memcmp(volume->texture[0].bytes, beforeUpFailure.data(), beforeUpFailure.size()));
   up.DepthPitch = 19;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_INVALIDARG);
   up.DepthPitch = 24;
   up.pSysMemUP = reinterpret_cast<const void *>(UINTPTR_MAX - 3);
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_INVALIDARG);
   // Overlapping z slabs must snapshot before either the GPU transfer or CPU
   // mirror update; forward per-row copies alone would feed back earlier z.
   const auto beforeAlias = pixels[0];
   up.DstBox = {0, 0, 4, 3, 1, 5};
   up.pSysMemUP = volume->texture[0].bytes;
   up.RowPitch = 16;
   up.DepthPitch = 48;
   CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK);
   CHECK(!std::memcmp(pixels[0].data() + 48, beforeAlias.data(), 4 * 48));
   CHECK(!std::memcmp(pixels[0].data(), volume->texture[0].bytes, pixels[0].size()));

   std::array<D3DDDI_SURFACEINFO, 4> sourceInfo{};
   std::array<std::vector<BYTE>, 4> sourceData;
   for (UINT mip = 0; mip < 4; ++mip) {
      const UINT w = std::max(1u, 8u >> mip), h = std::max(1u, 6u >> mip), d = std::max(1u, 10u >> mip);
      const UINT row = w * 4 + 4, slice = (h - 1) * row + w * 4;
      sourceData[mip].assign(slice * d, 0xcc);
      for (UINT z = 0; z < d; ++z)
         for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x)
               std::memset(sourceData[mip].data() + z * slice + y * row + x * 4, BYTE(0x60 + mip * 7 + z * 3 + y + x), 4);
      sourceInfo[mip] = {w, h, d, sourceData[mip].data(), row, slice};
   }
   D3DDDIARG_CREATERESOURCE2 system = desc;
   system.hResource = nullptr;
   system.Pool = D3DDDIPOOL_SYSTEMMEM;
   system.MipLevels = system.SurfCount = 4;
   system.pSurfList = sourceInfo.data();
   CHECK(t.pfnCreateResource2(device, &system) == S_OK);
   auto *source = static_cast<Surface *>(system.hResource);
   CHECK(source->volume && source->system && !source->texture[0].owned && source->texture[0].slicePitch == 212);
   CHECK(t.pfnSetTexture(device, 0, source) == D3DERR_INVALIDCALL);
   D3DDDIARG_VOLUMEBLT1 blt{};
   blt.hSrcResource = source;
   blt.hDstResource = volume;
   blt.SrcBox = {0, 0, 8, 6, 0, 10};
   CHECK(t.pfnLock(device, &lock) == S_OK);
   const UINT beforeBltLocked = f.io.textureUploads;
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL && f.io.textureUploads == beforeBltLocked);
   CHECK(t.pfnUnlock(device, &unlock) == S_OK);
   CHECK(t.pfnVolBlt1(device, &blt) == S_OK);
   for (UINT mip = 0; mip < 3; ++mip) {
      const auto &level = volume->texture[mip];
      for (UINT z = 0; z < level.depth; ++z)
         for (UINT y = 0; y < level.height; ++y)
            CHECK(!std::memcmp(pixels[mip].data() + z * level.slicePitch + y * level.pitch,
               sourceData[mip + 1].data() + z * sourceInfo[mip + 1].SysMemSlicePitch + y * sourceInfo[mip + 1].SysMemPitch, level.pitch));
      CHECK(!std::memcmp(pixels[mip].data(), level.bytes, pixels[mip].size()));
   }
   const auto beforeEdge = pixels;
   blt.SrcBox = {7, 5, 8, 6, 9, 10}; // Last NPOT y/z would round outside smaller mips without clamping.
   CHECK(t.pfnVolBlt1(device, &blt) == S_OK);
   for (UINT mip = 0; mip < 3; ++mip) {
      const auto &from = sourceInfo[mip + 1];
      const BYTE expected = BYTE(0x60 + (mip + 1) * 7 + (from.Depth - 1) * 3 + from.Height - 1 + from.Width - 1);
      CHECK(pixels[mip][0] == expected);
      if (pixels[mip].size() > 4)
         CHECK(!std::memcmp(pixels[mip].data() + 4, beforeEdge[mip].data() + 4, pixels[mip].size() - 4));
   }
   blt.DstZ = UINT_MAX;
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL);
   blt.DstZ = 0;
   blt.SrcBox.Back = 11;
   CHECK(t.pfnVolBlt1(device, &blt) == E_INVALIDARG);
   blt.SrcBox.Back = 10;
   D3DDDIARG_TEXBLT1 twoDBlt{};
   twoDBlt.hSrcResource = source;
   twoDBlt.hDstResource = volume;
   twoDBlt.SrcRect = {0, 0, 8, 6};
   CHECK(t.pfnTexBlt1(device, &twoDBlt) == D3DERR_INVALIDCALL);
   blt.hSrcResource = &native_texture(f);
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL);
   blt.hSrcResource = reinterpret_cast<HANDLE>(uintptr_t(1));
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL);
   CHECK(t.pfnDestroyResource(device, source) == S_OK);
   blt.hSrcResource = source;
   CHECK(t.pfnVolBlt1(device, &blt) == D3DERR_INVALIDCALL);
   CHECK(t.pfnDestroyResource(device, volume) == S_OK && !f.legacy.sampled[15] && !f.legacy.sampled[19]);
   CHECK(!f.device.stage[STAGE_PS].srv[47] && !f.device.stage[STAGE_VS].srv[11]);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
}

void native_vertex_formats()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   struct Format { VkFormat vk; UINT bytes; bool wOne; };
   const Format formats[]{
      {VK_FORMAT_R32_SFLOAT,4}, {VK_FORMAT_R32G32_SFLOAT,8},
      {VK_FORMAT_R32G32B32_SFLOAT,12}, {VK_FORMAT_R32G32B32A32_SFLOAT,16},
      {VK_FORMAT_B8G8R8A8_UNORM,4}, {VK_FORMAT_R8G8B8A8_USCALED,4},
      {VK_FORMAT_R16G16_SSCALED,4}, {VK_FORMAT_R16G16B16A16_SSCALED,8},
      {VK_FORMAT_R8G8B8A8_UNORM,4}, {VK_FORMAT_R16G16_SNORM,4},
      {VK_FORMAT_R16G16B16A16_SNORM,8}, {VK_FORMAT_R16G16_UNORM,4},
      {VK_FORMAT_R16G16B16A16_UNORM,8}, {VK_FORMAT_A2B10G10R10_USCALED_PACK32,4,true},
      {VK_FORMAT_A2B10G10R10_SNORM_PACK32,4,true}, {VK_FORMAT_R16G16_SFLOAT,4},
      {VK_FORMAT_R16G16B16A16_SFLOAT,8},
   };
   static_assert(std::size(formats) == D3DDECLTYPE_UNUSED);
   static struct { Format format; const BYTE *source; UINT stride, offset; HRESULT error; } expected;
   expected = {};
   f.device.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { expected.error = hr; };
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT first) APIENTRY {
      auto *d = D(h);
      const auto *layout = d->inputLayout;
      CHECK(count == 3 && layout && layout->count == 1 && layout->registerMask == 1);
      CHECK(layout->vkFormat(0) == expected.format.vk && layout->elements[0].AlignedByteOffset == 4);
      CHECK(layout->numericClasses == (expected.format.wOne ? 3u : 0u));
      const auto &vb = d->vb[0];
      CHECK(stream_offset(vb, expected.offset, first) && stream_stride(vb, expected.stride));
      const auto &memory = nativeIo->memory.at(vb.buffer);
      for (UINT i = 0; i < 3; ++i) {
         const UINT offset = vb.offset + (first + i) * vb.stride + 4;
         CHECK(offset + expected.format.bytes <= memory.size());
         CHECK(!std::memcmp(memory.data() + offset, expected.source + 32 + i * 24 + 4, expected.format.bytes));
      }
      ++nativeIo->draws;
   };
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
   const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   BYTE data[128];
   for (UINT i = 0; i < sizeof(data); ++i) data[i] = BYTE(17 + 37 * i);
   expected.source = data;
   auto *buffer = native_buffer(f, data, sizeof(data));
   D3DDDIARG_SETSTREAMSOURCE stream{};
   stream.hVertexBuffer = buffer; stream.Offset = 8; stream.Stride = 24;
   D3DDDIARG_SETSTREAMSOURCEUM up{0,24};
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST; draw.PrimitiveCount = 1;
   VkShaderEXT ordinary = VK_NULL_HANDLE, packed = VK_NULL_HANDLE;
   for (BYTE type = 0; type < std::size(formats); ++type) {
      expected.format = formats[type]; expected.offset = 32; expected.stride = 24;
      D3DDDIVERTEXELEMENT element{0,4,type,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK);
      CHECK(t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
      CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
      draw.VStart = 1;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
      auto *layout = f.device.inputLayout;
      auto *shader = f.device.stage[STAGE_VS].shader;
      const UINT key = layout->numericClasses;
      if (type == D3DDECLTYPE_UDEC3) {
         const size_t variants = shader->variants.size();
         backendResult = VK_ERROR_OUT_OF_HOST_MEMORY;
         CHECK(!shader_variant(shader, key) && expected.error == E_OUTOFMEMORY && shader->variants.size() == variants);
         backendResult = VK_SUCCESS; expected.error = S_OK;
         CHECK(shader_variant(shader, 0) == ordinary && shader->inputRegisters == 1);
      }
      const VkShaderEXT handle = shader_variant(shader, key);
      CHECK(handle && SUCCEEDED(expected.error));
      auto &known = key ? packed : ordinary;
      if (known) CHECK(known == handle); else known = handle;
      const UINT compiled = creates, maps = f.io.vertexMaps, updates = f.io.bufferUpdates;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && shader_variant(shader, key) == handle);
      CHECK(f.device.inputLayout == layout && creates == compiled && f.io.vertexMaps == maps && f.io.bufferUpdates == updates);
      CHECK(f.io.residentCreates == 1 && f.io.bufferUploadBytes == sizeof(data));
      CHECK(t.pfnSetStreamSourceUm(device, &up, data + 32) == S_OK);
      draw.VStart = 0; expected.offset = 0; expected.stride = 4 + formats[type].bytes;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.device.inputLayout == layout && creates == compiled);
      CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK && !f.device.inputLayout);
   }
   CHECK(ordinary && packed && ordinary != packed && !f.io.samplerCreates);
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK && f.io.residentDestroys == 1);

   // The public D3D10/11 producer retains its integer classes and DXGI mapping.
   for (DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R16G16_SINT}) {
      const D3D10DDIARG_INPUT_ELEMENT_DESC element{0,0,format,D3D10_DDI_INPUT_PER_VERTEX_DATA,0,0};
      const D3D10DDIARG_CREATEELEMENTLAYOUT args{&element,1};
      ElementLayout layout{};
      f.legacy.graphics.pfnCreateElementLayout(f.legacy.handle(), &args, {&layout}, {});
      CHECK(!layout.nativeFormats && layout.numericClasses == (format == DXGI_FORMAT_R8G8B8A8_UINT ? 1u : 2u));
      CHECK(layout.vkFormat(0) == (format == DXGI_FORMAT_R8G8B8A8_UINT ? VK_FORMAT_R8G8B8A8_UINT : VK_FORMAT_R16G16_SINT));
      f.legacy.graphics.pfnDestroyElementLayout(f.legacy.handle(), {&layout});
   }
}

void native_diffuse_input()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE dev = &f.legacy;
   static bool explicitDiffuse;
   explicitDiffuse = false;
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT first) APIENTRY {
      auto *d = D(h);
      // The SM2 declarations v2/v5/v8 compile to consecutive Vulkan input locations.
      constexpr UINT position = 0, color0 = 1, color1 = 2;
      CHECK(count == 3 && d->inputLayout && d->inputLayout->count == 3 &&
            d->inputLayout->registerMask == ((1u << position) | (1u << color0) | (1u << color1)));
      for (UINT i = 0; i < d->inputLayout->count; ++i) {
         const auto &e = d->inputLayout->elements[i];
         const auto &vb = d->vb[e.InputSlot];
         if (e.InputRegister == color1) { // Missing COLOR1 always uses the original null slot.
            CHECK(!vb.buffer && !vb.stride && !vb.offset && !e.AlignedByteOffset &&
               e.Format == DXGI_FORMAT_R32G32B32_FLOAT);
         } else if (e.InputRegister == color0) {
            CHECK(vb.buffer && e.Format == DXGI_FORMAT_B8G8R8A8_UNORM);
            DWORD value;
            const auto &bytes = nativeIo->memory.at(vb.buffer);
            const uint64_t start = uint64_t(vb.offset) + uint64_t(first) * vb.stride + e.AlignedByteOffset;
            CHECK(start + uint64_t(count - 1) * vb.stride + sizeof(value) <= bytes.size());
            if (!explicitDiffuse) CHECK(start == 0 && bytes.size() == sizeof(value));
            std::memcpy(&value, bytes.data() + size_t(start), sizeof(value));
            CHECK(value == (explicitDiffuse ? 0x80204060u : 0xffffffffu));
            CHECK(explicitDiffuse ? vb.stride == 16 : !vb.stride && vb.buffer->usage == D3D10_DDI_USAGE_IMMUTABLE);
         } else CHECK(e.InputRegister == position && stream_offset(vb, 0, first) && e.InputSlot == 0);
      }
      ++nativeIo->draws;
   };
   const UINT vs[]{0xfffe0200, 0x0200001f,0x80000000,0x900f0002, 0x0200001f,0x8000000a,0x900f0005,
      0x0200001f,0x8001000a,0x900f0008, 0x02000001,0xc00f0000,0x90e40002,
      0x03000002,0xd00f0000,0x90e40005,0x90e40008, 0xffff};
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0x800f0800,0x90e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(dev,&v,vs)==S_OK && t.pfnSetVertexShaderFunc(dev,v.ShaderHandle)==S_OK);
   CHECK(t.pfnCreatePixelShader(dev,&p,ps)==S_OK && t.pfnSetPixelShader(dev,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT elements[]{{0,0,D3DDECLTYPE_FLOAT3,0,D3DDECLUSAGE_POSITION,0},
      {0,12,D3DDECLTYPE_D3DCOLOR,0,D3DDECLUSAGE_COLOR,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL missing{}, present{};
   missing.NumVertexElements = 1;
   present.NumVertexElements = 2;
   CHECK(t.pfnCreateVertexShaderDecl(dev,&missing,elements)==S_OK && t.pfnCreateVertexShaderDecl(dev,&present,elements)==S_OK);
   struct Vertex { float xyz[3]; DWORD color; };
   const Vertex data[3]{{{0,0,0},0x80204060},{{1,0,0},0x80204060},{{0,1,0},0x80204060}};
   D3DDDIARG_SETSTREAMSOURCEUM stream{0,sizeof(Vertex)};
   CHECK(t.pfnSetStreamSourceUm(dev,&stream,data)==S_OK && t.pfnSetVertexShaderDecl(dev,missing.ShaderHandle)==S_OK);
   D3DDDIARG_DRAWPRIMITIVE triangle{};
   triangle.PrimitiveType = D3DPT_TRIANGLELIST;
   triangle.PrimitiveCount = 1;
   const auto draw = [&]() { return t.pfnDrawPrimitive(dev,&triangle,nullptr); };
   // Slots 1 and 2 contain stale application streams and previous IA bindings.
   // Neither stream belongs to this declaration. COLOR0 and COLOR1 reuse them.
   Resource oldBuffer{};
   D3D10DDI_HRESOURCE oldBuffers[2]{{&oldBuffer}, {&oldBuffer}};
   const UINT oldStrides[]{32, 48}, oldOffsets[]{16, 20};
   for (UINT slot = 1; slot <= 2; ++slot) {
      D3DDDIARG_SETSTREAMSOURCEUM stale{slot, oldStrides[slot - 1]};
      CHECK(t.pfnSetStreamSourceUm(dev, &stale, data) == S_OK);
   }
   f.legacy.graphics.pfnIaSetVertexBuffers(f.legacy.handle(), 1, 2, oldBuffers, oldStrides, oldOffsets);
   for (UINT slot = 1; slot <= 2; ++slot)
      CHECK(f.device.vb[slot].buffer == &oldBuffer && f.device.vb[slot].stride == oldStrides[slot - 1] &&
         f.device.vb[slot].offset == oldOffsets[slot - 1]);
   f.io.failBufferCreate = true;
   CHECK(draw()==E_OUTOFMEMORY && !f.io.draws && !f.io.failBufferCreate);
   CHECK(white_diffuse_capacity(&f.legacy) == 0 && f.io.residentCreateAttempts == 1 &&
      f.io.immutableVertexCreateAttempts == 1 && !f.io.residentCreates);
   CHECK(draw()==S_OK && white_diffuse_capacity(&f.legacy) == sizeof(DWORD));
   CHECK(f.io.residentCreateAttempts == 2 && f.io.immutableVertexCreateAttempts == 2 && f.io.residentCreates == 1);
   CHECK(draw()==S_OK && f.io.residentCreateAttempts == 2);
   explicitDiffuse = true;
   CHECK(t.pfnSetVertexShaderDecl(dev,present.ShaderHandle)==S_OK && draw()==S_OK);
   explicitDiffuse = false;
   CHECK(t.pfnSetVertexShaderDecl(dev,missing.ShaderHandle)==S_OK && draw()==S_OK &&
      f.io.residentCreates==1 && f.io.residentCreateAttempts==2);

   D3DDDIARG_RENDERSTATE dither{D3DDDIRS_DITHERENABLE,1};
   CHECK(t.pfnSetRenderState(dev,&dither)==S_OK && draw()==S_OK);
   for (auto format : {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8X8_UNORM_SRGB,
                       DXGI_FORMAT_R8G8B8A8_UNORM_SRGB}) {
      f.target.format = format;
      CHECK(t.pfnSetRenderState(dev,&dither)==S_OK);
   }
   dither.Value = 2;
   CHECK(t.pfnSetRenderState(dev,&dither)==D3DERR_NOTAVAILABLE);
   f.target.format = DXGI_FORMAT_B5G6R5_UNORM;
   f.changed();
   CHECK(draw()==S_OK); // Changing targets does not create a new draw failure.
   dither.Value = 0;
   CHECK(t.pfnSetRenderState(dev,&dither)==S_OK && draw()==S_OK);
   dither.Value = 1;
   CHECK(t.pfnSetRenderState(dev,&dither)==D3DERR_NOTAVAILABLE && draw()==S_OK);
}

// What the GPU reads for draws from the rings, and that nothing writes there
// again before a discard.
struct RingReads {
   struct Read { Resource *buffer; size_t at; std::vector<BYTE> bytes; };
   std::vector<Read> kept;
   std::array<std::vector<BYTE>, 2> inputs; // Of the last draw, by location.
   UINT draws = 0, instances = 0, topology = 0;
   size_t vertexEnd = SIZE_MAX, indexEnd = SIZE_MAX; // What the rings are filled to.

   void keep(Resource *buffer, size_t first, size_t end, size_t &filled)
   {
      if (buffer->usage != D3D10_DDI_USAGE_DYNAMIC) return;
      filled = end;
      const auto &memory = nativeIo->memory.at(buffer);
      kept.push_back({buffer, first, {memory.begin() + first, memory.begin() + end}});
   }
   void discarded(Resource *buffer)
   {
      const auto &memory = nativeIo->memory.at(buffer);
      for (const auto &read : kept)
         CHECK(read.buffer != buffer || std::equal(read.bytes.begin(), read.bytes.end(), memory.begin() + read.at));
      kept.erase(std::remove_if(kept.begin(), kept.end(), [&](const Read &read) { return read.buffer == buffer; }), kept.end());
   }
   void draw(const Device *d, UINT count, UINT start, INT base, bool indexed, UINT number)
   {
      const auto &layout = *d->inputLayout;
      std::vector<int64_t> vertices(count);
      for (UINT i = 0; i < count; ++i) vertices[i] = int64_t(start) + i;
      if (indexed) {
         const UINT size = d->indexFormat == DXGI_FORMAT_R32_UINT ? 4 : 2;
         const size_t at = d->indexOffset + size_t(start) * size;
         const auto &memory = nativeIo->memory.at(d->indexBuffer);
         CHECK(at + size_t(count) * size <= memory.size());
         for (UINT i = 0; i < count; ++i) {
            UINT value = 0;
            std::memcpy(&value, memory.data() + at + size_t(i) * size, size);
            vertices[i] = int64_t(value) + base;
         }
         keep(d->indexBuffer, at, at + size_t(count) * size, indexEnd);
      }
      for (auto &input : inputs) input.clear();
      for (UINT element = 0; element < layout.count; ++element) {
         const auto &e = layout.elements[element];
         const auto &vb = d->vb[e.InputSlot];
         const UINT bytes = e.Format == DXGI_FORMAT_B8G8R8A8_UNORM ? 4 : 12;
         auto &out = inputs.at(e.InputRegister);
         if (!vb.buffer) { out.assign(size_t(count) * bytes, 0); continue; }
         const auto &memory = nativeIo->memory.at(vb.buffer);
         CHECK(vb.stride <= 2048 && !((vb.offset | vb.stride | e.AlignedByteOffset) & 3)); // The GPU takes no others.
         size_t first = SIZE_MAX, end = 0;
         for (const int64_t vertex : vertices) {
            CHECK(vertex >= 0);
            const size_t at = vb.offset + size_t(vertex) * vb.stride + e.AlignedByteOffset;
            CHECK(at + bytes <= memory.size());
            out.insert(out.end(), memory.begin() + at, memory.begin() + at + bytes);
            first = std::min(first, at); end = std::max(end, at + bytes);
         }
         keep(vb.buffer, first, end, vertexEnd);
      }
      ++draws;
      instances = number;
      topology = UINT(d->topology);
   }
};
RingReads *ringReads;

// Shaders and declarations for draws from memory of the application, and a GPU
// which fetches the vertices.
struct MemoryFixture : NativeFixture {
   // The position alone, also with a texture coordinate or a colour, which the
   // declaration may lack. The last one has registers up to c3, the others c0.
   enum Reads : UINT { Position, Coordinate, Color };
   // Declarations: position first, position at byte 8, a coordinate behind the
   // position, one in the second stream, position far behind.
   enum : UINT { Plain, Shifted, Textured, TwoStreams, Wide, LayoutCount };
   RingReads gpu;
   HANDLE shaders[3]{}, layouts[LayoutCount]{};

   MemoryFixture()
   {
      ringReads = &gpu;
      auto &graphics = legacy.graphics;
      auto &caps = adapter.vk.caps;
      caps.bresenhamLines = caps.geometryShader = caps.depthClamp = caps.instanceDivisor = true;
      graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT start) APIENTRY { ringReads->draw(D(h), count, start, 0, false, 1); };
      graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base) APIENTRY {
         ringReads->draw(D(h), count, start, base, true, 1);
      };
      graphics.pfnDrawIndexedInstanced = [](D3D10DDI_HDEVICE h, UINT count, UINT instances, UINT start, INT base, UINT) APIENTRY {
         ringReads->draw(D(h), count, start, base, true, instances);
      };
      graphics.pfnDynamicIABufferMapDiscard = [](D3D10DDI_HDEVICE h, D3D10DDI_HRESOURCE buffer, UINT sub, D3D10_DDI_MAP mode, UINT flags,
                                                 D3D10DDI_MAPPED_SUBRESOURCE *out) APIENTRY {
         ringReads->discarded(R(buffer));
         cpu_map(h, buffer, sub, mode, flags, out);
      };
      const std::vector<UINT> codes[]{
         {0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x03000005, 0xc00f0000, 0x90e40000, 0xa0e40000, 0xffff},
         {0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000005, 0x900f0001,
            0x03000005, 0xc00f0000, 0x90e40000, 0xa0e40000, 0x02000001, 0xe00f0000, 0x90e40001, 0xffff},
         {0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x8000000a, 0x900f0001,
            0x03000005, 0xc00f0000, 0x90e40000, 0xa0e40003, 0x02000001, 0xd00f0000, 0x90e40001, 0xffff}};
      for (UINT i = 0; i < 3; ++i) {
         D3DDDIARG_CREATEVERTEXSHADERFUNC v{UINT(codes[i].size() * 4)};
         CHECK(table.pfnCreateVertexShaderFunc(&legacy, &v, codes[i].data()) == S_OK);
         shaders[i] = v.ShaderHandle;
      }
      const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
      D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
      CHECK(table.pfnCreatePixelShader(&legacy, &p, ps) == S_OK && table.pfnSetPixelShader(&legacy, p.ShaderHandle) == S_OK);
      constexpr BYTE method = D3DDECLMETHOD_DEFAULT, position = D3DDECLUSAGE_POSITION, coordinate = D3DDECLUSAGE_TEXCOORD;
      const std::vector<D3DDDIVERTEXELEMENT> elements[LayoutCount]{
         {{0, 0, D3DDECLTYPE_FLOAT3, method, position, 0}},
         {{0, 8, D3DDECLTYPE_FLOAT3, method, position, 0}},
         {{0, 0, D3DDECLTYPE_FLOAT3, method, position, 0}, {0, 12, D3DDECLTYPE_FLOAT3, method, coordinate, 0}},
         {{0, 0, D3DDECLTYPE_FLOAT3, method, position, 0}, {1, 4, D3DDECLTYPE_FLOAT3, method, coordinate, 0}},
         {{0, 1100, D3DDECLTYPE_FLOAT3, method, position, 0}}};
      for (UINT i = 0; i < LayoutCount; ++i) {
         D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
         decl.NumVertexElements = UINT(elements[i].size());
         CHECK(table.pfnCreateVertexShaderDecl(&legacy, &decl, elements[i].data()) == S_OK);
         layouts[i] = decl.ShaderHandle;
      }
      use(Position, Plain);
   }
   ~MemoryFixture() { ringReads = nullptr; }
   void use(UINT reads, UINT layout)
   {
      CHECK(table.pfnSetVertexShaderFunc(&legacy, shaders[reads]) == S_OK && table.pfnSetVertexShaderDecl(&legacy, layouts[layout]) == S_OK);
   }
   void stream(const void *data, UINT stride, UINT number = 0)
   {
      const D3DDDIARG_SETSTREAMSOURCEUM bind{number, stride};
      CHECK(table.pfnSetStreamSourceUm(&legacy, &bind, data) == S_OK);
   }
   void instances(UINT count)
   {
      const D3DDDIARG_SETSTREAMSOURCEFREQ frequency{0, count > 1 ? D3DSTREAMSOURCE_INDEXEDDATA | count : 1};
      CHECK(table.pfnSetStreamSourceFreq(&legacy, &frequency) == S_OK);
   }
};

// Draws from memory of the application with others in between. Whatever way
// the driver takes, the GPU reads what the memory held at the time of the call,
// with the state of that time, and draws with vertices of one size which
// follow each other share their bindings.
void native_memory_draws(uint32_t seed)
{
   MemoryFixture f;
   auto &gpu = f.gpu;
   auto &t = f.table;
   const HANDLE device = &f.legacy;
   constexpr UINT Position = MemoryFixture::Position, Coordinate = MemoryFixture::Coordinate, Color = MemoryFixture::Color;
   std::mt19937 random(seed);
   const auto pick = [&](UINT n) { return UINT(random() % n); };
   constexpr UINT memoryBytes = 1 << 20, indexBytes = 1 << 16, bufferBytes = 1 << 14;
   std::vector<BYTE> memory(memoryBytes), indexMemory(indexBytes + 1), content(bufferBytes);
   for (auto *bytes : {&memory, &content}) for (BYTE &byte : *bytes) byte = BYTE(random() % unwritten);
   std::vector<uint16_t> numbers(300);
   for (auto &number : numbers) number = uint16_t(pick(100));
   Surface *const buffer = native_buffer(f, content.data(), bufferBytes);
   Surface *const indexBuffer = native_buffer(f, numbers.data(), UINT(numbers.size() * 2), false, 2);

   struct Stream { const BYTE *data; UINT stride; } streams[2]{};
   UINT layout = 0, reads = Position, plainDraws = 0, shared = 0, refused = 0, failures = 0, inPlace = 0, discards = 0;
   float registers[2][16]{}; // Of the vertex and the pixel shader.
   // What the last draw left bound if it came from the ring as elements of an array.
   struct Ring { UINT stride = 0, layout = 0, reads = 0, indexSize = 0; } ring;
   bool settled = false; // The last draw left all of the state as triangles need it.
   const UINT strides[]{12, 16, 20, 24, 28, 32, 36, 40, 48, 52, 64, 13, 22, 100, 0};
   const auto extent = [&](UINT stream) {
      return stream ? 16u : layout == 1 ? 20u : layout == 2 && reads == Coordinate ? 24u : 12u;
   };
   for (UINT step = 0; step < 4000; ++step) {
      // The state of the draw.
      if (!pick(6)) { reads = pick(3); CHECK(t.pfnSetVertexShaderFunc(device, f.shaders[reads]) == S_OK); }
      if (!pick(6)) { layout = pick(4); CHECK(t.pfnSetVertexShaderDecl(device, f.layouts[layout]) == S_OK); }
      if (!pick(4)) { // Also those which the shader does not read until another one does.
         const D3DDDIARG_SETVERTEXSHADERCONST one{pick(4), 1};
         registers[0][4 * one.Register + pick(4)] = float(step);
         CHECK(t.pfnSetVertexShaderConst(device, &one, registers[0] + 4 * one.Register) == S_OK);
      }
      if (!pick(8)) {
         const D3DDDIARG_SETPIXELSHADERCONST one{0, 1};
         registers[1][pick(4)] = float(step);
         CHECK(t.pfnSetPixelShaderConst(device, &one, registers[1]) == S_OK);
      }
      // The draw itself.
      const bool fromBuffer = !pick(8), indexed = pick(5) < 2, instanced = indexed && !pick(20), second = pick(2);
      const D3DPRIMITIVETYPE primitive = !pick(40) ? D3DPT_LINELIST : pick(3) ? D3DPT_TRIANGLELIST : pick(2) ? D3DPT_TRIANGLESTRIP : D3DPT_TRIANGLEFAN;
      const UINT primitives = 1 + (fromBuffer ? pick(30) : pick(8) ? pick(12) : pick(3) ? pick(200) : pick(3000));
      const UINT count = primitive == D3DPT_TRIANGLELIST ? 3 * primitives : primitive == D3DPT_LINELIST ? 2 * primitives : primitives + 2;
      const UINT minimum = indexed ? pick(40) : 0, range = indexed ? 3 + pick(pick(10) ? 60 : 1000) : count;
      const UINT firstVertex = fromBuffer || !second ? pick(30) : 0, firstByte = !fromBuffer && second ? pick(500) : 0;
      if (fromBuffer) {
         const UINT stride = 12 + 4 * pick(3) + 8 * (layout == 1) + 12 * (layout == 2);
         for (UINT i = 0; i < 2; ++i) {
            streams[i] = {content.data() + 16 * i, stride + 4 * i};
            const D3DDDIARG_SETSTREAMSOURCE bind{i, buffer, 16 * i, streams[i].stride};
            CHECK(t.pfnSetStreamSource(device, &bind) == S_OK);
         }
         if (indexed) {
            const D3DDDIARG_SETINDICES bind{indexBuffer, 2};
            CHECK(t.pfnSetIndices(device, &bind) == S_OK);
         }
      } else {
         const UINT sizes = !pick(4) ? UINT(std::size(strides)) : 4;
         for (UINT i = 0; i < 2; ++i) {
            const bool known = streams[i].data >= memory.data() && streams[i].data < memory.data() + memory.size();
            if (known && pick(3)) continue; // The next draw may use the same memory with other contents.
            streams[i] = {memory.data() + pick(5000), strides[pick(sizes)]};
            f.stream(streams[i].data, streams[i].stride, i);
         }
      }
      const BYTE *const memoryEnd = fromBuffer ? content.data() + content.size() : memory.data() + memory.size();
      const bool twoStreams = layout == 3 && reads == Coordinate;
      bool possible = true;
      for (UINT i = 0; i <= UINT(twoStreams); ++i) {
         if (!fromBuffer || indexed) // Indices of the buffer are below 100.
            possible &= uint64_t(firstVertex + minimum + range + 100) * streams[i].stride + firstByte + 100 <= uint64_t(memoryEnd - streams[i].data);
         else
            possible &= uint64_t(firstVertex + range) * streams[i].stride + 100 <= uint64_t(memoryEnd - streams[i].data);
      }
      if (!possible) continue;
      if (instanced) f.instances(3);
      const UINT indexSize = fromBuffer || pick(4) ? 2 : 4, startIndex = pick(20), skew = pick(4) ? 0 : pick(2);
      std::vector<UINT> vertices(count);
      bool valid = true;
      BYTE *const indexData = indexMemory.data() + skew;
      if (indexed && fromBuffer) {
         if (startIndex + count > numbers.size()) { if (instanced) f.instances(1); continue; }
         for (UINT i = 0; i < count; ++i) vertices[i] = numbers[startIndex + i];
      } else if (indexed) {
         const UINT used = pick(8) ? range : 1 + pick(2), above = pick(range - used + 1); // Also no more than one or two vertices.
         for (UINT i = 0; i < count; ++i) vertices[i] = minimum + above + (pick(3) ? std::min(i, used - 1) : pick(used));
         if (!pick(20)) {
            valid = false;
            vertices[pick(count)] = pick(2) && minimum ? minimum - 1 : minimum + range;
         }
         for (UINT i = 0; i < count; ++i) std::memcpy(indexData + size_t(startIndex + i) * indexSize, &vertices[i], indexSize);
      } else {
         for (UINT i = 0; i < count; ++i) vertices[i] = i;
      }
      std::array<std::vector<BYTE>, 2> expected;
      for (UINT input = 0; input < (reads ? 2u : 1u); ++input) {
         const UINT stream = input && twoStreams, offset = input ? (twoStreams ? 4 : 12) : layout == 1 ? 8 : 0;
         const UINT bytes = input && reads == Color ? 4 : 12;
         for (const UINT vertex : vertices) {
            const BYTE *from = streams[stream].data + uint64_t(firstVertex + vertex) * streams[stream].stride + (stream ? 0 : firstByte) + offset;
            if (input && (reads == Color || layout < 2)) expected[input].insert(expected[input].end(), bytes, reads == Color ? 0xff : 0);
            else if (valid) expected[input].insert(expected[input].end(), from, from + bytes);
         }
      }
      bool strideRefused = false;
      for (UINT i = 0; i <= UINT(twoStreams); ++i) strideRefused |= streams[i].stride && streams[i].stride < extent(i);
      const bool failVertices = !pick(60), failIndices = !pick(60);
      f.io.failVertexMap = failVertices; f.io.failIndexMap = failIndices;
      f.device.dirty = 0;
      const UINT before = gpu.draws, discarded = f.io.vertexDiscards + f.io.indexDiscards;
      // Whether the rings have room in any case.
      constexpr size_t ringBytes = 2 << 20;
      const bool room = gpu.vertexEnd < ringBytes && gpu.vertexEnd + size_t(range + 2) * streams[0].stride + 64 <= ringBytes &&
         (!indexed || (gpu.indexEnd < ringBytes && gpu.indexEnd + size_t(count) * indexSize + 32 <= ringBytes));
      HRESULT hr;
      if (indexed && !fromBuffer && second) {
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 args{primitive, INT(firstByte), minimum, range, startIndex * indexSize, primitives};
         hr = t.pfnDrawIndexedPrimitive2(device, &args, indexSize, indexData, nullptr);
      } else if (indexed) {
         if (!fromBuffer) CHECK(t.pfnSetIndicesUm(device, indexSize, indexData) == S_OK);
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE args{primitive, INT(firstVertex), fromBuffer ? 0 : minimum, fromBuffer ? 100 : range, startIndex, primitives};
         hr = t.pfnDrawIndexedPrimitive(device, &args);
      } else if (!fromBuffer && second) {
         const D3DDDIARG_DRAWPRIMITIVE2 args{primitive, firstByte, primitives};
         hr = t.pfnDrawPrimitive2(device, &args);
      } else {
         const D3DDDIARG_DRAWPRIMITIVE args{primitive, firstVertex, primitives};
         hr = t.pfnDrawPrimitive(device, &args, nullptr);
      }
      const bool failed = (failVertices && !f.io.failVertexMap) || (failIndices && !f.io.failIndexMap);
      f.io.failVertexMap = f.io.failIndexMap = false;
      const bool discard = f.io.vertexDiscards + f.io.indexDiscards != discarded;
      discards += discard;
      if (instanced) f.instances(1);
      if (!valid || strideRefused || failed) {
         CHECK(gpu.draws == before && (failed ? hr == E_OUTOFMEMORY : hr == (strideRefused ? D3DERR_INVALIDCALL : E_INVALIDARG)));
         ++(failed ? failures : refused);
         if (failed) ring = {};
         settled &= !failed && !instanced && primitive != D3DPT_LINELIST;
         if (indexed && !fromBuffer && gpu.indexEnd < ringBytes) gpu.indexEnd += size_t(count) * indexSize + 16;
         continue;
      }
      CHECK(hr == S_OK && gpu.draws == before + 1 && gpu.instances == (instanced ? 3u : 1u));
      CHECK(gpu.inputs == expected && (primitive == D3DPT_LINELIST || gpu.topology == UINT(primitive)));
      for (const UINT stage : {STAGE_VS, STAGE_PS})
         CHECK(!std::memcmp(f.io.memory.at(f.device.stage[stage].cb[UINT(ShaderBuffer::Float)]).data(), registers[stage == STAGE_PS],
                            stage == STAGE_VS && reads == Color ? 64 : 16));
      ++(fromBuffer ? inPlace : plainDraws);
      // Which of them have to share the bindings of the ring.
      const UINT stride = streams[0].stride;
      const bool array = !fromBuffer && !twoStreams && !instanced && primitive != D3DPT_LINELIST && !(stride & 3) && stride &&
         stride <= 2 * extent(0) && uint64_t(range) * stride <= 64 * 1024 && (!indexed || primitive != D3DPT_TRIANGLESTRIP);
      const bool complete = !std::exchange(settled, !instanced && primitive != D3DPT_LINELIST);
      if (!array || complete || !room) { ring = {}; continue; }
      if (!discard && ring.stride == stride && ring.layout == layout && ring.reads == reads && (!indexed || ring.indexSize == indexSize)) {
         CHECK(!(f.device.dirty & (DIRTY_VERTEX_BUFFERS | DIRTY_VERTEX_INPUT | DIRTY_INDEX_BUFFER)));
         ++shared;
      }
      ring = discard ? Ring{} : Ring{stride, layout, reads, indexed ? indexSize : ring.indexSize};
      // The memory belongs to the application again.
      for (UINT i = 0; i < 20; ++i) memory[pick(20000)] = BYTE(random() % unwritten);
   }
   for (Resource *kept : {gpu.kept.empty() ? nullptr : gpu.kept.front().buffer, gpu.kept.empty() ? nullptr : gpu.kept.back().buffer})
      if (kept) gpu.discarded(kept);
   std::printf("PASS: seed %u: %u draws from memory, %u with the bindings of the draw before, %u from buffers in between, %u refused, "
               "%u failed, %u discards\n", seed, plainDraws, shared, inPlace, refused, failures, discards);
   CHECK(plainDraws > 2000 && shared > 300 && refused > 100 && failures > 20 && inPlace > 200 && discards > 2);
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK && t.pfnDestroyResource(device, indexBuffer) == S_OK);
}

// At the limits the short way for draws from memory and the general one answer
// alike, and neither touches more of the memory than the draw needs: the pages
// around it are out of bounds.
void native_memory_limits()
{
   MemoryFixture f;
   auto &t = f.table;
   const HANDLE device = &f.legacy;
   SYSTEM_INFO system; GetSystemInfo(&system);
   const size_t page = system.dwPageSize;
   struct Region {
      BYTE *all, *begin, *end;
      explicit Region(size_t page)
      {
         // At the top, for the address of vertex zero is far below that of a
         // vertex with a large index, and must exist with 32 bits as well.
         all = static_cast<BYTE *>(VirtualAlloc(nullptr, 6 * page, MEM_RESERVE | MEM_TOP_DOWN, PAGE_NOACCESS));
         CHECK(all);
         begin = all + page; end = begin + 4 * page;
         CHECK(VirtualAlloc(begin, 4 * page, MEM_COMMIT, PAGE_READWRITE) == begin);
      }
      ~Region() { VirtualFree(all, 0, MEM_RELEASE); }
   } memory(page), indexMemory(page);
   for (size_t i = 0; i < 4 * page; ++i) memory.begin[i] = BYTE(i * 37 % unwritten);

   // Draws after one which leaves nothing to hand over but its own bindings,
   // then with all state to hand over again, which is the general way.
   const float usual[9]{};
   const BYTE constant[1200]{};
   UINT compared = 0;
   const auto alike = [&](HRESULT expected, UINT count, auto &&draw) {
      std::array<std::vector<BYTE>, 2> inputs[2];
      for (UINT general = 0; general < 2; ++general) {
         f.stream(constant, 0);
         const D3DDDIARG_DRAWPRIMITIVE plain{D3DPT_TRIANGLELIST, 0, 1};
         CHECK(t.pfnDrawPrimitive(device, &plain, nullptr) == S_OK);
         const UINT before = f.gpu.draws;
         f.gpu.inputs = {};
         CHECK(draw(general != 0) == expected && f.gpu.draws == before + count);
         inputs[general] = f.gpu.inputs;
      }
      CHECK(inputs[0] == inputs[1] && (count || inputs[0][0].empty()));
      ++compared;
   };
   const auto complete = [&](bool general) { if (general) f.legacy.stale = STALE_ALL; };
   const auto plain_draw = [&](const void *data, UINT stride, D3DPRIMITIVETYPE primitive, UINT primitives, UINT first, UINT bytes, bool offset) {
      return [=, &f, &t](bool general) {
         f.stream(data, stride);
         complete(general);
         const D3DDDIARG_DRAWPRIMITIVE one{primitive, first, primitives};
         const D3DDDIARG_DRAWPRIMITIVE2 two{primitive, bytes, primitives};
         return offset ? t.pfnDrawPrimitive2(device, &two) : t.pfnDrawPrimitive(device, &one, nullptr);
      };
   };
   const auto indexed_draw = [&](const void *data, UINT stride, D3DPRIMITIVETYPE primitive, UINT primitives, INT base, UINT minimum, UINT range,
                                 const void *indices, UINT size, UINT start, bool offset) {
      return [=, &f, &t](bool general) {
         f.stream(data, stride);
         if (!offset) CHECK(t.pfnSetIndicesUm(device, size, indices) == S_OK);
         complete(general);
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE one{primitive, base, minimum, range, start, primitives};
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 two{primitive, base, minimum, range, start, primitives};
         return offset ? t.pfnDrawIndexedPrimitive2(device, &two, size, indices, nullptr) : t.pfnDrawIndexedPrimitive(device, &one);
      };
   };
   const auto at = [](const void *address, int64_t bytes) { // Also outside of the memory.
      return reinterpret_cast<const void *>(reinterpret_cast<uintptr_t>(address) + uintptr_t(bytes));
   };

   for (const UINT layout : {MemoryFixture::Plain, MemoryFixture::Shifted}) {
      f.use(MemoryFixture::Position, layout);
      const UINT extent = layout == MemoryFixture::Plain ? 12 : 20;
      for (const UINT stride : {20u, 24u, 28u, 40u}) for (const UINT primitives : {1u, 2u, 7u, 17u, 100u}) {
         const UINT count = 3 * primitives, bytes = (count - 1) * stride + extent;
         for (const void *data : {static_cast<const void *>(memory.begin), at(memory.end, -int64_t(bytes))}) {
            alike(S_OK, 1, plain_draw(data, stride, D3DPT_TRIANGLELIST, primitives, 0, 0, false));
            alike(S_OK, 1, plain_draw(at(data, -5 * int64_t(stride)), stride, D3DPT_TRIANGLELIST, primitives, 5, 0, false));
            alike(S_OK, 1, plain_draw(at(data, -70), stride, D3DPT_TRIANGLELIST, primitives, 0, 70, true));
            alike(S_OK, 1, plain_draw(data, stride, D3DPT_TRIANGLESTRIP, count - 2, 0, 0, false));
            // The indices refer to some vertices in the middle of their range
            // only and end where their memory does.
            for (const UINT size : {2u, 4u}) {
               constexpr UINT minimum = 100, below = 9;
               BYTE *const indices = indexMemory.end - count * size;
               for (UINT i = 0; i < count; ++i) { const UINT value = minimum + below + i; std::memcpy(indices + i * size, &value, size); }
               const auto *zero = at(data, -int64_t(minimum + below) * stride);
               const UINT range = below + count + 11;
               alike(S_OK, 1, indexed_draw(zero, stride, D3DPT_TRIANGLELIST, primitives, 0, minimum, range, indices, size, 0, false));
               alike(S_OK, 1, indexed_draw(at(zero, -3 * int64_t(stride)), stride, D3DPT_TRIANGLELIST, primitives, 3, minimum, range,
                                           at(indices, -int64_t(8 * size)), size, 8, false));
               alike(S_OK, 1, indexed_draw(at(zero, 3 * int64_t(stride)), stride, D3DPT_TRIANGLEFAN, count - 2, -3, minimum, range, indices, size, 0, false));
               alike(S_OK, 1, indexed_draw(at(zero, -50), stride, D3DPT_TRIANGLELIST, primitives, 50, minimum, range,
                                           at(indices, -40), size, 40, true));
               alike(S_OK, 1, indexed_draw(at(zero, 50), stride, D3DPT_TRIANGLELIST, primitives, -50, minimum, range, indices, size, 0, true));
               // One more or less is not in the range.
               alike(E_INVALIDARG, 0, indexed_draw(zero, stride, D3DPT_TRIANGLELIST, primitives, 0, minimum + below + 1, range, indices, size, 0, false));
               alike(E_INVALIDARG, 0, indexed_draw(zero, stride, D3DPT_TRIANGLELIST, primitives, 0, minimum, below + count - 1, indices, size, 0, false));
               alike(S_OK, 1, indexed_draw(zero, stride, D3DPT_TRIANGLELIST, primitives, 0, minimum + below, count, indices, size, 0, false));
            }
         }
      }
   }

   // Addresses which do not exist.
   f.use(MemoryFixture::Position, MemoryFixture::Plain);
   const auto *last = reinterpret_cast<const BYTE *>(UINTPTR_MAX);
   uint16_t few[]{0, 1, 2};
   alike(E_INVALIDARG, 0, plain_draw(last - 34, 12, D3DPT_TRIANGLELIST, 1, 0, 0, false));
   alike(E_INVALIDARG, 0, plain_draw(last - 11, 12, D3DPT_TRIANGLELIST, 1, 1, 0, false));
   alike(E_INVALIDARG, 0, plain_draw(last - 100, 12, D3DPT_TRIANGLELIST, 1, 0, 101, true));
   alike(E_INVALIDARG, 0, plain_draw(last - 100, 12, D3DPT_TRIANGLELIST, 1, 0, 66, true));
   alike(E_INVALIDARG, 0, indexed_draw(last - 34, 12, D3DPT_TRIANGLELIST, 1, 0, 0, 3, few, 2, 0, false));
   alike(E_INVALIDARG, 0, indexed_draw(last - 100, 12, D3DPT_TRIANGLELIST, 1, 9, 0, 3, few, 2, 0, false));
   for (const bool offset : {false, true}) {
      alike(E_INVALIDARG, 0, indexed_draw(usual, 12, D3DPT_TRIANGLELIST, 1, 0, 0, 3, last - 4, 2, 0, offset));
      alike(E_INVALIDARG, 0, indexed_draw(usual, 12, D3DPT_TRIANGLELIST, 1, 0, 0, 3, last - 3, 2, 4, offset));
   }
   alike(E_INVALIDARG, 0, indexed_draw(usual, 12, D3DPT_TRIANGLELIST, 1, 0, 0, 3, nullptr, 2, 0, true));
   alike(E_INVALIDARG, 0, indexed_draw(usual, 12, D3DPT_TRIANGLELIST, 1, 0, 0, 3, nullptr, 2, 4, true));
   const UINT zeros[6]{};
   for (const UINT size : {0u, 1u, 3u, 8u}) for (const void *indices : {static_cast<const void *>(few), static_cast<const void *>(zeros)})
      alike(E_INVALIDARG, 0, indexed_draw(usual, 12, D3DPT_TRIANGLELIST, 1, 0, 0, 3, indices, size, 0, true));
   alike(D3DERR_INVALIDCALL, 0, plain_draw(nullptr, 12, D3DPT_TRIANGLELIST, 1, 0, 0, false));
   alike(D3DERR_INVALIDCALL, 0, plain_draw(usual, 8, D3DPT_TRIANGLELIST, 1, 0, 0, false));

   // Numbers.
   for (const bool offset : {false, true}) {
      alike(S_OK, 0, plain_draw(usual, 12, D3DPT_TRIANGLELIST, 0, 0, 0, offset));
      alike(S_OK, 0, indexed_draw(usual, 12, D3DPT_TRIANGLELIST, 0, 0, 0, 3, few, 2, 0, offset));
      for (const UINT many : {max_primitives + 1, UINT_MAX / 3 + 2, UINT_MAX}) {
         alike(D3DERR_INVALIDCALL, 0, plain_draw(usual, 12, D3DPT_TRIANGLELIST, many, 0, 0, offset));
         alike(D3DERR_INVALIDCALL, 0, indexed_draw(usual, 12, D3DPT_TRIANGLELIST, many, 0, 0, 3, few, 2, 0, offset));
      }
      for (const UINT kind : {0u, 7u, UINT_MAX}) {
         alike(D3DERR_NOTAVAILABLE, 0, plain_draw(usual, 12, D3DPRIMITIVETYPE(kind), 1, 0, 0, offset));
         alike(D3DERR_NOTAVAILABLE, 0, indexed_draw(usual, 12, D3DPRIMITIVETYPE(kind), 1, 0, 0, 3, few, 2, 0, offset));
      }
      const struct { UINT minimum, range; } windows[]{{0, 0}, {0, max_vertex_index + 2}, {0, UINT_MAX}, {max_vertex_index + 1, 1}, {max_vertex_index, 2},
                                                       {max_vertex_index - 1, 3}, {UINT_MAX, 1}, {UINT_MAX, 4}, {3, UINT_MAX - 1}};
      for (const auto &window : windows)
         for (const UINT back : {0u, window.minimum, window.minimum + window.range - 1}) {
            const UINT inside[]{back, back, back};
            const auto *data = at(memory.begin, -12 * int64_t(back));
            alike(E_INVALIDARG, 0, indexed_draw(usual, 12, D3DPT_TRIANGLELIST, 1, 0, window.minimum, window.range, few, 2, 0, offset));
            alike(E_INVALIDARG, 0, indexed_draw(data, 12, D3DPT_TRIANGLELIST, 1, 0, window.minimum, window.range, inside, 4, 0, offset));
         }
   }
   // The largest index of 16 bits is an ordinary one in lists and fans, a
   // vertex far behind may be the only one.
   uint16_t high[]{65533, 65534, 65535};
   for (const auto primitive : {D3DPT_TRIANGLELIST, D3DPT_TRIANGLEFAN})
      alike(S_OK, 1, indexed_draw(at(memory.begin, -65533 * 12), 12, primitive, 1, 0, 65533, 3, high, 2, 0, false));
   alike(S_OK, 1, indexed_draw(at(memory.begin, -65533 * 12), 12, D3DPT_TRIANGLESTRIP, 1, 0, 65533, 3, high, 2, 0, false));
   const UINT same[]{max_vertex_index, max_vertex_index, max_vertex_index};
   alike(S_OK, 1, indexed_draw(at(memory.end, -int64_t(max_vertex_index) * 12 - 12), 12, D3DPT_TRIANGLELIST, 1, 0, max_vertex_index, 1, same, 4, 0, false));

   // Vertices larger than the GPU takes, more than one stream.
   f.use(MemoryFixture::Position, MemoryFixture::Wide);
   for (const UINT stride : {1112u, 2044u, 2048u, 2052u, 2224u, 2228u, 5000u})
      for (const void *data : {static_cast<const void *>(memory.begin), at(memory.end, -int64_t(2 * stride + 1112))}) {
         alike(S_OK, 1, plain_draw(data, stride, D3DPT_TRIANGLELIST, 1, 0, 0, false));
         alike(S_OK, 1, indexed_draw(data, stride, D3DPT_TRIANGLELIST, 1, 0, 0, 3, few, 2, 0, false));
      }
   f.stream(at(memory.end, -48), 16, 1);
   f.use(MemoryFixture::Coordinate, MemoryFixture::TwoStreams);
   alike(S_OK, 1, plain_draw(memory.begin, 16, D3DPT_TRIANGLELIST, 1, 0, 0, false));
   alike(S_OK, 1, indexed_draw(memory.begin, 16, D3DPT_TRIANGLELIST, 1, 0, 0, 3, few, 2, 0, false));

   // Instances, which only indexed draws can have. Two draws with one setting.
   f.use(MemoryFixture::Position, MemoryFixture::Plain);
   f.stream(memory.begin, 16);
   CHECK(t.pfnSetIndicesUm(device, 2, few) == S_OK);
   f.instances(3);
   for (UINT i = 0; i < 3; ++i) {
      const D3DDDIARG_DRAWINDEXEDPRIMITIVE draw{D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1};
      CHECK(t.pfnDrawIndexedPrimitive(device, &draw) == S_OK && f.gpu.instances == 3);
      const D3DDDIARG_DRAWPRIMITIVE refused{D3DPT_TRIANGLELIST, 0, 1};
      if (i) CHECK(t.pfnDrawPrimitive(device, &refused, nullptr) == D3DERR_NOTAVAILABLE);
   }
   f.instances(1);
   alike(S_OK, 1, indexed_draw(memory.begin, 16, D3DPT_TRIANGLELIST, 1, 0, 0, 3, few, 2, 0, false));
   CHECK(f.gpu.instances == 1);

   // A buffer in the stream is where the vertices come from, not what the
   // stream held before.
   const float other[9]{9, 8, 7, 6, 5, 4, 3, 2, 1};
   Surface *const buffer = native_buffer(f, other, sizeof(other));
   alike(S_OK, 1, [&](bool general) {
      f.stream(usual, 12);
      const D3DDDIARG_SETSTREAMSOURCE bind{0, buffer, 0, 12};
      CHECK(t.pfnSetStreamSource(device, &bind) == S_OK);
      complete(general);
      const D3DDDIARG_DRAWPRIMITIVE2 draw{D3DPT_TRIANGLELIST, 0, 1};
      const HRESULT hr = t.pfnDrawPrimitive2(device, &draw);
      CHECK(f.gpu.inputs[0].size() == sizeof(other) && !std::memcmp(f.gpu.inputs[0].data(), other, sizeof(other)));
      return hr;
   });
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK);
   std::printf("PASS: %u draws from memory at the limits have the same results in both ways\n", compared);
}

// Draws from memory fill the rings to the last byte and never go beyond it.
void native_memory_rings()
{
   MemoryFixture f;
   auto &t = f.table;
   const HANDLE device = &f.legacy;
   constexpr UINT ringBytes = 2 << 20, stride = 16, most = 3000;
   std::vector<BYTE> memory(size_t(most + 1) * stride);
   std::mt19937 random(5);
   for (BYTE &byte : memory) byte = BYTE(random() % unwritten);
   std::vector<uint16_t> indices(ringBytes / 64 + 8);
   for (auto &index : indices) index = uint16_t(random() % 3);
   f.stream(memory.data(), stride);

   const auto read = [&](UINT vertices) { return std::vector<BYTE>(memory.begin() + vertices * stride, memory.begin() + vertices * stride + 12); };
   const auto plain = [&](UINT count) {
      const D3DDDIARG_DRAWPRIMITIVE draw{D3DPT_TRIANGLESTRIP, 0, count - 2};
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.gpu.inputs[0].size() == size_t(count) * 12);
      for (UINT i = 0; i < count; ++i) CHECK(!std::memcmp(f.gpu.inputs[0].data() + 12 * i, read(i).data(), 12));
   };
   const auto indexed = [&](UINT count, UINT size) {
      std::vector<UINT> wide;
      if (size == 4) wide.assign(indices.begin(), indices.begin() + count);
      const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 draw{D3DPT_TRIANGLEFAN, 0, 0, 3, 0, count - 2};
      CHECK(t.pfnDrawIndexedPrimitive2(device, &draw, size, size == 4 ? static_cast<const void *>(wide.data()) : indices.data(), nullptr) == S_OK);
      CHECK(f.gpu.inputs[0].size() == size_t(count) * 12);
      for (UINT i = 0; i < count; ++i) CHECK(!std::memcmp(f.gpu.inputs[0].data() + 12 * i, read(indices[i]).data(), 12));
   };
   const auto room = [](size_t filled) { return ringBytes - UINT((filled + 15) & ~size_t(15)); };

   UINT discards = 1;
   plain(3);
   for (const UINT more : {0u, 1u, 0u, 2u}) {
      while (room(f.gpu.vertexEnd) > most * stride) plain(most - 10);
      plain(room(f.gpu.vertexEnd) / stride + more);
      // One vertex more goes the general way, which packs them.
      CHECK(f.io.vertexDiscards == discards && f.device.vb[0].stride == (more ? 12 : stride) && (more || room(f.gpu.vertexEnd) == 0));
      if (more) continue;
      plain(3); // Nothing is left.
      CHECK(f.io.vertexDiscards == ++discards);
   }
   discards = f.io.indexDiscards + 1;
   indexed(3, 2);
   CHECK(f.io.indexDiscards == discards);
   const UINT large = UINT(indices.size()) - 8; // Bytes of 16 bits each.
   for (const UINT size : {2u, 4u, 2u, 4u}) for (const UINT more : {0u, 1u}) {
      while (room(f.gpu.indexEnd) > large * size) indexed(large - 16, size);
      const UINT vertices = f.io.vertexDiscards;
      indexed(room(f.gpu.indexEnd) / size + more, size);
      discards += more;
      CHECK(f.io.indexDiscards == discards && (more || room(f.gpu.indexEnd) == 0) && f.io.vertexDiscards == vertices);
      if (more) continue;
      indexed(3, size);
      CHECK(f.io.indexDiscards == ++discards);
   }
   std::printf("PASS: %u draws from memory end where the rings do\n", f.gpu.draws);
}

// What cannot be had for a draw from memory leaves out this draw alone.
void native_memory_failures()
{
   const float vertices[]{1, 2, 3, 4, 5, 6, 7, 8, 9};
   const uint16_t indices[]{2, 0, 1};
   // In this version all inputs have to be there.
   const UINT plain[]{0xfffe0101, 31, 0x80000000, 0x900f0000, 1, 0xc00f0000, 0x90e40000, 0xffff};
   const UINT colored[]{0xfffe0101, 31, 0x80000000, 0x900f0000, 31, 0x8000000a, 0x900f0001,
      1, 0xc00f0000, 0x90e40000, 1, 0xd00f0000, 0x90e40001, 0xffff};
   for (UINT entry = 0; entry < 4; ++entry) {
      MemoryFixture f;
      auto &t = f.table;
      const HANDLE device = &f.legacy;
      f.stream(vertices, 12);
      CHECK(t.pfnSetIndicesUm(device, 2, indices) == S_OK);
      const auto draw = [&] {
         const D3DDDIARG_DRAWPRIMITIVE one{D3DPT_TRIANGLELIST, 0, 1};
         const D3DDDIARG_DRAWPRIMITIVE2 two{D3DPT_TRIANGLELIST, 0, 1};
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE three{D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1};
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 four{D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1};
         return entry == 0 ? t.pfnDrawPrimitive(device, &one, nullptr) : entry == 1 ? t.pfnDrawPrimitive2(device, &two) :
            entry == 2 ? t.pfnDrawIndexedPrimitive(device, &three) : t.pfnDrawIndexedPrimitive2(device, &four, 2, indices, nullptr);
      };
      const auto drawn = [&] {
         const UINT before = f.gpu.draws;
         CHECK(draw() == S_OK && f.gpu.draws == before + 1 && f.gpu.inputs[0].size() == sizeof(vertices));
         for (UINT i = 0; i < 3; ++i) CHECK(!std::memcmp(f.gpu.inputs[0].data() + 12 * i, vertices + 3 * (entry < 2 ? i : indices[i]), 12));
      };
      const auto refused = [&](HRESULT expected) { // Where the short way begins.
         const UINT before = f.gpu.draws;
         CHECK(f.legacy.stale && !(f.legacy.stale & ~(STALE_PARTS | STALE_SHADERS)));
         CHECK(draw() == expected && f.gpu.draws == before);
      };
      // A vertex shader which the declaration does not suit.
      D3DDDIARG_CREATEVERTEXSHADERFUNC first{sizeof(plain)}, second{sizeof(colored)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &first, plain) == S_OK && t.pfnCreateVertexShaderFunc(device, &second, colored) == S_OK);
      CHECK(t.pfnSetVertexShaderFunc(device, first.ShaderHandle) == S_OK);
      drawn();
      CHECK(t.pfnSetVertexShaderFunc(device, second.ShaderHandle) == S_OK);
      refused(D3DERR_INVALIDCALL);
      CHECK(f.legacy.stale == STALE_ALL);
      f.use(MemoryFixture::Position, MemoryFixture::Plain);
      drawn();
      // The white colour of vertices without one, which has a buffer from then on.
      f.use(MemoryFixture::Color, MemoryFixture::Plain);
      f.io.failBufferCreate = true;
      refused(E_OUTOFMEMORY);
      CHECK(!f.io.failBufferCreate);
      drawn();
      CHECK(f.gpu.inputs[1] == std::vector<BYTE>(12, 0xff));
      // Registers.
      const float values[4]{float(entry), 1, 2, 3};
      const D3DDDIARG_SETVERTEXSHADERCONST registers{3, 1};
      CHECK(t.pfnSetVertexShaderConst(device, &registers, values) == S_OK);
      f.io.failConstantMap = true;
      refused(E_OUTOFMEMORY);
      CHECK(!f.io.failConstantMap && f.legacy.stale == STALE_ALL);
      drawn();
      CHECK(!std::memcmp(f.io.memory.at(f.device.stage[STAGE_VS].cb[UINT(ShaderBuffer::Float)]).data() + 48, values, sizeof(values)));
   }
}

// A draw from the application's own buffers which fails on the way, because
// the driver cannot supply what they lack, or at its end.
void native_failed_draws()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   static HRESULT outcome;
   outcome = S_OK;
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE, UINT, UINT) APIENTRY {
      ++nativeIo->draws;
      nativeIo->owner->error = outcome;
   };
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x8000000a, 0x900f0001,
      0x02000001, 0xc00f0000, 0x90e40000, 0x02000001, 0xd00f0000, 0x90e40001, 0xffff};
   const UINT ps[]{0xffff0200, 0x0200001f, 0x80000000, 0x900f0000, 0x02000001, 0x800f0800, 0x90e40000, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK);
   CHECK(t.pfnCreatePixelShader(device, &p, ps) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT elements[]{{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
      {0, 12, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL colored{}, plain{};
   colored.NumVertexElements = 2;
   plain.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &colored, elements) == S_OK && t.pfnCreateVertexShaderDecl(device, &plain, elements) == S_OK);
   const BYTE data[48]{};
   auto *buffer = native_buffer(f, data, sizeof(data));
   const D3DDDIARG_SETSTREAMSOURCE stream{0, buffer, 0, 16};
   D3DDDIARG_DRAWPRIMITIVE triangle{};
   triangle.PrimitiveType = D3DPT_TRIANGLELIST;
   triangle.PrimitiveCount = 1;
   const auto draw = [&] { return t.pfnDrawPrimitive(device, &triangle, nullptr); };
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK && t.pfnSetVertexShaderDecl(device, colored.ShaderHandle) == S_OK);
   CHECK(draw() == S_OK && draw() == S_OK && f.io.draws == 2 && !f.io.vertexMaps);
   CHECK(t.pfnSetVertexShaderDecl(device, plain.ShaderHandle) == S_OK);
   f.io.failBufferCreate = true;
   CHECK(draw() == E_OUTOFMEMORY && !f.io.failBufferCreate && f.io.draws == 2);
   CHECK(draw() == S_OK && white_diffuse_capacity(&f.legacy) == sizeof(DWORD) && f.io.draws == 3 && !f.io.vertexMaps);
   outcome = E_OUTOFMEMORY;
   CHECK(draw() == E_OUTOFMEMORY && f.io.draws == 4);
   outcome = S_OK;
   CHECK(draw() == S_OK && f.io.draws == 5 && !f.io.vertexMaps);
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK);
}

void native_missing_vertex_inputs()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   static struct {
      UINT realMask, missingMask, stride;
      DXGI_FORMAT formats[16];
   } expected;
   expected = {};
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT count, UINT start) APIENTRY {
      auto *d = D(h);
      CHECK(count == 3 && d->inputLayout);
      CHECK(d->inputLayout->registerMask == (expected.realMask | expected.missingMask));
      UINT realSlots = 0, nullSlots = 0;
      for (UINT i = 0; i < d->inputLayout->count; ++i) {
         const auto &e = d->inputLayout->elements[i];
         const auto &vb = d->vb[e.InputSlot];
         if (expected.missingMask & (1u << e.InputRegister)) {
            CHECK(!vb.buffer && !vb.stride && !vb.offset && !e.AlignedByteOffset);
            CHECK(e.Format == DXGI_FORMAT_R32G32B32_FLOAT);
            nullSlots |= 1u << e.InputSlot;
         } else {
            CHECK(expected.realMask & (1u << e.InputRegister));
            CHECK(stream_offset(vb, 0, start) && nativeIo->memory.count(vb.buffer) && stream_stride(vb, expected.stride));
            CHECK(e.Format == expected.formats[e.InputRegister]);
            realSlots |= 1u << e.InputSlot;
         }
      }
      CHECK(!(realSlots & nullSlots));
      CHECK(nullSlots == (expected.missingMask ? (expected.realMask ? 2u : 1u) : 0u));
      ++nativeIo->draws;
   };
   const auto makeVs = [&](UINT major, bool readNormal, bool onlyNormal = false) {
      const UINT dcl = major == 1 ? 0x1f : 0x0200001f;
      const UINT mov = major == 1 ? 1 : 0x02000001;
      std::vector<UINT> code{0xfffe0000 | (major << 8) | (major == 1 ? 1u : 0u)};
      if (!onlyNormal) code.insert(code.end(), {dcl, 0x80000000, 0x900f0000});
      code.insert(code.end(), {dcl, 0x80000003, onlyNormal ? 0x900f0000u : 0x900f0001u});
      if (major == 3) code.insert(code.end(), {dcl, 0x80000000, 0xe00f0000, dcl, 0x80000005, 0xe00f0001});
      code.insert(code.end(), {mov, major == 3 ? 0xe00f0000u : 0xc00f0000u,
         onlyNormal ? 0xa0e40000u : 0x90e40000u, mov, major == 3 ? 0xe00f0001u : 0xe00f0000u,
         readNormal ? (onlyNormal ? 0x90e40000u : 0x90e40001u) : 0xa0e40000u, 0xffff});
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{UINT(code.size() * 4)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &v, code.data()) == S_OK);
      return v.ShaderHandle;
   };
   const HANDLE vs1 = makeVs(1, true), vs2 = makeVs(2, true), vs3 = makeVs(3, true);
   const HANDLE unused1 = makeVs(1, false), unused2 = makeVs(2, false), allMissing = makeVs(3, true, true);
   const UINT ps[]{0xffff0200, 0x0200001f, 0x80000000, 0xb00f0000,
      0x02000001, 0x800f0800, 0xb0e40000, 0xffff};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreatePixelShader(device, &p, ps) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const float data[3][8]{{-1,-1,0.5f,1, 0,0,1,0}, {1,-1,0.5f,1, 0,1,0,0}, {0,1,0.5f,1, 1,0,0,0}};
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, sizeof(data[0])};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, data) == S_OK);
   const FLOAT constant[]{0, 0, 0.5f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST c{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &c, constant) == S_OK);
   std::vector<HANDLE> declarations;
   const auto makeDecl = [&](BYTE type, bool normal) {
      const D3DDDIVERTEXELEMENT elems[]{{0,0,type,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
         {0,16,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_NORMAL,0}};
      D3DDDIARG_CREATEVERTEXSHADERDECL d{};
      d.NumVertexElements = normal ? 2 : 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &d, elems) == S_OK);
      declarations.push_back(d.ShaderHandle);
      return d.ShaderHandle;
   };
   const HANDLE position = makeDecl(D3DDECLTYPE_FLOAT3, false), complete = makeDecl(D3DDECLTYPE_FLOAT3, true);
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   const auto render = [&]() { return t.pfnDrawPrimitive(device, &draw, nullptr); };
   CHECK(t.pfnSetVertexShaderDecl(device, position) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, vs1) == S_OK && render() == D3DERR_INVALIDCALL && !f.io.draws);
   expected.realMask = 1; expected.missingMask = 2; expected.stride = 12;
   expected.formats[0] = expected.formats[1] = DXGI_FORMAT_R32G32B32_FLOAT;
   CHECK(t.pfnSetVertexShaderFunc(device, vs2) == S_OK && render() == S_OK);
   auto *missingLayout = f.device.inputLayout;
   CHECK(t.pfnSetVertexShaderFunc(device, vs3) == S_OK && render() == S_OK && f.device.inputLayout == missingLayout);
   UINT compiled = creates;
   CHECK(render() == S_OK && creates == compiled && f.device.inputLayout == missingLayout);
   const UINT beforeInvalid = f.io.draws;
   CHECK(t.pfnSetVertexShaderFunc(device, vs1) == S_OK && render() == D3DERR_INVALIDCALL && f.io.draws == beforeInvalid);
   expected.realMask = 3; expected.missingMask = 0; expected.stride = 28;
   CHECK(t.pfnSetVertexShaderDecl(device, complete) == S_OK && render() == S_OK); // Valid VS1.1 + external declaration.
   auto *completeLayout = f.device.inputLayout;
   CHECK(t.pfnSetVertexShaderFunc(device, vs3) == S_OK && render() == S_OK && f.device.inputLayout == completeLayout);
   expected.realMask = 1; expected.stride = 12;
   CHECK(t.pfnSetVertexShaderDecl(device, position) == S_OK && t.pfnSetVertexShaderFunc(device, unused2) == S_OK && render() == S_OK);
   const UINT beforeUnused = f.io.draws;
   CHECK(t.pfnSetVertexShaderFunc(device, unused1) == S_OK && render() == D3DERR_INVALIDCALL && f.io.draws == beforeUnused);
   expected.realMask = 0; expected.missingMask = 1;
   CHECK(t.pfnSetVertexShaderFunc(device, allMissing) == S_OK && render() == S_OK && !f.device.vb[0].buffer);
   expected.realMask = 1; expected.missingMask = 2;
   CHECK(t.pfnSetVertexShaderFunc(device, vs3) == S_OK && render() == S_OK && f.device.vb[0].buffer);
   CHECK(f.device.inputLayout == missingLayout); // Real stream restored after using null slot zero.
   const DXGI_FORMAT formats[]{DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT,
      DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
   compiled = creates;
   for (BYTE components = 1; components <= 4; ++components) {
      const HANDLE d = makeDecl(D3DDECLTYPE_FLOAT1 + components - 1, false);
      expected.formats[0] = formats[components - 1]; expected.stride = components * 4;
      CHECK(t.pfnSetVertexShaderDecl(device, d) == S_OK && render() == S_OK && creates == compiled);
   }
   for (HANDLE d : declarations) CHECK(t.pfnDeleteVertexShaderDecl(device, d) == S_OK);
   CHECK(!f.device.inputLayout && !f.io.samplerCreates); // No default-input GPU allocation or sampler.
}

void native_multiple_streams()
{
   NativeFixture f;
   auto &t = f.table;
   const HANDLE device = &f.legacy;
   static struct {
      std::array<std::array<BYTE,12>,3> position;
      std::array<UINT,3> color;
      UINT stride[2], offset[2];
      UINT layoutCount = 2, inputMask = 3;
      bool indexed = false;
      INT base = 0;
   } expected;
   expected = {};
   static auto verify = +[](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base, bool indexed) {
      auto *d = D(h);
      CHECK(count == 3 && indexed == expected.indexed);
      const int64_t first = indexed ? int64_t(base) - expected.base : int64_t(start);
      CHECK(d->inputLayout && d->inputLayout->count == expected.layoutCount && d->inputLayout->registerMask == expected.inputMask);
      CHECK(d->inputLayout->elements[0].InputSlot == 0 && d->inputLayout->elements[1].InputSlot == 15);
      CHECK(d->inputLayout->elements[0].AlignedByteOffset == 0 && d->inputLayout->elements[1].AlignedByteOffset == 4);
      if (expected.layoutCount == 3) {
         CHECK(d->inputLayout->elements[2].InputSlot == 1 && !d->vb[1].buffer);
         CHECK(d->inputLayout->elements[2].InputRegister == 2);
      }
      CHECK(d->indexBuffer || !indexed);
      for (UINT j = 0; j < 2; ++j) {
         const auto &vb = d->vb[j ? 15 : 0];
         CHECK(vb.buffer && nativeIo->memory.count(vb.buffer));
         CHECK(vb.stride == expected.stride[j] && stream_offset(vb, expected.offset[j], first));
         const auto &bytes = nativeIo->memory.at(vb.buffer);
         for (UINT i = 0; i < 3; ++i) {
            INT vertex = start + i;
            if (indexed) {
               UINT16 index;
               std::memcpy(&index,nativeIo->memory.at(d->indexBuffer).data()+d->indexOffset+2*(start+i),2);
               vertex = INT(index) + base;
            }
            CHECK(vertex >= 0);
            const UINT at = vb.offset + UINT(vertex)*vb.stride + (j ? 4 : 0), size = j ? 4 : 12;
            CHECK(at + size <= bytes.size());
            const void *value = j ? static_cast<const void *>(&expected.color[i]) : expected.position[i].data();
            CHECK(!std::memcmp(bytes.data()+at,value,size));
         }
      }
      ++nativeIo->draws;
      if (indexed) ++nativeIo->indexedDraws;
   };
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY { verify(h,count,start,0,false); };
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h,UINT count,UINT start,INT base) APIENTRY { verify(h,count,start,base,true); };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000005,0x900f0001,
      0x02000001,0xc00f0000,0x90e40000,0x02000001,0xe00f0000,0x90e40001,0xffff};
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0xb00f0000,0x02000001,0x800f0800,0xb0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT elements[]{
      {0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
      {15,4,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0},
      {7,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,1}};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements=2;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,elements)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   std::array<BYTE,128> positions{};
   std::array<BYTE,80> colors{};
   for (UINT i=0;i<6;++i) {
      const FLOAT value[]{FLOAT(i),FLOAT(i)+.25f,FLOAT(i)+.5f};
      const UINT color=0xff102030+i*0x00010101;
      std::memcpy(positions.data()+4+16*i,value,12); std::memcpy(colors.data()+12+12*i,&color,4);
   }
   const auto originalColors=colors;
   auto *position=native_buffer(f,positions.data(),positions.size());
   auto *color=native_buffer(f,colors.data(),colors.size());
   const UINT16 values[]{2,4,3}; auto *index=native_buffer(f,values,sizeof(values),false,2);
   D3DDDIARG_SETSTREAMSOURCE bindPosition{0,position,4,16}, bindColor{15,color,8,12};
   CHECK(t.pfnSetStreamSource(device,&bindPosition)==S_OK && t.pfnSetStreamSource(device,&bindColor)==S_OK);
   D3DDDIARG_SETINDICES bindIndex{}; bindIndex.hIndexBuffer=index; bindIndex.Stride=2;
   CHECK(t.pfnSetIndices(device,&bindIndex)==S_OK);
   const auto expect = [&](std::array<UINT,3> pos,std::array<UINT,3> col,const auto &source) {
      for (UINT i=0;i<3;++i) {
         std::memcpy(expected.position[i].data(),positions.data()+4+16*pos[i],12);
         std::memcpy(&expected.color[i],source.data()+12+12*col[i],4);
      }
   };
   D3DDDIARG_DRAWPRIMITIVE draw{}; draw.PrimitiveType=D3DPT_TRIANGLELIST; draw.PrimitiveCount=1; draw.VStart=1;
   expected.stride[0]=16; expected.stride[1]=12; expected.offset[0]=expected.offset[1]=20;
   expect({1,2,3},{1,2,3},colors);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.io.residentCreates==2 && !f.io.vertexMaps);
   const UINT compiled=creates, updates=f.io.bufferUpdates;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.bufferUpdates==updates && !f.io.vertexMaps);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{}; indexed.PrimitiveType=D3DPT_TRIANGLELIST; indexed.PrimitiveCount=1;
   indexed.BaseVertexIndex=-1; indexed.MinIndex=2; indexed.NumVertices=3;
   expected.indexed=true; expected.base=-2; expect({1,3,2},{1,3,2},colors);
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && f.io.indexedDraws==1 && !f.io.vertexMaps);
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && f.io.indexCreates==1 && f.io.residentCreates==3 && !f.io.vertexMaps);
   expected.indexed=false; expected.base=0;
   bindColor.Stride=0; CHECK(t.pfnSetStreamSource(device,&bindColor)==S_OK);
   expected.stride[1]=0; expected.offset[1]=8; expect({1,2,3},{0,0,0},colors);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && !f.io.vertexMaps);
   D3DDDIARG_SETSTREAMSOURCEUM up{15,12}; CHECK(t.pfnSetStreamSourceUm(device,&up,colors.data()+8)==S_OK);
   expected.stride[1]=8; expected.offset[1]=0; expect({1,2,3},{1,2,3},colors);
   const UINT beforeFailure=f.io.draws; f.io.failVertexMap=true;
   CHECK(!f.io.vertexDiscards && !f.io.noOverwrites);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==E_OUTOFMEMORY && f.io.draws==beforeFailure);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.io.vertexMaps==2);
   CHECK(f.io.vertexDiscards == 2 && !f.io.noOverwrites); // Failed first DISCARD retried.
   colors[12+12*2]^=0xff; expect({1,2,3},{1,2,3},colors);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.io.vertexMaps==3);
   expected.indexed=true; expected.base=-2; expected.stride[0]=16; expected.offset[0]=20; expect({1,3,2},{1,3,2},colors);
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && f.io.vertexMaps==4 && f.io.indexedDraws==3);
   expected.indexed=false; expected.base=0;
   bindColor.Stride=12; CHECK(t.pfnSetStreamSource(device,&bindColor)==S_OK);
   D3DDDIARG_DRAWPRIMITIVE2 draw2{D3DPT_TRIANGLELIST,16,1};
   expected.stride[0]=16; expected.stride[1]=12; expected.offset[0]=20; expected.offset[1]=8;
   expect({1,2,3},{0,1,2},originalColors);
   CHECK(t.pfnDrawPrimitive2(device,&draw2)==S_OK); // Byte offset applies only to stream zero.
   D3DDDIARG_DRAWINDEXEDPRIMITIVE2 indexed2{D3DPT_TRIANGLELIST,-16,2,3,0,1};
   expected.indexed=true; expected.base=-2; expected.stride[0]=16; expected.stride[1]=12; expected.offset[0]=20; expected.offset[1]=32;
   expect({1,3,2},{2,4,3},originalColors);
   CHECK(t.pfnDrawIndexedPrimitive2(device,&indexed2,2,values,nullptr)==S_OK);
   expected.indexed=false; expected.base=0;
   D3DDDIARG_CREATEVERTEXSHADERDECL dead{}; dead.NumVertexElements=3;
   CHECK(t.pfnCreateVertexShaderDecl(device,&dead,elements)==S_OK && t.pfnSetVertexShaderDecl(device,dead.ShaderHandle)==S_OK);
   expected.stride[0]=16; expected.stride[1]=12; expected.offset[0]=expected.offset[1]=20;
   expect({1,2,3},{1,2,3},originalColors);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK); // Unused stream 7 needs no source.
   CHECK(t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   const UINT missingVs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,
      0x0200001f,0x80000005,0x900f0001,0x0200001f,0x80010005,0x900f0002,
      0x02000001,0xc00f0000,0x90e40000,0x03000002,0xe00f0000,0x90e40001,0x90e40002,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC missing{sizeof(missingVs)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&missing,missingVs)==S_OK && t.pfnSetVertexShaderFunc(device,missing.ShaderHandle)==S_OK);
   expected.layoutCount=3; expected.inputMask=7;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK); expected.layoutCount=2; expected.inputMask=3;
   auto bad=bindColor; bad.Stream=16;
   CHECK(t.pfnSetStreamSource(device,&bad)==E_INVALIDARG && f.legacy.vertexStreams[15]==color);
   bad=bindColor; bad.Offset=76;
   CHECK(t.pfnSetStreamSource(device,&bad)==S_OK);
   const UINT draws=f.io.draws,maps=f.io.vertexMaps;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==E_INVALIDARG && f.io.draws==draws && f.io.vertexMaps==maps);
   bad=bindColor; bad.Stride=4; CHECK(t.pfnSetStreamSource(device,&bad)==S_OK);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_INVALIDCALL && f.io.draws==draws);
   bad=bindPosition; bad.Stream=15;
   CHECK(t.pfnSetStreamSource(device,&bad)==S_OK && f.legacy.vertexStreams[0]==position && f.legacy.vertexStreams[15]==position);
   expected.stride[1]=16;
   for (UINT i=0;i<3;++i) std::memcpy(&expected.color[i],positions.data()+8+16*(i+1),4);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.device.vb[0].buffer==f.device.vb[15].buffer);
   const UINT lastDraws=f.io.draws;
   CHECK(t.pfnDestroyResource(device,position)==S_OK && !f.legacy.vertexStreams[0] && !f.legacy.vertexStreams[15] &&
      !f.device.vb[0].buffer && !f.device.vb[15].buffer);
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_INVALIDCALL && f.io.draws==lastDraws);
   CHECK(t.pfnSetStreamSource(device,&bindPosition)==E_INVALIDARG && !f.legacy.vertexStreams[0]);

   // Two borrowed streams in one draw must survive a wrap together. The map
   // substitute poisons the old bytes on DISCARD so a mid-draw rename fails.
   constexpr UINT records = 65535;
   std::vector<BYTE> stream0((records + 2) * 12, 0x31);
   std::vector<BYTE> stream15((records + 2) * 8, 0x72);
   D3DDDIARG_SETSTREAMSOURCEUM um0{0,12}, um15{15,8};
   CHECK(t.pfnSetStreamSourceUm(device,&um0,stream0.data())==S_OK);
   CHECK(t.pfnSetStreamSourceUm(device,&um15,stream15.data())==S_OK);
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT first) APIENTRY {
      const auto &a=D(h)->vb[0], &b=D(h)->vb[15];
      CHECK(!first && !(a.offset & 15) && !(b.offset & 15));
      if (count == records) {
         CHECK(a.buffer == b.buffer && a.offset + count * 12 <= b.offset);
      } else {
         CHECK(count == 90000 && a.buffer != b.buffer && !a.offset);
      }
      const auto &aa=nativeIo->memory.at(a.buffer), &bb=nativeIo->memory.at(b.buffer);
      CHECK(a.offset + 12 * count <= aa.size() && b.offset + 8 * count <= bb.size());
      CHECK(aa[a.offset] == 0x31 && aa[a.offset + 12 * count - 1] == 0x31);
      CHECK(bb[b.offset + 4] == 0x72 && bb[b.offset + 8 * count - 1] == 0x72);
   };
   D3DDDIARG_DRAWPRIMITIVE wide{}; wide.PrimitiveType=D3DPT_TRIANGLELIST;
   wide.PrimitiveCount=records/3; wide.VStart=1;
   const UINT discards=f.io.vertexDiscards, noOverwrites=f.io.noOverwrites;
   CHECK(t.pfnDrawPrimitive(device,&wide,nullptr)==S_OK);
   CHECK(t.pfnDrawPrimitive(device,&wide,nullptr)==S_OK);
   CHECK(f.io.vertexDiscards==discards+1 && f.io.noOverwrites==noOverwrites+3 &&
         f.device.vb[0].offset==0);
   stream0.resize(90001 * 12,0x31); stream15.resize(90001 * 8,0x72);
   CHECK(t.pfnSetStreamSourceUm(device,&um0,stream0.data())==S_OK);
   CHECK(t.pfnSetStreamSourceUm(device,&um15,stream15.data())==S_OK);
   wide.PrimitiveCount=30000;
   CHECK(t.pfnDrawPrimitive(device,&wide,nullptr)==S_OK); // > half-ring goes to the per-stream VB.

}

void native_small_topology(D3DPRIMITIVETYPE primitive)
{
   NativeFixture f;
   auto &t = f.table; const HANDLE device = &f.legacy;
   const bool line=primitive==D3DPT_LINELIST || primitive==D3DPT_LINESTRIP;
   const UINT primitives=primitive==D3DPT_LINESTRIP?3:2;
   f.adapter.vk.caps.bresenhamLines=true;
   static struct {
      std::array<std::array<FLOAT,4>,4> vertices;
      bool indexed;
      D3D10_DDI_PRIMITIVE_TOPOLOGY topology;
      bool smooth;
   } expected;
   expected = {};
   expected.topology=primitive==D3DPT_LINELIST?legacy_line_list:primitive==D3DPT_LINESTRIP?legacy_line_strip:legacy_triangle_fan;
   static auto verify = +[](D3D10DDI_HDEVICE h, UINT count, UINT start, INT base, bool indexed) {
      auto *d = D(h);
      CHECK(count == 4 && indexed == expected.indexed && d->topology == expected.topology);
      CHECK(d->rasterizer && d->rasterizer->legacySmoothLine==expected.smooth);
      CHECK(d->inputLayout && d->inputLayout->count == 1 && (d->indexBuffer || !indexed));
      const auto &vb = d->vb[0]; const auto &bytes = nativeIo->memory.at(vb.buffer);
      for (UINT i = 0; i < 4; ++i) {
         INT vertex = start + i;
         if (indexed) {
            const UINT size = d->indexFormat == DXGI_FORMAT_R16_UINT ? 2 : 4;
            UINT value = 0;
            std::memcpy(&value, nativeIo->memory.at(d->indexBuffer).data() + d->indexOffset + (start + i) * size, size);
            vertex = INT(value) + base;
         }
         CHECK(vertex >= 0 && vb.offset + UINT(vertex) * vb.stride + 16 <= bytes.size());
         CHECK(!std::memcmp(bytes.data() + vb.offset + UINT(vertex) * vb.stride, expected.vertices[i].data(), 16));
      }
      ++nativeIo->draws;
   };
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE h, UINT n, UINT start) APIENTRY { verify(h,n,start,0,false); };
   f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE h, UINT n, UINT start, INT base) APIENTRY { verify(h,n,start,base,true); };
   f.legacy.graphics.pfnDrawIndexedInstanced = [](D3D10DDI_HDEVICE h, UINT n, UINT instances, UINT start, INT base, UINT first) APIENTRY {
      CHECK(instances == 3 && !first); verify(h,n,start,base,true);
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)}; D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,&element)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   std::array<std::array<FLOAT,4>,6> vertices{};
   for (UINT i=0;i<vertices.size();++i) vertices[i]={FLOAT(i),FLOAT(i)+.25f,.5f,1};
   auto *vb=native_buffer(f,vertices.data(),sizeof(vertices));
   D3DDDIARG_SETSTREAMSOURCE stream{0,vb,0,16}; CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   const auto order=[&](std::array<UINT,4> indices) { for (UINT i=0;i<4;++i) expected.vertices[i]=vertices[indices[i]]; };
   order({1,2,3,4});
   D3DDDIARG_DRAWPRIMITIVE draw{primitive,1,primitives};
   const auto state=[&](UINT value){const D3DDDIARG_RENDERSTATE s{D3DDDIRS_LASTPIXEL,value};return t.pfnSetRenderState(device,&s);};
   if(line) {
      const UINT before=creates;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE && !f.io.draws && creates==before);
      CHECK(state(0)==S_OK);
   }
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && !f.io.vertexMaps);
   const UINT compiled=creates, updates=f.io.bufferUpdates;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.bufferUpdates==updates && !f.io.vertexMaps);
   const auto aa=[&](UINT value){const D3DDDIARG_RENDERSTATE s{D3DDDIRS_ANTIALIASEDLINEENABLE,value};return t.pfnSetRenderState(device,&s);};
   if(line) {
      const UINT before=f.io.draws;
      CHECK(aa(9)==S_OK && t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE && f.io.draws==before);
      f.adapter.vk.caps.smoothLines=true;expected.smooth=true;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.bufferUpdates==updates);
      CHECK(aa(1)==S_OK && t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled);
      // AA is ignored for multisample targets, even without smooth-line support.
      f.target.samples=VK_SAMPLE_COUNT_4_BIT;f.adapter.vk.caps.smoothLines=false;expected.smooth=false;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled);
      f.target.samples=VK_SAMPLE_COUNT_1_BIT;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE);
      CHECK(aa(0)==S_OK && t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK);
   }
   D3DDDIARG_DRAWPRIMITIVE2 draw2{primitive,16,primitives};
   CHECK(t.pfnDrawPrimitive2(device,&draw2)==S_OK && !f.io.vertexMaps);
   UINT16 indices[]{1,4,2,3}; auto *ib=native_buffer(f,indices,sizeof(indices),false,2);
   D3DDDIARG_SETINDICES bind{ib,2}; CHECK(t.pfnSetIndices(device,&bind)==S_OK);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{}; indexed.PrimitiveType=primitive;
   indexed.PrimitiveCount=primitives; indexed.MinIndex=1; indexed.NumVertices=4;
   expected.indexed=true; order({1,4,2,3});
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && !f.io.vertexMaps);
   D3DDDIARG_SETSTREAMSOURCEFREQ frequency{0,0x40000000u|3};
   CHECK(t.pfnSetStreamSourceFreq(device,&frequency)==S_OK && t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && !f.io.vertexMaps);
   frequency.Divider=1; CHECK(t.pfnSetStreamSourceFreq(device,&frequency)==S_OK);
   // All-ones is a real legacy fan/line index. Native restart stays disabled,
   // so owned buffers can stay resident even when the index is 65535.
   const UINT16 high[]{65532,65535,65533,65534}; auto *highIb=native_buffer(f,high,sizeof(high),false,2);
   bind.hIndexBuffer=highIb; CHECK(t.pfnSetIndices(device,&bind)==S_OK);
   stream.Stride=0; CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   indexed.MinIndex=65532; indexed.NumVertices=4; indexed.BaseVertexIndex=-65532;
   order({0,0,0,0}); CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && !f.io.vertexMaps);
   // A 32-bit index at the advertised 20-bit limit stays resident. A negative
   // base selects the same real vertex without allocating a million entries.
   const UINT high32[]{max_vertex_index-3,max_vertex_index,max_vertex_index-2,max_vertex_index-1};
   auto *high32Ib=native_buffer(f,high32,sizeof(high32),false,4);
   bind.hIndexBuffer=high32Ib;bind.Stride=4;CHECK(t.pfnSetIndices(device,&bind)==S_OK);
   indexed.MinIndex=max_vertex_index-3;indexed.BaseVertexIndex=-INT(max_vertex_index-3);
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==S_OK && !f.io.vertexMaps);
   // Borrowed 32-bit indices retain the existing ordered snapshot and retry.
   stream.Stride=16; CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   const UINT borrowed[]{4,1,3,2}; D3DDDIARG_DRAWINDEXEDPRIMITIVE2 up{primitive,0,1,4,0,primitives};
   expected.indexed=true; order({4,1,3,2});
   const UINT before=f.io.draws; f.io.failIndexMap=true;
   CHECK(t.pfnDrawIndexedPrimitive2(device,&up,4,borrowed,nullptr)==E_OUTOFMEMORY && f.io.draws==before);
   CHECK(t.pfnDrawIndexedPrimitive2(device,&up,4,borrowed,nullptr)==S_OK);
   indexed.BaseVertexIndex=0; indexed.MinIndex=1; indexed.NumVertices=3;
   const UINT draws=f.io.draws;
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==E_INVALIDARG && f.io.draws==draws);
   expected.indexed=false;
   draw.PrimitiveCount=max_primitives+1;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_INVALIDCALL && f.io.draws==draws);
   if(line) {
      draw.PrimitiveCount=primitives;
      f.adapter.vk.caps.bresenhamLines=false;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE && f.io.draws==draws);
      f.adapter.vk.caps.bresenhamLines=true;
      CHECK(state(9)==S_OK && t.pfnDrawPrimitive(device,&draw,nullptr)==D3DERR_NOTAVAILABLE && f.io.draws==draws);
      // The unsupported inclusive endpoint state must not block triangles.
      CHECK(aa(1)==S_OK);
      draw.PrimitiveType=D3DPT_TRIANGLEFAN;draw.PrimitiveCount=2;expected.topology=legacy_triangle_fan;
      order({1,2,3,4});CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK);
   }
}

void native_inclusive_lines()
{
   NativeFixture f;auto &t=f.table;const HANDLE d=&f.legacy;
   f.adapter.vk.caps.geometryShader=true;f.adapter.vk.caps.bresenhamLines=true;f.adapter.vk.caps.depthClamp=true;
   static bool inclusive;static UINT count,lastPrimitive;inclusive=true;count=2;lastPrimitive=~0u;
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT n,UINT first) APIENTRY {
      auto *d=D(h);CHECK(n==count && !first && bool(d->stage[STAGE_GS].shader)==inclusive);
      CHECK(d->rasterizer && bool(d->rasterizer->desc.DepthClipEnable)!=inclusive);
      if(inclusive) {
         CHECK(d->stage[STAGE_GS].shader->legacy->stage()==ShaderStage::Geometry && d->stage[STAGE_GS].cb[0]);
         FLOAT v[4];std::memcpy(v,nativeIo->memory.at(d->stage[STAGE_GS].cb[0]).data(),sizeof(v));
         CHECK(d->viewportCount==1 && d->viewports[0].Width==v[0]*2+2 && d->viewports[0].Height==-v[1]*2+2);
         CHECK(d->viewports[0].TopLeftX==v[2]-v[0]-1 && d->viewports[0].TopLeftY==v[3]+v[1]-1);
         UINT parameters[8];std::memcpy(parameters,nativeIo->memory.at(d->stage[STAGE_GS].cb[0]).data(),sizeof(parameters));
         CHECK(parameters[4]==lastPrimitive && !parameters[5] && !parameters[6] && !parameters[7]);
      }
      ++nativeIo->draws;
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(d,&v,vs)==S_OK && t.pfnCreatePixelShader(d,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(d,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(d,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL declaration{};declaration.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(d,&declaration,&element)==S_OK && t.pfnSetVertexShaderDecl(d,declaration.ShaderHandle)==S_OK);
   const FLOAT data[][4]{{-1,0,.25f,1},{1,0,.75f,1},{0,1,.5f,1}};
   const D3DDDIARG_SETSTREAMSOURCE stream{0,native_buffer(f,data,sizeof(data)),0,16};CHECK(t.pfnSetStreamSource(d,&stream)==S_OK);
   const D3DDDIARG_DRAWPRIMITIVE line{D3DPT_LINELIST,0,1},triangle{D3DPT_TRIANGLELIST,0,1};
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK);
   auto *geometry=f.device.stage[STAGE_GS].shader,*linePixel=f.device.stage[STAGE_PS].shader;UINT compiled=creates;const UINT maps=f.io.cbMapAttempts;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==compiled && f.io.cbMapAttempts==maps && !f.io.vertexMaps);
   D3DDDIARG_RENDERSTATE last{D3DDDIRS_LASTPIXEL,FALSE};CHECK(t.pfnSetRenderState(d,&last)==S_OK);inclusive=false;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_PS].shader!=linePixel && f.io.cbMapAttempts==maps);
   compiled=creates;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==compiled && f.io.cbMapAttempts==maps);
   last.Value=TRUE;CHECK(t.pfnSetRenderState(d,&last)==S_OK);inclusive=true;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_GS].shader==geometry && f.device.stage[STAGE_PS].shader==linePixel && creates==compiled && f.io.cbMapAttempts==maps);
   inclusive=false;count=3;CHECK(t.pfnDrawPrimitive(d,&triangle,nullptr)==S_OK);
   inclusive=true;count=2;
   const D3DDDIARG_VIEWPORTINFO viewport{4,2,88,60};CHECK(t.pfnSetViewport(d,&viewport)==S_OK);
   f.io.failConstantMap=true;const UINT drawn=f.io.draws;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==E_OUTOFMEMORY && f.io.draws==drawn);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_GS].shader==geometry && creates==compiled);
   const FLOAT expected[]{44,-30,48.5f,32.5f};const auto *cb=f.device.stage[STAGE_GS].cb[0];
   CHECK(cb && !std::memcmp(f.io.memory.at(const_cast<Resource *>(cb)).data(),expected,sizeof(expected)));
   const UINT vs1[]{0xfffe0101,31,0x80000000,0x900f0000,1,0xc00f0000,0x90e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v1{sizeof(vs1)};CHECK(t.pfnCreateVertexShaderFunc(d,&v1,vs1)==S_OK);
   const UINT afterCreate=creates;CHECK(t.pfnSetVertexShaderFunc(d,v1.ShaderHandle)==S_OK);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==afterCreate && f.device.stage[STAGE_GS].shader==geometry);
   const D3DDDIARG_RENDERSTATE aa{D3DDDIRS_ANTIALIASEDLINEENABLE,TRUE};CHECK(t.pfnSetRenderState(d,&aa)==S_OK);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==D3DERR_NOTAVAILABLE);
   f.adapter.vk.caps.smoothLines=true;f.adapter.vk.caps.bresenhamLines=false;inclusive=false;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.rasterizer->legacySmoothLine);
   const auto *smoothPixel=f.device.stage[STAGE_PS].shader;const UINT smoothMaps=f.io.cbMapAttempts,smoothCompiled=creates;
   for(UINT value:{0u,9u}) {
      last.Value=value;CHECK(t.pfnSetRenderState(d,&last)==S_OK);
      CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_PS].shader==smoothPixel &&
         creates==smoothCompiled && f.io.cbMapAttempts==smoothMaps);
   }
   f.adapter.vk.caps.bresenhamLines=true;inclusive=true;
   f.target.samples=4;CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.device.stage[STAGE_GS].shader==geometry);
   D3DDDIARG_DRAWPRIMITIVE strip{D3DPT_LINESTRIP,0,2};count=3;lastPrimitive=1;
   CHECK(t.pfnDrawPrimitive(d,&strip,nullptr)==S_OK && f.device.stage[STAGE_GS].shader==geometry);
   const UINT stripMaps=f.io.cbMapAttempts,stripCompiled=creates;
   CHECK(t.pfnDrawPrimitive(d,&strip,nullptr)==S_OK && creates==stripCompiled && f.io.cbMapAttempts==stripMaps);
   strip.PrimitiveCount=1;count=2;lastPrimitive=0;f.io.failConstantMap=true;const UINT stripDraws=f.io.draws;
   CHECK(t.pfnDrawPrimitive(d,&strip,nullptr)==E_OUTOFMEMORY && f.io.draws==stripDraws);
   CHECK(t.pfnDrawPrimitive(d,&strip,nullptr)==S_OK && creates==stripCompiled);
   lastPrimitive=~0u;CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==stripCompiled);
   // User clip planes share the original VS constant path. Inactive edits
   // and warm draws must not upload again or rebuild either shader stage.
   D3DDDIARG_SETCLIPPLANE plane{5,{1,0,0,0}};
   CHECK(t.pfnSetClipPlane && t.pfnSetClipPlane(d,&plane)==S_OK);
   const UINT clipMaps=f.io.cbMapAttempts,clipCompiled=creates;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.io.cbMapAttempts==clipMaps);
   D3DDDIARG_RENDERSTATE clipping{D3DDDIRS_CLIPPLANEENABLE,32};CHECK(t.pfnSetRenderState(d,&clipping)==S_OK);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.io.cbMapAttempts==clipMaps+1 && creates==clipCompiled);
   const auto clipBuffer=f.device.stage[STAGE_VS].cb[uint32_t(ShaderBuffer::ClipPlanes)];
   const auto clipWords=f.legacy.clip.words();CHECK(clipBuffer && !std::memcmp(f.io.memory.at(clipBuffer).data(),clipWords.data(),100));
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.io.cbMapAttempts==clipMaps+1);
   plane.Index=0;plane.Plane[3]=.25f;CHECK(t.pfnSetClipPlane(d,&plane)==S_OK);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && f.io.cbMapAttempts==clipMaps+1);
   plane.Index=5;CHECK(t.pfnSetClipPlane(d,&plane)==S_OK);f.io.failConstantMap=true;const UINT clippedDraws=f.io.draws;
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==E_OUTOFMEMORY && f.io.draws==clippedDraws);
   CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==clipCompiled);
   clipping.Value=64;CHECK(t.pfnSetRenderState(d,&clipping)==E_INVALIDARG && f.legacy.clip.mask==32);
   plane.Index=6;CHECK(t.pfnSetClipPlane(d,&plane)==E_INVALIDARG);
   clipping.Value=0;CHECK(t.pfnSetRenderState(d,&clipping)==S_OK && t.pfnDrawPrimitive(d,&line,nullptr)==S_OK);
   const UINT generatedMaps=f.io.cbMapAttempts,generatedCompiled=creates;
   D3DDDIARG_TEXTURESTAGESTATE texgen{0,D3DDDITSS_TEXCOORDINDEX,0};
   for(UINT mode=0;mode<=4;++mode) {
      texgen.Value=mode<<16;CHECK(t.pfnSetTextureStageState(d,&texgen)==S_OK);
      CHECK(t.pfnDrawPrimitive(d,&line,nullptr)==S_OK && creates==generatedCompiled && f.io.cbMapAttempts==generatedMaps);
   }
   texgen.Value=5u<<16;CHECK(t.pfnSetTextureStageState(d,&texgen)==D3DERR_NOTAVAILABLE);
   texgen.Value=0x10008;CHECK(t.pfnSetTextureStageState(d,&texgen)==D3DERR_NOTAVAILABLE);
}

// A pixel shader that reads just what the vertex shader writes is drawn as it
// was created. Behind others it is compiled again, once for each set of outputs.
void native_linked_pixels()
{
   const UINT made = creates, gone = destroys;
   {
      NativeFixture f;
      auto &t = f.table;
      const HANDLE device = &f.legacy;
      auto &caps = f.adapter.vk.caps;
      caps.bresenhamLines = caps.geometryShader = caps.depthClamp = true;
      f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE, UINT, UINT) APIENTRY { ++nativeIo->draws; };
      f.legacy.graphics.pfnDrawIndexed = [](D3D10DDI_HDEVICE, UINT, UINT, INT) APIENTRY { ++nativeIo->draws; };
      const auto vertices = [&](const std::vector<UINT> &outputs, const std::vector<UINT> &body) {
         std::vector<UINT> code{0xfffe0300, 0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000};
         code.insert(code.end(), outputs.begin(), outputs.end());
         code.insert(code.end(), {0x02000001, 0xe00f0000, 0x90e40000}); // mov o0, v0
         code.insert(code.end(), body.begin(), body.end());
         code.push_back(0xffff);
         D3DDDIARG_CREATEVERTEXSHADERFUNC args{UINT(code.size() * 4)};
         CHECK(t.pfnCreateVertexShaderFunc(device, &args, code.data()) == S_OK);
         return args.ShaderHandle;
      };
      // Coordinates and a color in o1 and o2.
      const std::vector<UINT> both{0x0200001f, 0x80000005, 0xe00f0001, 0x0200001f, 0x8000000a, 0xe00f0002};
      const HANDLE full = vertices(both, {0x02000001, 0xe00f0001, 0xa0e40000, 0x02000001, 0xe00f0002, 0xa0e40001});
      const HANDLE same = vertices(both, {0x02000001, 0xe00f0001, 0xa0e40002, 0x02000001, 0xe00f0002, 0xa0e40003});
      const HANDLE more = vertices({0x0200001f, 0x8000000a, 0xe00f0001, 0x0200001f, 0x80010005, 0xe00f0002, 0x0200001f, 0x80000005, 0xe00f0003},
         {0x02000001, 0xe00f0001, 0xa0e40000, 0x02000001, 0xe00f0002, 0xa0e40001, 0x02000001, 0xe00f0003, 0xa0e40002});
      const HANDLE less = vertices({0x0200001f, 0x80000005, 0xe00f0001}, {0x02000001, 0xe00f0001, 0xa0e40000});
      const HANDLE narrow = vertices({0x0200001f, 0x80000005, 0xe0030001, 0x0200001f, 0x8000000a, 0xe00f0002}, // dcl_texcoord o1.xy
         {0x02000001, 0xe0030001, 0xa0e40000, 0x02000001, 0xe00f0002, 0xa0e40001});
      const std::vector<UINT> code{0xffff0300, 0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x8000000a, 0x900f0001,
         0x03000005, 0x800f0800, 0x90e40000, 0x90e40001, 0xffff}; // mul oC0, v0, v1
      D3DDDIARG_CREATEPIXELSHADER pixel{UINT(code.size() * 4)};
      const auto create_pixel = [&] { CHECK(t.pfnCreatePixelShader(device, &pixel, code.data()) == S_OK); };
      create_pixel();
      CHECK(creates == made + 6);
      ShaderError error;
      const auto original = ShaderSource::snapshot(code.data(), code.size() * 4, ShaderStage::Pixel, error);

      const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
      D3DDDIARG_CREATEVERTEXSHADERDECL declaration{};
      declaration.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &declaration, &element) == S_OK);
      CHECK(t.pfnSetVertexShaderDecl(device, declaration.ShaderHandle) == S_OK);
      const FLOAT data[][4]{{-1, 0, .25f, 1}, {1, 0, .75f, 1}, {0, 1, .5f, 1}};
      const D3DDDIARG_SETSTREAMSOURCE stream{0, native_buffer(f, data, sizeof(data)), 0, 16};
      CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);
      const auto bind_pixel = [&] { CHECK(t.pfnSetPixelShader(device, pixel.ShaderHandle) == S_OK); };
      bind_pixel();
      // Draws and returns the shader. Tells whether the backend had to compile
      // that many, unless this depends on what is still there of deleted ones.
      constexpr UINT some = UINT_MAX;
      const auto draw = [&](HANDLE vertex, UINT compiled, D3DPRIMITIVETYPE type = D3DPT_TRIANGLELIST) {
         CHECK(t.pfnSetVertexShaderFunc(device, vertex) == S_OK);
         const UINT before = attempts;
         const D3DDDIARG_DRAWPRIMITIVE args{type, 0, 1};
         CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == S_OK && (compiled == some || attempts == before + compiled));
         return f.device.stage[STAGE_PS].shader;
      };
      const auto follows = [&](const Shader *shader) { // Which vertex shader is bound now.
         return shader->legacy->identity() ==
            ShaderSource::link_pixel(original, f.device.stage[STAGE_VS].shader->legacy->reflection()->outputs)->identity();
      };
      const auto *created = draw(full, 0);
      CHECK(created->legacy->identity() == original->identity());
      CHECK(draw(same, 0) == created && draw(more, 0) == created && draw(full, 0) == created);
      const auto *shorter = draw(less, 1);
      CHECK(shorter != created && follows(shorter));
      CHECK(draw(more, 0) == created);
      const auto *flat = draw(narrow, 1);
      CHECK(flat != created && flat != shorter && follows(flat));
      for (UINT i = 0; i < 2; ++i)
         CHECK(draw(less, 0) == shorter && draw(full, 0) == created && draw(narrow, 0) == flat && draw(same, 0) == created);
      // Lines have a version of their own and a geometry shader.
      const auto *line = draw(full, 2, D3DPT_LINELIST);
      CHECK(line != created && f.device.stage[STAGE_GS].shader);
      CHECK(draw(full, 0) == created && !f.device.stage[STAGE_GS].shader && draw(same, 0) == created);
      CHECK(draw(full, 0, D3DPT_LINELIST) == line && draw(less, 0) == shorter);
      // Vertices which are transformed already: their shader is generated.
      const D3DDDIVERTEXELEMENT elements[]{{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITIONT, 0},
         {0, 0, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
         {0, 4, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0}};
      D3DDDIARG_CREATEVERTEXSHADERDECL transformed{};
      transformed.NumVertexElements = 3;
      CHECK(t.pfnCreateVertexShaderDecl(device, &transformed, elements) == S_OK);
      CHECK(t.pfnSetVertexShaderDecl(device, transformed.ShaderHandle) == S_OK);
      CHECK(draw(nullptr, 1) == created && draw(full, 0) == created);
      CHECK(t.pfnSetVertexShaderDecl(device, declaration.ShaderHandle) == S_OK);

      // The other way round with a new one: lines before anything else.
      CHECK(t.pfnDeletePixelShader(device, pixel.ShaderHandle) == S_OK);
      create_pixel();
      bind_pixel();
      line = draw(full, some, D3DPT_LINELIST);
      created = draw(full, 0);
      CHECK(created != line && created->legacy->identity() == original->identity());
      CHECK(draw(full, 0, D3DPT_LINELIST) == line && draw(full, 0) == created);

      // Failures: nothing is kept of a version which could not be compiled.
      f.device.submitted = 5;
      completed = 5;
      retire(&f.device, true); // Else the next one is still there as a program.
      backendResult = VK_ERROR_OUT_OF_HOST_MEMORY;
      const UINT drawn = f.io.draws, before = attempts;
      const D3DDDIARG_DRAWPRIMITIVE args{D3DPT_TRIANGLELIST, 0, 1};
      CHECK(t.pfnSetVertexShaderFunc(device, less) == S_OK);
      for (UINT i = 1; i <= 2; ++i)
         CHECK(t.pfnDrawPrimitive(device, &args, nullptr) == E_OUTOFMEMORY && attempts == before + i && f.io.draws == drawn);
      CHECK(draw(full, 0) == created);
      backendResult = VK_SUCCESS;
      shorter = draw(less, 1);
      CHECK(shorter != created && follows(shorter) && draw(full, 0) == created && draw(less, 0) == shorter);
      // All of them go with the shader they belong to.
      const UINT left = creates - destroys;
      CHECK(t.pfnDeletePixelShader(device, pixel.ShaderHandle) == S_OK && !f.device.stage[STAGE_PS].shader);
      f.device.submitted = completed = 6;
      retire(&f.device, true);
      CHECK(creates - destroys == left - 3);
      completed = 0;
   }
   CHECK(creates - made == destroys - gone);
}

void native_scene_capture()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE d=&f.legacy;
   const auto dirty=f.device.dirty;
   const UINT compiled=creates,maps=f.io.cbMapAttempts,draws=f.io.draws;
   CHECK(!f.legacy.draw);
   // The DDI uses BOOL begin/end, not the inverted old HAL START/END values.
   for(UINT value:{1u,0u,1u,0u,UINT32_MAX,0u}) {
      const D3DDDIARG_RENDERSTATE scene{D3DDDIRS_SCENECAPTURE,value};
      CHECK(t.pfnSetRenderState(d,&scene)==S_OK);
   }
   CHECK(!f.legacy.draw && f.device.dirty==dirty && creates==compiled &&
         f.io.cbMapAttempts==maps && f.io.draws==draws && !f.device.submitted);
   const D3DDDIARG_RENDERSTATE scene{D3DDDIRS_SCENECAPTURE,TRUE};
   CHECK(t.pfnSetRenderState(nullptr,&scene)==E_INVALIDARG && t.pfnSetRenderState(d,nullptr)==E_INVALIDARG);
   f.device.lost=D3DDDIERR_DEVICEREMOVED;
   CHECK(t.pfnSetRenderState(d,&scene)==D3DDDIERR_DEVICEREMOVED && !f.legacy.draw);
   f.device.lost=S_OK; // CPU fixture only.
}

void native_w_info()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE d=&f.legacy;
   CHECK(t.pfnUpdateWInfo);
   const D3DDDIARG_WINFO initial{1,1};
   CHECK(!std::memcmp(&f.legacy.wInfo,&initial,sizeof(initial)));
   CHECK(t.pfnUpdateWInfo(nullptr,&initial)==E_INVALIDARG && t.pfnUpdateWInfo(d,nullptr)==E_INVALIDARG);
   const auto dirty=f.device.dirty;
   const UINT compiled=creates,maps=f.io.cbMapAttempts,draws=f.io.draws;
   const UINT words[][2]{{0x3f800000,0x3f800000},{0x3e000000,0x44000000},
      {0x41000000,0xc0000000},{0,0x80000000},{0x7fc01234,0x7f800000}};
   for(const auto &pair:words) {
      D3DDDIARG_WINFO info;std::memcpy(&info,pair,sizeof(info));
      CHECK(t.pfnUpdateWInfo(d,&info)==S_OK && !std::memcmp(&f.legacy.wInfo,pair,sizeof(info)));
      CHECK(t.pfnUpdateWInfo(d,&info)==S_OK && f.device.dirty==dirty);
   }
   const auto before=f.legacy.wInfo;
   f.device.lost=D3DDDIERR_DEVICEREMOVED;
   CHECK(t.pfnUpdateWInfo(d,&initial)==D3DDDIERR_DEVICEREMOVED && !std::memcmp(&f.legacy.wInfo,&before,sizeof(before)));
   f.device.lost=S_OK; // CPU fixture only; not a device recovery.
   const D3DDDIARG_RENDERSTATE wBuffer{D3DDDIRS_ZENABLE,D3DZB_USEW};
   CHECK(t.pfnSetRenderState(d,&wBuffer)==D3DERR_NOTAVAILABLE);
   CHECK(creates==compiled && f.io.cbMapAttempts==maps && f.io.draws==draws && f.device.dirty==dirty);
}

void native_validate_device()
{
   NativeFixture f;
   f.legacy.targets.fill(nullptr);
   auto &t=f.table;const HANDLE d=&f.legacy;
   CHECK(t.pfnValidateDevice);
   D3DDDIARG_VALIDATETEXTURESTAGESTATE result{99};
   CHECK(t.pfnValidateDevice(nullptr,&result)==E_INVALIDARG && t.pfnValidateDevice(d,nullptr)==E_INVALIDARG && result.NumPasses==99);
   const UINT compiled=creates,maps=f.io.cbMapAttempts,draws=f.io.draws;
   CHECK(t.pfnValidateDevice(d,&result)==S_OK && result.NumPasses==1);
   // No declarations, streams or target resources are needed to validate the
   // eight-stage combiner. All supported D3DTOP variants still use one shader.
   for(UINT operation=1;operation<=26;++operation) {
      const D3DDDIARG_TEXTURESTAGESTATE arg{0,D3DDDITSS_COLORARG1,D3DTA_DIFFUSE};
      const D3DDDIARG_TEXTURESTAGESTATE op{0,D3DDDITSS_COLOROP,operation};
      CHECK(t.pfnSetTextureStageState(d,&arg)==S_OK && t.pfnSetTextureStageState(d,&op)==S_OK);
      result.NumPasses=99;CHECK(t.pfnValidateDevice(d,&result)==S_OK && result.NumPasses==1);
   }
   CHECK(creates==compiled && f.io.cbMapAttempts==maps && f.io.draws==draws);
   const UINT shader[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEPIXELSHADER pixel{sizeof(shader)};CHECK(t.pfnCreatePixelShader(d,&pixel,shader)==S_OK);
   CHECK(t.pfnSetPixelShader(d,pixel.ShaderHandle)==S_OK);const UINT ready=creates;
   result.NumPasses=99;CHECK(t.pfnValidateDevice(d,&result)==S_OK && result.NumPasses==1 && creates==ready && f.io.draws==draws);
   f.device.lost=D3DDDIERR_DEVICEREMOVED;result.NumPasses=99;
   CHECK(t.pfnValidateDevice(d,&result)==D3DDDIERR_DEVICEREMOVED && result.NumPasses==99);
   f.device.lost=S_OK; // CPU fixture only.
   CHECK(t.pfnDeletePixelShader(d,pixel.ShaderHandle)==S_OK);
}

void native_fixed_stages()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE device=&f.legacy;
   const FLOAT positions[][4]{{8,8,.5f,1},{8,48,.5f,.5f},{64,8,.5f,2}};
   auto *vb=native_buffer(f,positions,sizeof(positions));
   D3DDDIARG_SETSTREAMSOURCE stream{0,vb,0,16};CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);CHECK(count==3 && !start && d->stage[STAGE_VS].shader && d->stage[STAGE_PS].shader);
      CHECK(d->stage[STAGE_VS].shader->legacy && d->stage[STAGE_PS].shader->legacy);
      CHECK(d->inputLayout && d->inputLayout->count==1 && d->vb[0].stride==16 && !d->vb[0].offset);
      ++nativeIo->draws;
   };
   HANDLE declarations[2]{};
   for(UINT transformed=0;transformed<2;++transformed) {
      const D3DDDIVERTEXELEMENT e{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,
         BYTE(transformed?D3DDECLUSAGE_POSITIONT:D3DDECLUSAGE_POSITION),0};
      D3DDDIARG_CREATEVERTEXSHADERDECL c{};c.NumVertexElements=1;
      CHECK(t.pfnCreateVertexShaderDecl(device,&c,&e)==S_OK);declarations[transformed]=c.ShaderHandle;
   }
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x03000005,0xc00f0000,0x90e40000,0xa0e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   FLOAT vData[]{1,2,3,4},pData[]{.25f,.5f,.75f,1};
   const D3DDDIARG_SETVERTEXSHADERCONST vc{0,1};const D3DDDIARG_SETPIXELSHADERCONST pc{0,1};
   CHECK(t.pfnSetVertexShaderConst(device,&vc,vData)==S_OK && t.pfnSetPixelShaderConst(device,&pc,pData)==S_OK);
   const auto bind=[&](bool nativeVs,bool nativePs) {
      CHECK(t.pfnSetVertexShaderDecl(device,declarations[nativeVs?0:1])==S_OK);
      CHECK(t.pfnSetVertexShaderFunc(device,nativeVs?v.ShaderHandle:nullptr)==S_OK);
      CHECK(t.pfnSetPixelShader(device,nativePs?p.ShaderHandle:nullptr)==S_OK);
   };
   const auto stage=[&](UINT index,D3DDDITEXTURESTAGESTATETYPE state,UINT value) {
      const D3DDDIARG_TEXTURESTAGESTATE s{index,state,value};return t.pfnSetTextureStageState(device,&s);
   };
   const auto factor=[&](UINT color) {const D3DDDIARG_RENDERSTATE s{D3DDDIRS_TEXTUREFACTOR,color};return t.pfnSetRenderState(device,&s);};
   const D3DDDIARG_DRAWPRIMITIVE draw{D3DPT_TRIANGLELIST,0,1};
   const auto render=[&] {return t.pfnDrawPrimitive(device,&draw,nullptr);};
   bind(true,true);CHECK(render()==S_OK);
   auto *nativeVs=f.device.stage[STAGE_VS].shader;
   auto *appV=f.device.stage[STAGE_VS].cb[0],*appP=f.device.stage[STAGE_PS].cb[0];
   CHECK(appV && appP && !std::memcmp(f.io.memory.at(appV).data(),vData,sizeof(vData)));
   CHECK(!std::memcmp(f.io.memory.at(appP).data(),pData,sizeof(pData)));
   CHECK(stage(0,D3DDDITSS_COLOROP,D3DTOP_SELECTARG1)==S_OK && stage(0,D3DDDITSS_COLORARG1,D3DTA_TFACTOR)==S_OK);
   CHECK(stage(0,D3DDDITSS_ALPHAOP,D3DTOP_SELECTARG1)==S_OK && stage(0,D3DDDITSS_ALPHAARG1,D3DTA_TFACTOR)==S_OK);
   CHECK(factor(0xff804020)==S_OK);bind(true,false);CHECK(render()==S_OK);
   auto *fixedP=f.device.stage[STAGE_PS].cb[0];
   const FLOAT firstFactor[]{128.f/255,64.f/255,32.f/255,1};
   CHECK(fixedP && fixedP!=appP && !std::memcmp(f.io.memory.at(fixedP).data(),firstFactor,sizeof(firstFactor)));
   CHECK(f.device.stage[STAGE_VS].shader==nativeVs && f.device.stage[STAGE_VS].cb[0]==appV);
   bind(false,true);CHECK(render()==S_OK);
   auto *fixedV=f.device.stage[STAGE_VS].cb[0];
   CHECK(fixedV && fixedV!=appV && f.device.stage[STAGE_PS].cb[0]==appP);
   const FLOAT inverse[]{2.f/96,-2.f/64,1,0,-1,1,0,0};
   FLOAT actualInverse[8];
   std::memcpy(actualInverse,f.io.memory.at(fixedV).data(),sizeof(actualInverse));
   // -MinZ/range produces -0 for the default MinZ. Compare exact numeric
   // values here; the sign of zero is not a different viewport transform.
   for(UINT i=0;i<8;++i) CHECK(actualInverse[i]==inverse[i]);
   UINT depthOffsetBits;std::memcpy(&depthOffsetBits,&actualInverse[6],sizeof(depthOffsetBits));
   std::printf("fixed viewport exact numeric constants passed; depth-offset bits=%08x\n",depthOffsetBits);
   CHECK(!std::memcmp(f.io.memory.at(appV).data(),vData,sizeof(vData)) && !std::memcmp(f.io.memory.at(appP).data(),pData,sizeof(pData)));
   bind(false,false);CHECK(render()==S_OK && f.device.stage[STAGE_PS].cb[0]==fixedP && f.device.stage[STAGE_VS].cb[0]==fixedV);
   // POSITIONT disables vertex processing while a vertex shader stays bound.
   // That shader and its constants apply again with the next untransformed
   // declaration, without another bind, compile or upload.
   auto *generatedVs=f.device.stage[STAGE_VS].shader;
   const UINT boundCreates=creates,boundMaps=f.io.cbMapAttempts;
   CHECK(generatedVs!=nativeVs && t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && render()==S_OK);
   CHECK(f.device.stage[STAGE_VS].shader==generatedVs && f.device.stage[STAGE_VS].cb[0]==fixedV);
   CHECK(t.pfnSetVertexShaderDecl(device,declarations[0])==S_OK && render()==S_OK);
   CHECK(f.device.stage[STAGE_VS].shader==nativeVs && f.device.stage[STAGE_VS].cb[0]==appV);
   CHECK(creates==boundCreates && f.io.cbMapAttempts==boundMaps);
   bind(false,false);CHECK(render()==S_OK && f.device.stage[STAGE_VS].cb[0]==fixedV);
   // CLIPPING=FALSE is a promise about the primitives; range fog belongs to
   // vertex processing that finished before these vertices arrived.
   for(auto name:{D3DDDIRS_CLIPPING,D3DDDIRS_RANGEFOGENABLE}) for(UINT value:{0u,1u,0u}) {
      const D3DDDIARG_RENDERSTATE s{name,value};CHECK(t.pfnSetRenderState(device,&s)==S_OK && render()==S_OK);
   }
   const D3DDDIARG_WINFO unrelatedW{.125f,512.f};
   CHECK(t.pfnUpdateWInfo(device,&unrelatedW)==S_OK && render()==S_OK);
   CHECK(!std::memcmp(f.io.memory.at(fixedV).data(),actualInverse,sizeof(actualInverse)));
   const D3DDDIARG_RENDERSTATE sceneBegin{D3DDDIRS_SCENECAPTURE,TRUE},sceneEnd{D3DDDIRS_SCENECAPTURE,FALSE};
   const UINT beforeScene=f.io.draws,sceneCompiles=creates,sceneMaps=f.io.cbMapAttempts;
   const auto sceneSubmitted=f.device.submitted;
   CHECK(t.pfnSetRenderState(device,&sceneBegin)==S_OK && render()==S_OK &&
         t.pfnSetRenderState(device,&sceneEnd)==S_OK);
   CHECK(f.io.draws==beforeScene+1 && creates==sceneCompiles && f.io.cbMapAttempts==sceneMaps &&
         f.device.submitted==sceneSubmitted && f.device.stage[STAGE_PS].cb[0]==fixedP &&
         f.device.stage[STAGE_VS].cb[0]==fixedV);
   CHECK(!f.io.vertexMaps && f.device.vb[0].buffer==static_cast<Resource *>(vb->resource().pDrvPrivate));
   CHECK(!std::memcmp(f.io.memory.at(f.device.vb[0].buffer).data(),positions,sizeof(positions))); // No CPU position/vertex expansion.
   const UINT compiled=creates,maps=f.io.cbMapAttempts;
   CHECK(render()==S_OK && creates==compiled && f.io.cbMapAttempts==maps && !f.io.vertexMaps);
   CHECK(stage(7,D3DDDITSS_COLOROP,D3DTOP_ADD)==S_OK && render()==S_OK && creates==compiled && f.io.cbMapAttempts==maps);
   // Application float registers remain stored and dirty while a fixed stage
   // binds its own CB0. Restoring the app must upload the saved new values.
   vData[0]=9;pData[0]=.875f;
   CHECK(t.pfnSetVertexShaderConst(device,&vc,vData)==S_OK && t.pfnSetPixelShaderConst(device,&pc,pData)==S_OK);
   CHECK(render()==S_OK && f.io.cbMapAttempts==maps && creates==compiled);
   CHECK(factor(0xff102030)==S_OK);f.io.failConstantMap=true;
   const UINT before=f.io.draws;
   CHECK(render()==E_OUTOFMEMORY && f.io.draws==before && f.io.cbMapAttempts==maps+1);
   CHECK(render()==S_OK && f.io.cbMapAttempts==maps+2 && creates==compiled);
   bind(true,true);CHECK(render()==S_OK && f.io.cbMapAttempts==maps+4);
   CHECK(f.device.stage[STAGE_VS].cb[0]==appV && f.device.stage[STAGE_PS].cb[0]==appP);
   CHECK(!std::memcmp(f.io.memory.at(appV).data(),vData,sizeof(vData)) && !std::memcmp(f.io.memory.at(appP).data(),pData,sizeof(pData)));
   bind(false,false);CHECK(render()==S_OK && f.io.cbMapAttempts==maps+4 && creates==compiled);
   const D3DDDIARG_VIEWPORTINFO viewport{4,3,48,32};CHECK(t.pfnSetViewport(device,&viewport)==S_OK && render()==S_OK);
   CHECK(f.io.cbMapAttempts==maps+5 && creates==compiled && !f.io.vertexMaps);
   // Eight independent combiner constants share the fixed PS bank, including
   // TEMP writes. State-only changes must not alter the application's bank.
   for(UINT i=0;i<8;++i) {
      CHECK(stage(i,D3DDDITSS_COLOROP,D3DTOP_MULTIPLYADD)==S_OK);
      CHECK(stage(i,D3DDDITSS_COLORARG0,D3DTA_CURRENT)==S_OK && stage(i,D3DDDITSS_COLORARG1,D3DTA_CONSTANT)==S_OK);
      CHECK(stage(i,D3DDDITSS_COLORARG2,D3DTA_TFACTOR)==S_OK && stage(i,D3DDDITSS_ALPHAOP,D3DTOP_SELECTARG1)==S_OK);
      CHECK(stage(i,D3DDDITSS_ALPHAARG1,D3DTA_CONSTANT)==S_OK && stage(i,D3DDDITSS_CONSTANT,0xff000000u|(i+1u)*0x10203u)==S_OK);
      CHECK(stage(i,D3DDDITSS_RESULTARG,i%2?D3DTA_CURRENT:D3DTA_TEMP)==S_OK);
   }
   CHECK(render()==S_OK && !f.io.vertexMaps);
   fixedP=f.device.stage[STAGE_PS].cb[0];
   for(UINT i=0;i<8;++i) {
      const FLOAT color[]{float(i+1)/255,float(2*(i+1))/255,float(3*(i+1))/255,1};
      CHECK(!std::memcmp(f.io.memory.at(fixedP).data()+16*(i+1),color,sizeof(color)));
   }
   const UINT warmCreates=creates,warmMaps=f.io.cbMapAttempts;
   CHECK(render()==S_OK && creates==warmCreates && f.io.cbMapAttempts==warmMaps);
   CHECK(stage(7,D3DDDITSS_COLORARG0,7)==E_INVALIDARG);
   CHECK(stage(7,D3DDDITSS_ALPHAOP,D3DTOP_BUMPENVMAP)==D3DERR_NOTAVAILABLE);
   CHECK(stage(7,D3DDDITSS_RESULTARG,D3DTA_TFACTOR)==D3DERR_NOTAVAILABLE);
   CHECK(stage(7,D3DDDITSS_TEXTURETRANSFORMFLAGS,D3DTTFF_PROJECTED|D3DTTFF_COUNT1)==D3DERR_NOTAVAILABLE);
   CHECK(stage(7,D3DDDITSS_BUMPENVMAT00,0x7f800000)==E_INVALIDARG);
   CHECK(stage(8,D3DDDITSS_COLOROP,D3DTOP_DISABLE)==S_OK && stage(8,D3DDDITSS_ALPHAOP,D3DTOP_SELECTARG1)==S_OK);
   CHECK(render()==S_OK && creates==warmCreates && f.io.cbMapAttempts==warmMaps);
   CHECK(!std::memcmp(f.io.memory.at(appP).data(),pData,sizeof(pData)));
   // Runtime-generated POSITIONT + FOG0 must fetch the separate float from
   // its original stream, with a distinct shader identity and reusable draws.
   const FLOAT fogData[][2]{{99,-.25f},{99,.25f},{99,1.25f}};
   auto *fogBuffer=native_buffer(f,fogData,sizeof(fogData));
   const D3DDDIARG_SETSTREAMSOURCE fogStream{1,fogBuffer,0,8};
   CHECK(t.pfnSetStreamSource(device,&fogStream)==S_OK);
   const D3DDDIVERTEXELEMENT fogElements[]{
      {0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITIONT,0},
      {1,4,D3DDECLTYPE_FLOAT1,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_FOG,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL fogDecl{};fogDecl.NumVertexElements=2;
   CHECK(t.pfnCreateVertexShaderDecl(device,&fogDecl,fogElements)==S_OK);
   auto *oldVertex=f.device.stage[STAGE_VS].shader;
   auto *positionBuffer=f.device.vb[0].buffer;
   const UINT vertexMaps=f.io.vertexMaps;
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);CHECK(count==3 && !start && d->inputLayout && d->inputLayout->count==2);
      const auto &fog=d->inputLayout->elements[1];
      // The compiler compacts v12 into the reflected location; DDI layouts
      // consume that location, not the original bytecode register number.
      const auto signature=d->stage[STAGE_VS].shader->legacy->reflection();
      UINT location=UINT_MAX;
      for(UINT i=0;i<signature->attributeCount;++i)
         if(signature->attributes[i].usage==D3DDECLUSAGE_FOG && !signature->attributes[i].index)location=signature->attributes[i].location;
      CHECK(location!=UINT_MAX && fog.InputRegister==location && fog.InputSlot==1 && fog.AlignedByteOffset==4 && fog.Format==DXGI_FORMAT_R32_FLOAT);
      std::printf("separate FOG0: bytecode v12 -> reflected input %u, stream1 offset4 stride8\n",location);
      CHECK(d->vb[1].stride==8 && !d->vb[1].offset && nativeIo->memory.count(d->vb[1].buffer));
      ++nativeIo->draws;
   };
   CHECK(t.pfnSetVertexShaderDecl(device,fogDecl.ShaderHandle)==S_OK && render()==S_OK);
   CHECK(f.device.stage[STAGE_VS].shader!=oldVertex && f.device.vb[0].buffer==positionBuffer && f.io.vertexMaps==vertexMaps);
   const UINT fogCreates=creates,fogMaps=f.io.cbMapAttempts;
   CHECK(render()==S_OK && creates==fogCreates && f.io.cbMapAttempts==fogMaps && f.io.vertexMaps==vertexMaps);
   CHECK(t.pfnDeleteVertexShaderDecl(device,fogDecl.ShaderHandle)==S_OK);
   for(HANDLE declaration:declarations) CHECK(t.pfnDeleteVertexShaderDecl(device,declaration)==S_OK);
}

void native_fragment_states()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE device=&f.legacy;
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps2[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   const UINT ps3[]{0xffff0300,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p2{sizeof(ps2)},p3{sizeof(ps3)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p2,ps2)==S_OK && t.pfnCreatePixelShader(device,&p3,ps3)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p2.ShaderHandle)==S_OK);
   const FLOAT app[]{.25f,.5f,.75f,.625f};const D3DDDIARG_SETPIXELSHADERCONST pc{0,1};
   CHECK(t.pfnSetPixelShaderConst(device,&pc,app)==S_OK);
   Shader *vertex=nullptr,*pixel=nullptr;
   const auto prepare=[&]{return prepare_programmable_shaders(&f.legacy,&vertex,&pixel);};
   const auto state=[&](D3DDDIRENDERSTATETYPE name,UINT value){const D3DDDIARG_RENDERSTATE s{name,value};return t.pfnSetRenderState(device,&s);};
   const auto bytes=[&](ShaderBuffer bank){auto *r=f.device.stage[STAGE_PS].cb[UINT(bank)];CHECK(r && f.io.memory.count(r));return f.io.memory.at(r).data();};
   const auto encoded=[&] {
      const auto alpha=f.legacy.fragment.alpha_words();
      const auto fog=f.legacy.fragment.fog_words();
      CHECK(!std::memcmp(bytes(ShaderBuffer::AlphaTest),alpha.data(),sizeof(alpha)));
      CHECK(!std::memcmp(bytes(ShaderBuffer::Fog),fog.data(),sizeof(fog)));
      CHECK(!std::memcmp(bytes(ShaderBuffer::Float),app,sizeof(app)));
   };
   CHECK(prepare()==S_OK);encoded();const UINT initialMaps=f.io.cbMapAttempts,compiled=creates;
   CHECK(state(D3DDDIRS_ALPHAFUNC,D3DCMP_GREATER)==S_OK && state(D3DDDIRS_ALPHAREF,0x180)==S_OK);
   CHECK(state(D3DDDIRS_FOGCOLOR,0xff1040c0)==S_OK && state(D3DDDIRS_FOGTABLEMODE,D3DFOG_LINEAR)==S_OK);
   CHECK(state(D3DDDIRS_FOGSTART,FragmentParameters::bits(.25f))==S_OK && state(D3DDDIRS_FOGEND,FragmentParameters::bits(1.25f))==S_OK);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==initialMaps && creates==compiled);encoded();
   CHECK(state(D3DDDIRS_ALPHATESTENABLE,1)==S_OK && prepare()==S_OK && f.io.cbMapAttempts==initialMaps+1);encoded();
   CHECK(state(D3DDDIRS_FOGENABLE,1)==S_OK && prepare()==S_OK && f.io.cbMapAttempts==initialMaps+2);encoded();
   CHECK(state(D3DDDIRS_FOGCOLOR,0x801040c0)==S_OK && state(D3DDDIRS_ALPHAREF,128)==S_OK);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==initialMaps+2 && creates==compiled);
   const auto alphaVersion=f.legacy.fragment.alphaVersion,fogVersion=f.legacy.fragment.fogVersion;
   CHECK(state(D3DDDIRS_ALPHAFUNC,9)==E_INVALIDARG && state(D3DDDIRS_FOGTABLEMODE,4)==E_INVALIDARG);
   CHECK(state(D3DDDIRS_FOGDENSITY,0x7f800000)==E_INVALIDARG);
   CHECK(f.legacy.fragment.alphaVersion==alphaVersion && f.legacy.fragment.fogVersion==fogVersion);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==initialMaps+2);
   CHECK(state(D3DDDIRS_FOGDENSITY,FragmentParameters::bits(.5f))==S_OK);f.io.failConstantMap=true;
   CHECK(prepare()==E_OUTOFMEMORY && f.io.cbMapAttempts==initialMaps+3);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==initialMaps+4 && creates==compiled);encoded();
   CHECK(t.pfnSetPixelShader(device,p3.ShaderHandle)==S_OK && prepare()==S_OK);
   CHECK(!(f.device.stage[STAGE_PS].shader->cbMask&1u<<UINT(ShaderBuffer::Fog)));const UINT sm3Maps=f.io.cbMapAttempts;
   CHECK(state(D3DDDIRS_FOGCOLOR,0xff203040)==S_OK && prepare()==S_OK && f.io.cbMapAttempts==sm3Maps);
   CHECK(t.pfnSetPixelShader(device,p2.ShaderHandle)==S_OK && prepare()==S_OK && f.io.cbMapAttempts==sm3Maps+1);encoded();
   CHECK(state(D3DDDIRS_FOGENABLE,0)==S_OK && state(D3DDDIRS_ALPHATESTENABLE,0)==S_OK);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==sm3Maps+3);encoded();
   CHECK(state(D3DDDIRS_FOGENABLE,1)==S_OK && state(D3DDDIRS_ALPHATESTENABLE,1)==S_OK);
   CHECK(prepare()==S_OK && f.io.cbMapAttempts==sm3Maps+5);encoded();
}

// Pixel shaders of version 1 read the matrix, scale and offset of the stages
// in which texbem, texbeml and bem stand.
void native_bump_environment()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   f.legacy.graphics.pfnDraw = [](D3D10DDI_HDEVICE, UINT, UINT) APIENTRY { ++nativeIo->draws; };
   const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000, 0x02000001, 0xc00f0000, 0x90e40000,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x90e40000, 0x02000001, 0xe00f0002, 0x90e40000, 0xffff};
   const std::vector<UINT> codes[]{
      {0xffff0101, 0x42, 0xb00f0000, 0x43, 0xb00f0001, 0xb0e40000, 0x44, 0xb00f0002, 0xb0e40000,
       1, 0x800f0000, 0xb0e40001, 5, 0x800f0000, 0x80e40000, 0xb0e40002, 0xffff}, // Stages 1 and 2.
      {0xffff0104, 0x42, 0x800f0000, 0xb0e40000, 0x40, 0x80070002, 0xb0e40002, 0x59, 0x80030002, 0x80e40002, 0x80e40000,
       0xfffd, 0x42, 0x800f0002, 0x80e40002, 1, 0x800f0000, 0x80e40002, 0xffff}, // The matrix of stage 2.
      {0xffff0101, 0x42, 0xb00f0000, 1, 0x800f0000, 0xb0e40000, 0xffff}};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK);
   HANDLE shaders[3];
   for (UINT i = 0; i < 3; ++i) {
      D3DDDIARG_CREATEPIXELSHADER p{UINT(codes[i].size() * sizeof(UINT))};
      CHECK(t.pfnCreatePixelShader(device, &p, codes[i].data()) == S_OK);
      shaders[i] = p.ShaderHandle;
   }
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   const FLOAT triangle[9]{};
   auto *buffer = native_buffer(f, triangle, sizeof(triangle));
   const D3DDDIARG_SETSTREAMSOURCE stream{0, buffer, 0, 12};
   CHECK(t.pfnSetStreamSource(device, &stream) == S_OK);

   FLOAT stages[8][6]{};
   const auto set = [&](UINT stage, UINT field, FLOAT value) {
      stages[stage][field] = value;
      const D3DDDIARG_TEXTURESTAGESTATE args{stage, D3DDDITEXTURESTAGESTATETYPE(field < 4 ? D3DDDITSS_BUMPENVMAT00 + field :
         D3DDDITSS_BUMPENVLSCALE + field - 4), FragmentParameters::bits(value)};
      CHECK(t.pfnSetTextureStageState(device, &args) == S_OK);
   };
   const auto draw = [&](UINT shader) {
      D3DDDIARG_DRAWPRIMITIVE args{};
      args.PrimitiveType = D3DPT_TRIANGLELIST;
      args.PrimitiveCount = 1;
      const UINT draws = f.io.draws;
      CHECK(t.pfnSetPixelShader(device, shaders[shader]) == S_OK);
      const HRESULT hr = t.pfnDrawPrimitive(device, &args, nullptr);
      CHECK(f.io.draws == draws + (hr == S_OK));
      return hr;
   };
   // Of the bytes behind those the shader reads nothing is known.
   const auto reads = [&](UINT first, UINT end, UINT fields) {
      auto *bank = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::TextureStage)];
      CHECK(bank && f.device.stage[STAGE_PS].shader->cbMask >> UINT(ShaderBuffer::TextureStage) & 1);
      const auto &bytes = f.io.memory.at(bank);
      CHECK(bytes.size() == 16 * sizeof(stages[0]));
      for (UINT i = first; i < end; ++i) CHECK(!std::memcmp(&bytes[i * sizeof(stages[0])], stages[i], fields * sizeof(FLOAT)));
   };
   CHECK(draw(0) == S_OK);
   reads(1, 3, 6);
   for (UINT stage = 0; stage < 8; ++stage)
      for (UINT field = 0; field < 6; ++field) set(stage, field, FLOAT(1 + 8 * stage + field) / 16);
   const auto words = f.legacy.bump.words(); // Of 16 stages, as the compiled shaders have it.
   CHECK(words.size() == 96);
   for (UINT i = 0; i < 96; ++i) CHECK(words[i] == (i < 48 ? FragmentParameters::bits(stages[i / 6][i % 6]) : 0));
   UINT maps = f.io.cbMapAttempts;
   CHECK(draw(0) == S_OK && f.io.cbMapAttempts == maps + 1);
   reads(1, 3, 6);
   // The same values again and draws without a change upload nothing.
   for (UINT field = 0; field < 6; ++field) set(2, field, stages[2][field]);
   CHECK(draw(0) == S_OK && f.io.cbMapAttempts == maps + 1);
   for (UINT field = 0; field < 6; ++field) {
      set(2, field, -stages[2][field]);
      CHECK(draw(0) == S_OK && f.io.cbMapAttempts == maps + 2 + field);
      reads(1, 3, 6);
   }
   // Changes while a shader without them is drawn reach the next one that has.
   CHECK(draw(2) == S_OK);
   maps = f.io.cbMapAttempts;
   set(2, 1, 4);
   CHECK(draw(2) == S_OK && f.io.cbMapAttempts == maps);
   CHECK(draw(1) == S_OK && f.io.cbMapAttempts == maps + 1);
   reads(2, 3, 4);
   set(1, 0, 5);
   f.io.failConstantMap = true;
   CHECK(draw(0) == E_OUTOFMEMORY && !f.io.failConstantMap && draw(0) == S_OK);
   reads(1, 3, 6);
   // What is refused changes nothing, and nothing is known of more stages.
   const D3DDDIARG_TEXTURESTAGESTATE endless{1, D3DDDITSS_BUMPENVMAT00, 0x7f800000}, ninth{8, D3DDDITSS_BUMPENVMAT00, 0x3f800000};
   maps = f.io.cbMapAttempts;
   CHECK(t.pfnSetTextureStageState(device, &endless) == E_INVALIDARG && t.pfnSetTextureStageState(device, &ninth) == D3DERR_NOTAVAILABLE);
   CHECK(draw(0) == S_OK && f.io.cbMapAttempts == maps);
   reads(1, 3, 6);
   CHECK(t.pfnDestroyResource(device, buffer) == S_OK);
}

void native_points()
{
   NativeFixture f;
   auto &t=f.table;const HANDLE device=&f.legacy;
   f.adapter.vk.caps.maxPointSize=64;f.adapter.vk.caps.pointClippingUserOnly=true;
   static UINT expectedCount,expectedStride,expectedTopology;
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);CHECK(count==expectedCount && !start && UINT(d->topology)==expectedTopology);
      CHECK(d->stage[STAGE_VS].shader && d->stage[STAGE_PS].shader && d->vb[0].stride==expectedStride);
      ++nativeIo->draws;
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,
      0x02000001,0xc0010002,0xa0000000,0x02000001,0xe00f0000,0xa0e40001,0xffff};
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0xb00f0000,0x02000001,0x800f0800,0xb0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   const FLOAT constants[]{6,6,6,6,.25f,.5f,.75f,1};const D3DDDIARG_SETVERTEXSHADERCONST vc{0,2};
   CHECK(t.pfnSetVertexShaderConst(device,&vc,constants)==S_OK);
   const FLOAT positions[][4]{{0,0,.5f,1},{.5f,.5f,.5f,1},{-.5f,-.5f,.5f,1}};
   auto *buffer=native_buffer(f,positions,sizeof(positions));const D3DDDIARG_SETSTREAMSOURCE stream{0,buffer,0,16};
   CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,&element)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   const auto state=[&](D3DDDIRENDERSTATETYPE name,UINT value){const D3DDDIARG_RENDERSTATE s{name,value};return t.pfnSetRenderState(device,&s);};
   const auto bits=[](FLOAT f){UINT value;std::memcpy(&value,&f,4);return value;};
   const auto render=[&](D3DPRIMITIVETYPE topology,UINT primitives){
      expectedCount=topology==D3DPT_POINTLIST?primitives:primitives*3;expectedTopology=UINT(topology);
      const D3DDDIARG_DRAWPRIMITIVE draw{topology,0,primitives};return t.pfnDrawPrimitive(device,&draw,nullptr);
   };
   const auto words=[&](Stage stage) {
      std::array<UINT,4> value{};auto *resource=f.device.stage[stage].cb[UINT(ShaderBuffer::Point)];
      CHECK(resource && f.io.memory.count(resource));std::memcpy(value.data(),f.io.memory.at(resource).data(),sizeof(value));return value;
   };
   CHECK(state(D3DDDIRS_POINTSIZE,bits(8))==S_OK && state(D3DDDIRS_POINTSIZE_MIN,bits(2))==S_OK && state(D3DDDIRS_POINTSIZE_MAX,bits(16))==S_OK);
   CHECK(state(D3DDDIRS_POINTSPRITEENABLE,1)==S_OK);expectedStride=16;
   CHECK(render(D3DPT_POINTLIST,2)==S_OK && !f.io.vertexMaps);
   CHECK(words(STAGE_VS)==(std::array<UINT,4>{1,bits(8),bits(2),bits(16)}));CHECK(words(STAGE_PS)[0]==1);
   const UINT compiled=creates,maps=f.io.cbMapAttempts;
   CHECK(render(D3DPT_POINTLIST,2)==S_OK && creates==compiled && f.io.cbMapAttempts==maps);
   CHECK(state(D3DDDIRS_POINTSPRITEENABLE,0)==S_OK && render(D3DPT_POINTLIST,2)==S_OK);
   CHECK(words(STAGE_VS)[0]==1 && !words(STAGE_PS)[0] && f.io.cbMapAttempts==maps+1);
   CHECK(state(D3DDDIRS_POINTSPRITEENABLE,1)==S_OK && render(D3DPT_TRIANGLELIST,1)==S_OK);
   CHECK(!words(STAGE_VS)[0] && !words(STAGE_PS)[0] && f.io.cbMapAttempts==maps+2 && creates==compiled);
   CHECK(state(D3DDDIRS_POINTSIZE_MIN,bits(4))==S_OK);f.io.failConstantMap=true;const UINT draws=f.io.draws;
   CHECK(render(D3DPT_POINTLIST,2)==E_OUTOFMEMORY && f.io.draws==draws);
   CHECK(render(D3DPT_POINTLIST,2)==S_OK && words(STAGE_VS)[2]==bits(4) && words(STAGE_PS)[0]==1);
   const UINT warmMaps=f.io.cbMapAttempts;CHECK(state(D3DDDIRS_POINTSIZE_MAX,bits(3))==E_INVALIDARG && state(D3DDDIRS_POINTSIZE,0x7f800000)==E_INVALIDARG);
   CHECK(render(D3DPT_POINTLIST,2)==S_OK && f.io.cbMapAttempts==warmMaps && creates==compiled);
   const UINT16 indices[]{0,1};CHECK(t.pfnSetIndicesUm(device,2,indices)==S_OK);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed{};indexed.PrimitiveType=D3DPT_POINTLIST;indexed.PrimitiveCount=2;indexed.NumVertices=3;
   CHECK(t.pfnDrawIndexedPrimitive(device,&indexed)==D3DERR_INVALIDCALL);
   const D3DDDIVERTEXELEMENT elements[]{
      {0,0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITIONT,0},
      {0,16,D3DDECLTYPE_FLOAT1,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_PSIZE,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL tl{};tl.NumVertexElements=2;
   CHECK(t.pfnCreateVertexShaderDecl(device,&tl,elements)==S_OK && t.pfnSetVertexShaderDecl(device,tl.ShaderHandle)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,nullptr)==S_OK);
   const FLOAT pointData[][5]{{8,8,.5f,1,0},{16,16,.5f,1,8},{24,24,.5f,1,32}};
   auto *tlBuffer=native_buffer(f,pointData,sizeof(pointData));const D3DDDIARG_SETSTREAMSOURCE tlStream{0,tlBuffer,0,20};
   CHECK(t.pfnSetStreamSource(device,&tlStream)==S_OK);expectedStride=20;
   CHECK(render(D3DPT_POINTLIST,3)==S_OK && f.device.inputLayout->count==2 && !f.io.vertexMaps);
   CHECK(!std::memcmp(f.io.memory.at(f.device.vb[0].buffer).data(),pointData,sizeof(pointData)));
   f.adapter.vk.caps.pointClippingUserOnly=false;CHECK(render(D3DPT_POINTLIST,3)==D3DERR_NOTAVAILABLE);
}

void native_all_streams()
{
   NativeFixture f;
   auto &t=f.table; const HANDLE device=&f.legacy;
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);
      CHECK(count==3 && !start && d->inputLayout && d->inputLayout->count==16 && d->inputLayout->registerMask==0xffff);
      for (UINT i=0;i<16;++i) {
         const auto &element=d->inputLayout->elements[i];
         CHECK(element.InputSlot==i && element.InputRegister==i && element.Format==DXGI_FORMAT_R32G32B32A32_FLOAT);
         const auto &vb=d->vb[i]; CHECK(vb.buffer && !vb.stride && !vb.offset);
         const FLOAT value[]{FLOAT(i),FLOAT(i)+.25f,FLOAT(i)+.5f,1};
         CHECK(nativeIo->memory.at(vb.buffer).size()==sizeof(value));
         CHECK(!std::memcmp(nativeIo->memory.at(vb.buffer).data(),value,sizeof(value)));
      }
      ++nativeIo->draws;
   };
   std::vector<UINT> code{0xfffe0300};
   D3DDDIVERTEXELEMENT elements[16];
   for (UINT i=0;i<16;++i) {
      const UINT semantic=i?0x80000005u|((i-1)<<16):0x80000000;
      code.insert(code.end(),{0x0200001f,semantic,0x900f0000u|i});
      elements[i]={WORD(i),0,D3DDECLTYPE_FLOAT4,D3DDECLMETHOD_DEFAULT,BYTE(i?D3DDECLUSAGE_TEXCOORD:D3DDECLUSAGE_POSITION),BYTE(i?i-1:0)};
      const FLOAT value[]{FLOAT(i),FLOAT(i)+.25f,FLOAT(i)+.5f,1};
      auto *buffer=native_buffer(f,value,sizeof(value));
      D3DDDIARG_SETSTREAMSOURCE stream{i,buffer,0,0}; CHECK(t.pfnSetStreamSource(device,&stream)==S_OK);
   }
   code.insert(code.end(),{0x0200001f,0x80000000,0xe00f0000,0x0200001f,0x80000005,0xe00f0001,
      0x02000001,0xe00f0000,0x90e40000,0x02000001,0x800f0000,0x90e40001});
   for (UINT i=2;i<16;++i) code.insert(code.end(),{0x03000002,0x800f0000,0x80e40000,0x90e40000u|i});
   code.insert(code.end(),{0x02000001,0xe00f0001,0x80e40000,0xffff});
   const UINT ps[]{0xffff0300,0x0200001f,0x80000005,0x900f0000,0x02000001,0x800f0800,0x90e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{UINT(code.size()*4)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,code.data())==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=16;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,elements)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && f.io.residentCreates==16 && !f.io.vertexMaps);
   const UINT compiled=creates; const auto bytes=f.io.bufferUploadBytes;
   CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.residentCreates==16 &&
      f.io.bufferUploadBytes==bytes && !f.io.vertexMaps);
}

void native_instancing()
{
   NativeFixture f;
   auto &t=f.table; const HANDLE device=&f.legacy;
   f.adapter.vk.caps.instanceDivisor=true;
   static struct {
      UINT instances=5,divisor=2,geometryStride=16,geometryOffset=20,instanceStride=12,instanceOffset=4;
      bool indexed=true;
      std::array<UINT,3> colors{};
   } expected;
   expected={};
   static auto verify=+[](D3D10DDI_HDEVICE h,UINT count,UINT instances,UINT start,INT base,UINT firstInstance,bool indexed) {
      auto *d=D(h);
      CHECK(count==3 && instances==expected.instances && !firstInstance && indexed==expected.indexed);
      CHECK(d->indexBuffer || !indexed);
      const int64_t first=indexed?int64_t(base)+2:int64_t(start);
      const auto *layout=d->inputLayout;
      CHECK(layout && layout->count==2 && layout->registerMask==3);
      CHECK(layout->elements[0].InputSlotClass==D3D10_DDI_INPUT_PER_VERTEX_DATA);
      CHECK(layout->elements[1].InputSlot==15 && layout->elements[1].InputSlotClass==D3D10_DDI_INPUT_PER_INSTANCE_DATA);
      CHECK(layout->elements[1].InstanceDataStepRate==expected.divisor);
      const auto &geometry=d->vb[0],&instance=d->vb[15];
      CHECK(geometry.stride==expected.geometryStride && stream_offset(geometry, expected.geometryOffset, first));
      CHECK(instance.stride==expected.instanceStride && stream_offset(instance, expected.instanceOffset, 0));
      const auto &vertices=nativeIo->memory.at(geometry.buffer),&colors=nativeIo->memory.at(instance.buffer);
      for (UINT i=0;i<3;++i) {
         INT vertex=start+i;
         if(indexed) { UINT16 value;std::memcpy(&value,nativeIo->memory.at(d->indexBuffer).data()+d->indexOffset+2*(start+i),2);vertex=INT(value)+base; }
         CHECK(vertex>=0);
         const UINT at=geometry.offset+UINT(vertex)*geometry.stride;
         CHECK(at+12<=vertices.size() && !std::memcmp(vertices.data()+at,nativeIo->expected.data()+3*i,12));
      }
      for (UINT i=0;i<instances;++i) {
         const UINT row=i/expected.divisor,at=instance.offset+row*instance.stride+4;
         CHECK(row<expected.colors.size() && at+4<=colors.size());
         UINT color;std::memcpy(&color,colors.data()+at,4);CHECK(color==expected.colors[row]);
      }
      ++nativeIo->draws;
      if(indexed) ++nativeIo->indexedDraws;
   };
   f.legacy.graphics.pfnDrawIndexedInstanced=[](D3D10DDI_HDEVICE h,UINT count,UINT instances,UINT start,INT base,UINT first) APIENTRY {
      verify(h,count,instances,start,base,first,true);
   };
   f.legacy.graphics.pfnDrawInstanced=[](D3D10DDI_HDEVICE h,UINT count,UINT instances,UINT start,UINT first) APIENTRY {
      verify(h,count,instances,start,0,first,false);
   };
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x0200001f,0x80000005,0x900f0001,
      0x02000001,0xc00f0000,0x90e40000,0x02000001,0xe00f0000,0x90e40001,0xffff};
   const UINT ps[]{0xffff0200,0x0200001f,0x80000000,0xb00f0000,0x02000001,0x800f0800,0xb0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&p,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,p.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT elements[]{
      {0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0},
      {15,4,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_TEXCOORD,0}};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=2;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,elements)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   std::array<BYTE,128> positions{};std::array<BYTE,64> colors{};
   for(UINT i=0;i<5;++i) { const FLOAT xyz[]{FLOAT(i),FLOAT(i)+.25f,FLOAT(i)+.5f};std::memcpy(positions.data()+4+16*i,xyz,12); }
   for(UINT i=0;i<3;++i) {
      std::memcpy(f.io.expected.data()+3*i,positions.data()+4+16*(i+1),12);
      expected.colors[i]=0xff102030+i*0x00102030;std::memcpy(colors.data()+8+12*i,&expected.colors[i],4);
   }
   const auto originalColors=expected.colors;
   auto *geometry=native_buffer(f,positions.data(),positions.size());auto *instance=native_buffer(f,colors.data(),colors.size());
   const UINT16 indices[]{2,3,4};auto *ib=native_buffer(f,indices,sizeof(indices),false,2);
   D3DDDIARG_SETSTREAMSOURCE gs{0,geometry,4,16},is{15,instance,4,12};
   CHECK(t.pfnSetStreamSource(device,&gs)==S_OK && t.pfnSetStreamSource(device,&is)==S_OK);
   D3DDDIARG_SETINDICES si{};si.hIndexBuffer=ib;si.Stride=2;CHECK(t.pfnSetIndices(device,&si)==S_OK);
   const auto frequency=[&](UINT stream,UINT divider) { const D3DDDIARG_SETSTREAMSOURCEFREQ a{stream,divider};return t.pfnSetStreamSourceFreq(device,&a); };
   CHECK(t.pfnSetStreamSourceFreq && frequency(0,D3DSTREAMSOURCE_INDEXEDDATA|5)==S_OK && frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|2)==S_OK);
   D3DDDIARG_DRAWINDEXEDPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;draw.BaseVertexIndex=-1;draw.MinIndex=2;draw.NumVertices=3;
   const auto render=[&]() { return t.pfnDrawIndexedPrimitive(device,&draw); };
   CHECK(render()==S_OK && f.io.residentCreates==3 && !f.io.vertexMaps);
   const auto *layout=f.device.inputLayout;const UINT compiled=creates;const auto bytes=f.io.bufferUploadBytes;
   auto *geometryGpu=f.device.vb[0].buffer,*indexGpu=f.device.indexBuffer;
   CHECK(render()==S_OK && f.device.inputLayout==layout && creates==compiled && f.io.bufferUploadBytes==bytes);
   expected.instances=3;CHECK(frequency(0,D3DSTREAMSOURCE_INDEXEDDATA|3)==S_OK && render()==S_OK && f.device.inputLayout==layout);
   expected.divisor=1;CHECK(frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|1)==S_OK && render()==S_OK && f.device.inputLayout!=layout);
   expected.divisor=2;CHECK(frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|2)==S_OK && render()==S_OK && f.device.inputLayout==layout);
   CHECK(frequency(7,D3DSTREAMSOURCE_INSTANCEDATA|3)==S_OK && render()==S_OK && f.device.inputLayout==layout);
   CHECK(frequency(7,1)==S_OK && render()==S_OK && f.device.inputLayout==layout && creates==compiled);
   CHECK(frequency(16,1)==E_INVALIDARG && frequency(0,0)==E_INVALIDARG && frequency(15,0)==E_INVALIDARG);
   CHECK(frequency(0,D3DSTREAMSOURCE_INSTANCEDATA|1)==E_INVALIDARG && frequency(1,D3DSTREAMSOURCE_INDEXEDDATA|2)==E_INVALIDARG);
   CHECK(frequency(15,D3DSTREAMSOURCE_INDEXEDDATA|D3DSTREAMSOURCE_INSTANCEDATA|1)==E_INVALIDARG && frequency(15,3)==D3DERR_NOTAVAILABLE);
   f.adapter.vk.caps.instanceDivisor=false;CHECK(frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|3)==D3DERR_NOTAVAILABLE);f.adapter.vk.caps.instanceDivisor=true;
   expected.instances=5;CHECK(frequency(0,D3DSTREAMSOURCE_INDEXEDDATA|5)==S_OK && render()==S_OK && f.device.inputLayout==layout);
   D3DDDIARG_DRAWPRIMITIVE plain{};plain.PrimitiveType=D3DPT_TRIANGLELIST;plain.PrimitiveCount=1;
   const UINT before=f.io.draws;CHECK(t.pfnDrawPrimitive(device,&plain,nullptr)==D3DERR_NOTAVAILABLE && f.io.draws==before);
   auto bad=is;bad.Offset=60;CHECK(t.pfnSetStreamSource(device,&bad)==S_OK && render()==E_INVALIDARG && f.io.draws==before);
   CHECK(t.pfnSetStreamSource(device,&is)==S_OK);
   D3DDDIARG_SETSTREAMSOURCEUM up{15,12};CHECK(t.pfnSetStreamSourceUm(device,&up,colors.data()+4)==S_OK);
   expected.instanceStride=8;expected.instanceOffset=0;f.io.failVertexMap=true;
   CHECK(render()==E_OUTOFMEMORY && f.io.draws==before);
   CHECK(render()==S_OK && f.io.vertexMaps==2 && f.device.vb[0].buffer==geometryGpu && f.device.indexBuffer==indexGpu);
   expected.colors[1]^=0x80;std::memcpy(colors.data()+20,&expected.colors[1],4);
   CHECK(render()==S_OK && f.io.vertexMaps==3 && f.device.vb[0].buffer==geometryGpu);
   CHECK(t.pfnSetStreamSource(device,&is)==S_OK);expected.colors=originalColors;expected.instanceStride=12;expected.instanceOffset=4;
   up={0,16};CHECK(t.pfnSetStreamSourceUm(device,&up,positions.data()+4)==S_OK);
   expected.indexed=true;expected.geometryStride=12;expected.geometryOffset=0;
   CHECK(render()==S_OK && f.io.vertexMaps==4 && f.device.vb[15].buffer==R(instance->resource()) && f.device.indexBuffer == indexGpu && !f.io.indexAppends && !f.io.indexDiscards);
   const UINT beforeReset=f.io.draws;
   CHECK(frequency(0,1)==S_OK && render()==D3DERR_INVALIDCALL && f.io.draws==beforeReset);
   CHECK(frequency(15,1)==S_OK && t.pfnSetStreamSource(device,&gs)==S_OK);
   is.Stride=0;CHECK(t.pfnSetStreamSource(device,&is)==S_OK);
   f.legacy.graphics.pfnDraw=[](D3D10DDI_HDEVICE h,UINT count,UINT start) APIENTRY {
      auto *d=D(h);CHECK(count==3 && d->inputLayout->elements[1].InputSlotClass==D3D10_DDI_INPUT_PER_VERTEX_DATA);
      CHECK(!d->inputLayout->elements[1].InstanceDataStepRate && stream_offset(d->vb[0],20,start) && !d->vb[15].stride);
      ++nativeIo->draws;
   };
   plain.VStart=1;CHECK(t.pfnDrawPrimitive(device,&plain,nullptr)==S_OK && f.io.draws==beforeReset+1 && creates==compiled);
   // Index bounds still apply when the VS has only an instance input and a
   // constant position, so there is no per-vertex snapshot loop to check them.
   const UINT instanceOnly[]{0xfffe0200,0x0200001f,0x80000005,0x900f0001,
      0x02000001,0xc00f0000,0xa0e40000,0x02000001,0xe00f0000,0x90e40001,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC only{sizeof(instanceOnly)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&only,instanceOnly)==S_OK && t.pfnSetVertexShaderFunc(device,only.ShaderHandle)==S_OK);
   CHECK(frequency(0,D3DSTREAMSOURCE_INDEXEDDATA|3)==S_OK && frequency(15,D3DSTREAMSOURCE_INSTANCEDATA|1)==S_OK);
   CHECK(t.pfnSetIndicesUm(device,2,indices)==S_OK);
   draw.NumVertices=1;
   const UINT beforeInvalidIndex=f.io.draws;
   CHECK(render()==E_INVALIDARG && f.io.draws==beforeInvalidIndex);
   f.legacy.graphics.pfnDrawInstanced=[](D3D10DDI_HDEVICE h, UINT count, UINT instances, UINT first, UINT firstInstance) APIENTRY {
      auto *d = D(h);
      CHECK(count == 3 && instances == 3 && !first && !firstInstance && !d->indexBuffer);
      CHECK(d->inputLayout->elements[0].InputSlotClass == D3D10_DDI_INPUT_PER_INSTANCE_DATA);
      ++nativeIo->draws;
   };
   draw.NumVertices=3;
   CHECK(render()==S_OK && f.io.draws==beforeInvalidIndex+1);
}

void native_multisample_format_caps()
{
   Fixture f;
   auto &vk=f.adapter.vk;
   vk.caps.sampleLocations=vk.caps.sampleRateShading=true;
   static VkFormat expected;
   static VkImageUsageFlags usage;
   static UINT queries;
   static VkResult reply;
   queries=0;reply=VK_SUCCESS;
   vk.vk.GetPhysicalDeviceImageFormatProperties2=[](VkPhysicalDevice,
      const VkPhysicalDeviceImageFormatInfo2 *query,VkImageFormatProperties2 *out) VKAPI_CALL -> VkResult {
      ++queries;
      CHECK(query && out && query->format==expected && query->format!=VK_FORMAT_UNDEFINED &&
         query->type==VK_IMAGE_TYPE_2D && query->tiling==VK_IMAGE_TILING_OPTIMAL && query->usage==usage);
      if(reply!=VK_SUCCESS)return reply;
      out->imageFormatProperties.sampleCounts=VK_SAMPLE_COUNT_1_BIT|VK_SAMPLE_COUNT_2_BIT|
         VK_SAMPLE_COUNT_4_BIT|VK_SAMPLE_COUNT_8_BIT|VK_SAMPLE_COUNT_16_BIT;
      return VK_SUCCESS;
   };
   const struct {DXGI_FORMAT dxgi;UINT bind;VkFormat storage;} cases[]{
      {DXGI_FORMAT_D24_UNORM_S8_UINT,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D24_UNORM_S8_UINT},
      {DXGI_FORMAT_R24G8_TYPELESS,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D24_UNORM_S8_UINT},
      {DXGI_FORMAT_D32_FLOAT_S8X24_UINT,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D32_SFLOAT_S8_UINT},
      {DXGI_FORMAT_D16_UNORM,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D16_UNORM},
      {DXGI_FORMAT_D32_FLOAT,D3D10_DDI_BIND_DEPTH_STENCIL,VK_FORMAT_D32_SFLOAT},
      {DXGI_FORMAT_R8G8B8A8_UNORM,D3D10_DDI_BIND_RENDER_TARGET,VK_FORMAT_R8G8B8A8_UNORM},
      {DXGI_FORMAT_B8G8R8A8_UNORM,D3D10_DDI_BIND_RENDER_TARGET,VK_FORMAT_B8G8R8A8_UNORM},
   };
   for(const auto &c:cases) {
      expected=c.storage;usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_SAMPLED_BIT;
      usage|=c.bind&D3D10_DDI_BIND_DEPTH_STENCIL?VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT:VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      CHECK(resource_vk_format(&f.device,c.dxgi,c.bind)==expected);
      const UINT before=queries;
      CHECK(target_sample_counts(&f.adapter,c.dxgi,c.bind)==15 && queries==before+1);
      reply=VK_ERROR_FORMAT_NOT_SUPPORTED;
      CHECK(!target_sample_counts(&f.adapter,c.dxgi,c.bind) && queries==before+2);
      reply=VK_SUCCESS;vk.caps.sampleRateShading=false;
      CHECK(target_sample_counts(&f.adapter,c.dxgi,c.bind)==1 && queries==before+3);
      vk.caps.sampleRateShading=true;
   }
   const UINT before=queries;
   CHECK(!target_sample_counts(&f.adapter,DXGI_FORMAT_UNKNOWN,D3D10_DDI_BIND_DEPTH_STENCIL));
   CHECK(!target_sample_counts(&f.adapter,DXGI_FORMAT_R8G8B8A8_UNORM,D3D10_DDI_BIND_DEPTH_STENCIL));
   CHECK(!target_sample_counts(&f.adapter,DXGI_FORMAT_D24_UNORM_S8_UINT,D3D10_DDI_BIND_RENDER_TARGET) && queries==before);
   std::puts("PASS: legacy MSAA capabilities query native depth storage, match resource format, retain physical failure and sample gates");
}

void native_depth_states()
{
   DepthParameters p;
   CHECK(!p.enabled && p.write && p.function==D3DCMP_LESSEQUAL && !p.stencil && !p.twoSided);
   for(UINT state:{D3DRS_ZFUNC,D3DRS_STENCILFUNC,D3DRS_CCW_STENCILFUNC}) {
      for(UINT value=1;value<=8;++value) {
         const auto result=p.update(state,value);CHECK(result==DepthUpdate::Changed || result==DepthUpdate::Unchanged);
         const auto d=p.description(true,true);
         if(state==D3DRS_ZFUNC) CHECK(UINT(d.DepthFunc)==value);
         if(state==D3DRS_STENCILFUNC) CHECK(UINT(d.FrontFace.StencilFunc)==value && UINT(d.BackFace.StencilFunc)==value);
         CHECK(p.update(state,value)==DepthUpdate::Unchanged);
      }
      CHECK(p.update(state,0)==DepthUpdate::Invalid && p.update(state,9)==DepthUpdate::Invalid);
   }
   const UINT ops[]{D3DRS_STENCILFAIL,D3DRS_STENCILZFAIL,D3DRS_STENCILPASS,
      D3DRS_CCW_STENCILFAIL,D3DRS_CCW_STENCILZFAIL,D3DRS_CCW_STENCILPASS};
   for(UINT state:ops) {
      CHECK(p.update(D3DRS_TWOSIDEDSTENCILMODE,1)!=DepthUpdate::Invalid);
      for(UINT value=1;value<=8;++value) {
         CHECK(p.update(state,value)!=DepthUpdate::Invalid);auto d=p.description(true,true);
         const auto &face=state>=D3DRS_CCW_STENCILFAIL?d.BackFace:d.FrontFace;
         const UINT i=state>=D3DRS_CCW_STENCILFAIL?state-D3DRS_CCW_STENCILFAIL:state-D3DRS_STENCILFAIL;
         CHECK(UINT(i==0?face.StencilFailOp:i==1?face.StencilDepthFailOp:face.StencilPassOp)==value);
         CHECK(p.update(state,value)==DepthUpdate::Unchanged);
      }
      CHECK(p.update(state,0)==DepthUpdate::Invalid && p.update(state,9)==DepthUpdate::Invalid);
   }
   CHECK(p.update(D3DRS_ZENABLE,D3DZB_USEW)==DepthUpdate::Unsupported && p.update(D3DRS_ZENABLE,9)==DepthUpdate::Invalid);
   CHECK(p.update(D3DRS_STENCILENABLE,17)==DepthUpdate::Changed && p.update(D3DRS_STENCILENABLE,2)==DepthUpdate::Unchanged);
   CHECK(p.update(D3DRS_STENCILREF,0x1a5)==DepthUpdate::Changed && p.reference==0xa5);
   CHECK(p.update(D3DRS_STENCILREF,0x2a5)==DepthUpdate::Unchanged);
   CHECK(p.update(D3DRS_STENCILMASK,0x12345678)==DepthUpdate::Changed && p.readMask==0x78);
   CHECK(p.update(D3DRS_STENCILWRITEMASK,0xffffff00)==DepthUpdate::Changed && !p.writeMask);
   CHECK(p.update(D3DRS_ZENABLE,D3DZB_TRUE)==DepthUpdate::Changed);
   CHECK(p.description(true,true).DepthEnable && p.description(true,true).StencilEnable);
   CHECK(!p.description(false,false).DepthEnable && !p.description(false,true).StencilEnable && !p.description(true,false).StencilEnable);
   CHECK(p.update(D3DRS_CULLMODE,0)==DepthUpdate::Unhandled);

   NativeFixture f;auto &t=f.table;HANDLE device=&f.legacy;
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   const UINT ps[]{0xffff0200,0x02000001,0x800f0800,0xa0e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};D3DDDIARG_CREATEPIXELSHADER pixel{sizeof(ps)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&v,vs)==S_OK && t.pfnCreatePixelShader(device,&pixel,ps)==S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device,v.ShaderHandle)==S_OK && t.pfnSetPixelShader(device,pixel.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,&element)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   f.io.expected={-1,-1,.5f,-1,3,.5f,3,-1,.5f};D3DDDIARG_SETSTREAMSOURCEUM up{0,12};
   CHECK(t.pfnSetStreamSourceUm(device,&up,f.io.expected.data())==S_OK);
   D3DDDIARG_DRAWPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;
   const auto render=[&]() {return t.pfnDrawPrimitive(device,&draw,nullptr);};
   const auto set=[&](UINT state,UINT value) {const D3DDDIARG_RENDERSTATE a{D3DDDIRENDERSTATETYPE(state),value};return t.pfnSetRenderState(device,&a);};
   Surface depth{};depth.owner=&f.legacy;depth.depthTarget=depth.stencil=true;depth.width=96;depth.height=64;
   depth.format=DXGI_FORMAT_D24_UNORM_S8_UINT;
   register_surface(&f.legacy,&depth);new(depth.view) View{};
   D3DDDIARG_SETDEPTHSTENCIL bind{&depth};CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK);
   CHECK(set(D3DRS_ZENABLE,TRUE)==S_OK && set(D3DRS_STENCILENABLE,TRUE)==S_OK && render()==S_OK);
   auto *state=f.device.depthStencil;CHECK(state && state->desc.DepthEnable && state->desc.StencilEnable);
   CHECK(state->desc.DepthWriteMask==D3D10_DDI_DEPTH_WRITE_MASK_ALL && state->desc.DepthFunc==D3D10_DDI_COMPARISON_LESS_EQUAL);
   CHECK(set(D3DRS_STENCILPASS,D3DSTENCILOP_REPLACE)==S_OK && set(D3DRS_CCW_STENCILPASS,D3DSTENCILOP_INVERT)==S_OK);
   CHECK(render()==S_OK && state->desc.BackFace.StencilPassOp==D3D10_DDI_STENCIL_OP_REPLACE);
   CHECK(set(D3DRS_TWOSIDEDSTENCILMODE,1)==S_OK && render()==S_OK && state->desc.BackFace.StencilPassOp==D3D10_DDI_STENCIL_OP_INVERT);
   CHECK(set(D3DRS_TWOSIDEDSTENCILMODE,0)==S_OK && render()==S_OK && state->desc.BackFace.StencilPassOp==D3D10_DDI_STENCIL_OP_REPLACE);
   CHECK(set(D3DRS_STENCILREF,0x123)==S_OK && render()==S_OK && f.device.stencilRef==0x23);
   f.device.dirty=DIRTY_TEXTURES;CHECK(set(D3DRS_STENCILREF,0x223)==S_OK && f.device.dirty==DIRTY_TEXTURES);
   CHECK(set(D3DRS_STENCILPASS,9)==E_INVALIDARG && f.device.dirty==DIRTY_TEXTURES);
   depth.locked=true;f.changed();const UINT before=f.io.draws;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==before);depth.locked=false;
   depth.width=95;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==before);depth.width=96;
   bind.hZBuffer=nullptr;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK && !state->desc.DepthEnable && !state->desc.StencilEnable);
   bind.hZBuffer=&depth;depth.stencil=false;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK && state->desc.DepthEnable && !state->desc.StencilEnable);
   bind.hZBuffer=(HANDLE)(uintptr_t)1;CHECK(t.pfnSetDepthStencil(device,&bind)==D3DERR_INVALIDCALL && f.legacy.depthTarget==&depth);
   const auto bits=[](float value){UINT word;std::memcpy(&word,&value,4);return word;};
   CHECK(set(D3DRS_DEPTHBIAS,bits(.125f))==D3DERR_NOTAVAILABLE);
   f.adapter.vk.caps.exactUnormDepthBias=true;
   CHECK(set(D3DRS_DEPTHBIAS,bits(.125f))==S_OK && set(D3DRS_SLOPESCALEDEPTHBIAS,bits(-2.f))==S_OK && render()==S_OK);
   CHECK(f.device.rasterizer->exactUnormBias && f.device.rasterizer->depthBiasUnorm==2097152.f);
   CHECK(f.device.rasterizer->desc.DepthBias==0 && f.device.rasterizer->desc.SlopeScaledDepthBias==-2.f);
   f.device.dirty=DIRTY_TEXTURES;
   CHECK(set(D3DRS_DEPTHBIAS,bits(.125f))==S_OK && set(D3DRS_SLOPESCALEDEPTHBIAS,bits(-2.f))==S_OK && f.device.dirty==DIRTY_TEXTURES);
   for(UINT bad : {0x7f800000u,0xff800000u,0x7fc00000u,0x7f800001u}) {
      CHECK(set(D3DRS_DEPTHBIAS,bad)==E_INVALIDARG && set(D3DRS_SLOPESCALEDEPTHBIAS,bad)==E_INVALIDARG);
      CHECK(f.device.dirty==DIRTY_TEXTURES);
   }
   CHECK(set(D3DRS_DEPTHBIAS,0x7f7fffffu)==D3DERR_NOTAVAILABLE && f.device.dirty==DIRTY_TEXTURES);
   bind.hZBuffer=nullptr;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK);
   CHECK(!f.device.rasterizer->exactUnormBias && !f.device.rasterizer->depthBiasUnorm && !f.device.rasterizer->desc.SlopeScaledDepthBias);
   for(DXGI_FORMAT format : {DXGI_FORMAT_D16_UNORM,DXGI_FORMAT_D32_FLOAT,DXGI_FORMAT_D24_UNORM_S8_UINT}) {
      Surface other{};other.owner=&f.legacy;other.depthTarget=true;other.width=96;other.height=64;other.format=format;
      new(other.view) View{};register_surface(&f.legacy,&other);bind.hZBuffer=&other;
      CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK && f.device.rasterizer->exactUnormBias);
      CHECK(f.device.rasterizer->depthBiasUnorm==(format==DXGI_FORMAT_D16_UNORM?8192.f:2097152.f));
      CHECK(f.device.rasterizer->desc.SlopeScaledDepthBias==-2.f);
      bind.hZBuffer=&depth;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK && render()==S_OK);
      CHECK(f.device.rasterizer->depthBiasUnorm==2097152.f);
      unregister_surface(&f.legacy,&other);reinterpret_cast<View *>(other.view)->~View();
   }
   CHECK(set(D3DRS_DEPTHBIAS,bits(-.125f))==S_OK && render()==S_OK && f.device.rasterizer->depthBiasUnorm==-2097152.f);
   CHECK(set(D3DRS_DEPTHBIAS,bits(-0.f))==S_OK && set(D3DRS_SLOPESCALEDEPTHBIAS,bits(-0.f))==S_OK && render()==S_OK);
   CHECK(!f.device.rasterizer->exactUnormBias && !f.device.rasterizer->desc.SlopeScaledDepthBias);
   f.device.dirty=DIRTY_TEXTURES;
   CHECK(set(D3DRS_DEPTHBIAS,0)==S_OK && set(D3DRS_SLOPESCALEDEPTHBIAS,0)==S_OK && f.device.dirty==DIRTY_TEXTURES);
   Surface extra{};extra.owner=&f.legacy;extra.target=true;extra.width=96;extra.height=64;extra.format=DXGI_FORMAT_B8G8R8A8_UNORM;
   f.legacy.targets[3]=&extra;extra.shadowCurrent=f.target.shadowCurrent=depth.shadowCurrent=true;f.changed();
   CHECK(render()==S_OK && !extra.shadowCurrent && !f.target.shadowCurrent);
   CHECK(f.legacy.depthTarget==&depth && !depth.shadowCurrent);
   const UINT beforeMrt=f.io.draws;
   extra.locked=true;f.changed();CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);extra.locked=false;
   extra.width=95;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);extra.width=96;
   extra.height=63;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);extra.height=64;
   extra.samples=4;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);extra.samples=1;
   depth.samples=4;CHECK(render()==D3DERR_INVALIDCALL && f.io.draws==beforeMrt);
   f.target.samples=extra.samples=4;f.changed();
   CHECK(set(D3DRS_MULTISAMPLEMASK,5)==S_OK && render()==S_OK && f.device.sampleMask==5);
   f.device.dirty=DIRTY_TEXTURES;
   CHECK(set(D3DRS_MULTISAMPLEMASK,5)==S_OK && f.device.dirty==DIRTY_TEXTURES);
   CHECK(set(D3DRS_MULTISAMPLEANTIALIAS,FALSE)==S_OK && render()==S_OK && f.device.rasterizer->legacyCenterSamples);
   f.device.dirty=DIRTY_TEXTURES;
   CHECK(set(D3DRS_MULTISAMPLEANTIALIAS,FALSE)==S_OK && f.device.dirty==DIRTY_TEXTURES);
   CHECK(set(D3DRS_MULTISAMPLEANTIALIAS,17)==S_OK && render()==S_OK && !f.device.rasterizer->legacyCenterSamples);
   CHECK(set(D3DRS_MULTISAMPLEMASK,0)==S_OK && render()==S_OK && f.device.sampleMask==0);
   f.target.samples=extra.samples=depth.samples=1;f.changed();
   CHECK(render()==S_OK && f.device.sampleMask==UINT_MAX); // D3D9 ignores the mask on single-sample targets.
   CHECK(set(D3DRS_MULTISAMPLEMASK,UINT_MAX)==S_OK);
   CHECK(render()==S_OK);f.legacy.targets[3]=nullptr;f.changed();
   bind.hZBuffer=nullptr;CHECK(t.pfnSetDepthStencil(device,&bind)==S_OK);
   unregister_surface(&f.legacy,&depth);reinterpret_cast<View *>(depth.view)->~View();
}

void native_shared_textures()
{
   for (bool displayable : {false, true})
   for (D3DDDIFORMAT format : {D3DDDIFMT_X8R8G8B8, D3DDDIFMT_A8R8G8B8, D3DDDIFMT_A8B8G8R8,
                              D3DDDIFMT_A2B10G10R10, D3DDDIFMT_A16B16G16R16F}) {
      if (displayable && format != D3DDDIFMT_X8R8G8B8 && format != D3DDDIFMT_A8R8G8B8) continue;
      NativeFixture f; auto &t = f.table; const HANDLE device = &f.legacy;
      const HANDLE original = reinterpret_cast<HANDLE>(uintptr_t(0x210));
      D3DDDI_SURFACEINFO info{}; info.Width = info.Height = 4; info.Depth = 1;
      D3DDDIARG_CREATERESOURCE2 desc{}; desc.Format = format;
      desc.Pool = displayable ? D3DDDIPOOL_LOCALVIDMEM : D3DDDIPOOL_VIDEOMEMORY;
      desc.pSurfList = &info; desc.SurfCount = desc.MipLevels = 1;
      desc.Flags.Texture = desc.Flags.RenderTarget = desc.Flags.SharedResource = 1;
      desc.Flags.NotLockable = displayable;
      desc.Flags2.IsDisplayable = displayable;
      desc.hResource = original;
      desc.Flags.RenderTarget = 0;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !f.io.imageCreateAttempts && desc.hResource == original);
      desc.Flags.RenderTarget = 1; desc.Flags.CubeMap = 1;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !f.io.imageCreateAttempts);
      desc.Flags.CubeMap = 0; desc.MipLevels = 2;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !f.io.imageCreateAttempts);
      desc.MipLevels = 1; desc.hResource = nullptr;
      CHECK(t.pfnCreateResource2(device, &desc) == E_INVALIDARG && !f.io.imageCreateAttempts);
      desc.hResource = original; f.io.failViewCreate = true;
      CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && desc.hResource == original && f.io.images.empty());
      CHECK(f.io.imageCreates == f.io.imageDestroys);
      CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
      auto *source = static_cast<Surface *>(desc.hResource);
      f.io.openedSource = R(source->resource());
      CHECK(source->externallyWritable && source->texture && source->levels == 1 && !source->lockable);
      CHECK(f.io.lastRuntimeResource == original &&
            f.io.lastMisc == (displayable ? D3DWDDM2_0DDI_RESOURCE_MISC_DISPLAYABLE_SURFACE : D3D10_DDI_RESOURCE_MISC_SHARED) &&
            f.io.openedSource->format == color_format(format)->format);
      CHECK(bool(f.io.openedSource->bind & D3D10_DDI_BIND_PRESENT) == displayable);
      f.legacy.graphics.pfnOpenResource = [](D3D10DDI_HDEVICE h, const D3D10DDIARG_OPENRESOURCE *a,
                                           D3D10DDI_HRESOURCE out, D3D10DDI_HRTRESOURCE rt) APIENTRY {
         CHECK(a->hKMResource.handle == 0x53 && a->NumAllocations == 1 && rt.handle == reinterpret_cast<HANDLE>(uintptr_t(0x211)));
         const auto *in = nativeIo->openedSource;
         auto *r = new (out.pDrvPrivate) Resource();
         r->dev = D(h); r->format = in->format; r->width = in->width; r->height = in->height;
         r->depth = r->mips = r->arraySize = 1; r->bind = in->bind; r->kind = ResKind::Image;
         r->dim = D3D10DDIRESOURCE_TEXTURE2D; r->usage = D3D10_DDI_USAGE_DEFAULT;
         CHECK(nativeIo->images.emplace(r, nativeIo->images.at(const_cast<Resource *>(in))).second);
         ++nativeIo->imageCreates;
      };
      D3DDDI_OPENALLOCATIONINFO2 allocation{};
      D3DDDIARG_OPENRESOURCE open{}; open.NumAllocations = 1; open.pOpenAllocationInfo2 = &allocation;
      open.hKMResource = 0x53; open.PrivateDriverDataSize = 1;
      const HANDLE consumer = reinterpret_cast<HANDLE>(uintptr_t(0x211)); open.hResource = consumer;
      f.io.failViewCreate = true;
      CHECK(t.pfnOpenResource(device, &open) == E_OUTOFMEMORY && open.hResource == consumer && f.io.images.size() == 1);
      CHECK(f.legacy.surfaces == source && !source->next);
      CHECK(t.pfnOpenResource(device, &open) == S_OK);
      auto *opened = static_cast<Surface *>(open.hResource);
      CHECK(opened != source && opened->texture && opened->levels == 1 && opened->target &&
            opened->externallyWritable && !opened->lockable && opened->colorFormat == color_format(format));
      CHECK(t.pfnSetTexture(device, 0, opened) == S_OK);
      D3D10DDI_HSHADERRESOURCEVIEW view{};
      if (color_srgb_format(opened->format) != DXGI_FORMAT_UNKNOWN)
         CHECK(texture_view(opened, true, &view) == S_OK && opened->srgbReady);
      CHECK(texture_target_view(opened, 0) == S_OK && opened->texture[0].colorView);
      CHECK(t.pfnDestroyResource(device, source) == S_OK && f.legacy.sampled[0] == opened && f.io.images.size() == 1);
      CHECK(t.pfnDestroyResource(device, opened) == S_OK && !f.legacy.sampled[0] && f.io.images.empty());
      CHECK(f.io.imageCreates == f.io.imageDestroys && f.io.viewCreates == f.io.viewDestroys);
   }
   std::puts("PASS: legacy9 shared texture runtime handle/layout, reopen SRV/RTV, failed view cleanup and independent wrapper lifetime (CPU model, no shared GPU pixels)");
}

void native_system_surface_notifications()
{
   NativeFixture f;auto &t=f.table;const HANDLE d=&f.legacy;
   std::array<BYTE,48> pixels;for(UINT i=0;i<pixels.size();++i)pixels[i]=BYTE(3*i+7);
   D3DDDI_SURFACEINFO gpuInfo{4,3,1,pixels.data(),16,48};
   D3DDDIARG_CREATERESOURCE2 desc{};desc.Format=D3DDDIFMT_A8R8G8B8;
   desc.Pool=D3DDDIPOOL_VIDEOMEMORY;desc.pSurfList=&gpuInfo;desc.SurfCount=desc.MipLevels=1;desc.Flags.Texture=1;
   CHECK(t.pfnCreateResource2(d,&desc)==S_OK);auto *gpu=static_cast<Surface *>(desc.hResource);
   std::array<BYTE,72> external;external.fill(0xa5);
   D3DDDI_SURFACEINFO systemInfo{4,3,1,external.data(),24,72};
   desc.hResource=nullptr;desc.Pool=D3DDDIPOOL_SYSTEMMEM;desc.Flags.Value=0;desc.pSurfList=&systemInfo;
   CHECK(t.pfnCreateResource2(d,&desc)==S_OK);auto *system=static_cast<Surface *>(desc.hResource);
   CHECK(system->system && system->external==external.data() && system->externalPitch==24);
   D3DDDIARG_BLT copy{};copy.hSrcResource=gpu;copy.hDstResource=system;
   copy.SrcRect=copy.DstRect={0,0,4,3};copy.Flags.Point=1;
   CHECK(t.pfnBlt(d,&copy)==S_OK && f.io.readMaps==1 && f.io.imageCopies==1);
   for(UINT y=0;y<3;++y) {
      CHECK(!std::memcmp(external.data()+24*y,pixels.data()+16*y,16));
      for(UINT x=16;x<24;++x)CHECK(external[24*y+x]==0xa5);
   }
   D3DDDIARG_LOCK lock{};lock.hResource=system;lock.Flags.NotifyOnly=lock.Flags.ReadOnly=lock.Flags.AreaValid=1;
   lock.Area={1,1,3,3};CHECK(t.pfnLock(d,&lock)==S_OK && system->locked && !system->write);
   CHECK(lock.pSurfData==external.data()+28 && lock.Pitch==24 && f.io.readMaps==1 && !f.io.writeMaps);
   CHECK(t.pfnLock(d,&lock)==E_INVALIDARG && system->locked);
   D3DDDIARG_UNLOCK unlock{};unlock.hResource=system;unlock.Flags.NotifyOnly=1;
   CHECK(t.pfnUnlock(d,&unlock)==S_OK && !system->locked);
   CHECK(t.pfnUnlock(d,&unlock)==E_INVALIDARG);
   lock.Flags.ReadOnly=0;lock.Flags.WriteOnly=1;
   CHECK(t.pfnLock(d,&lock)==S_OK && system->write);
   std::memset(lock.pSurfData,0x6c,8);CHECK(t.pfnUnlock(d,&unlock)==S_OK);
   // A later GPU copy must consume updated borrowed bytes, including untouched
   // rows, while never retaining the application's pointer in a GPU command.
   copy.hSrcResource=system;copy.hDstResource=gpu;
   CHECK(t.pfnBlt(d,&copy)==S_OK && f.io.writeMaps==1 && f.io.imageCopies==2);
   const auto &updated=f.io.images.at(R(gpu->resource()))[0];
   for(UINT y=0;y<3;++y)CHECK(!std::memcmp(updated.data()+16*y,external.data()+24*y,16));
   lock.Flags.ReadOnly=1;CHECK(t.pfnLock(d,&lock)==D3DERR_NOTAVAILABLE && !system->locked);
   lock.Flags.WriteOnly=0;f.device.lost=D3DDDIERR_DEVICEREMOVED;
   CHECK(t.pfnLock(d,&lock)==D3DDDIERR_DEVICEREMOVED && !system->locked);
   f.device.lost=S_OK; // CPU fixture only.
   CHECK(t.pfnLock(d,&lock)==S_OK);f.device.lost=D3DDDIERR_DEVICEREMOVED;
   CHECK(t.pfnUnlock(d,&unlock)==D3DDDIERR_DEVICEREMOVED && !system->locked);
   f.device.lost=S_OK;
   // NotifyOnly is limited to preallocated SYSTEMMEM, not driver-owned staging.
   systemInfo.pSysMem=nullptr;desc.hResource=nullptr;
   CHECK(t.pfnCreateResource2(d,&desc)==S_OK);auto *owned=static_cast<Surface *>(desc.hResource);
   lock.hResource=owned;CHECK(t.pfnLock(d,&lock)==D3DERR_NOTAVAILABLE && !owned->locked);
   lock.Flags.NotifyOnly=0;CHECK(t.pfnLock(d,&lock)==S_OK);
   unlock.hResource=owned;CHECK(t.pfnUnlock(d,&unlock)==E_INVALIDARG && owned->locked);
   unlock.Flags.NotifyOnly=0;CHECK(t.pfnUnlock(d,&unlock)==S_OK && !owned->locked);
   CHECK(t.pfnDestroyResource(d,gpu)==S_OK && t.pfnDestroyResource(d,system)==S_OK && t.pfnDestroyResource(d,owned)==S_OK);
   std::puts("PASS: preallocated SYSTEMMEM notify Lock/Unlock, readback padding, CPU write snapshot, owned rejection and loss cleanup");
}

/* Once the GPU has gone away every function says so with the code of this DDI, whatever the driver has met. An error of
 * DestroyResource would say that the resource is still there, so it has none for what was known before. */
void native_loss_codes()
{
   NativeFixture f; auto &t = f.table; const HANDLE d = &f.legacy;
   std::array<BYTE, 48> pixels{};
   D3DDDI_SURFACEINFO info{4, 3, 1, pixels.data(), 16, 48};
   D3DDDIARG_CREATERESOURCE2 desc{}; desc.Format = D3DDDIFMT_A8R8G8B8;
   desc.Pool = D3DDDIPOOL_VIDEOMEMORY; desc.pSurfList = &info; desc.SurfCount = desc.MipLevels = 1; desc.Flags.Texture = 1;
   const auto report = std::exchange(f.device.um.pfnSetErrorCb,
      [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { nativeIo->owner->error = hr; });
   for (HRESULT met : {DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_RESET, D3DDDIERR_DEVICEREMOVED}) {
      HANDLE made[2];
      for (HANDLE &each : made) { desc.hResource = nullptr; CHECK(t.pfnCreateResource2(d, &desc) == S_OK); each = desc.hResource; }
      TG_ERROR(&f.device, met);
      CHECK(f.legacy.error == D3DDDIERR_DEVICEREMOVED);
      desc.hResource = nullptr;
      CHECK(t.pfnCreateResource2(d, &desc) == D3DDDIERR_DEVICEREMOVED);
      D3DDDIARG_BLT copy{}; copy.hSrcResource = made[0]; copy.hDstResource = made[1];
      copy.SrcRect = copy.DstRect = {0, 0, 4, 3}; copy.Flags.Point = 1;
      CHECK(t.pfnBlt(d, &copy) == D3DDDIERR_DEVICEREMOVED);
      D3DDDIARG_LOCK lock{}; lock.hResource = made[0]; lock.Flags.ReadOnly = 1;
      CHECK(t.pfnLock(d, &lock) == D3DDDIERR_DEVICEREMOVED && !static_cast<Surface *>(made[0])->locked);
      for (HANDLE each : made) CHECK(t.pfnDestroyResource(d, each) == S_OK && t.pfnDestroyResource(d, each) == E_INVALIDARG);
      CHECK(!f.legacy.surfaces && f.io.images.empty());
      f.device.lost = S_OK; // CPU fixture only.
   }
   f.device.um.pfnSetErrorCb = report;
   std::puts("PASS: a lost device has one code in every function of Direct3D 9, and its resources are released without an error");
}

void native_color_formats()
{
   for (const auto &format : color_formats) for (UINT dim = 0; dim < 3; ++dim) {
      NativeFixture f; auto &t = f.table; HANDLE device = &f.legacy;
      const auto *storage = format_info(format.format);
      const UINT bytes = storage->bytes, block = (storage->flags & FMT_BC) ? 4 : 1, count = dim == 1 ? 18 : 3;
      std::vector<D3DDDI_SURFACEINFO> info(count);
      std::vector<std::vector<BYTE>> data(count);
      for (UINT i = 0; i < count; ++i) {
         const UINT mip = i % 3, w = 8 >> mip, h = (dim == 1 ? 8 : 4) >> mip, depth = dim == 2 ? 4 >> mip : 1;
         const UINT pitch = (texture_blocks(w, block) + 2) * bytes, slice = pitch * (texture_blocks(h, block) + 1);
         data[i].resize(slice * depth);
         for (UINT j = 0; j < data[i].size(); ++j) data[i][j] = BYTE(i * 13 + j * 7);
         info[i] = {w,h,depth,data[i].data(),pitch,dim == 2 ? slice : 0};
      }
      D3DDDIARG_CREATERESOURCE2 desc{}; desc.Format = format.legacy; desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
      desc.Flags.Texture = 1; desc.Flags.CubeMap = dim == 1; desc.Flags.Volume = dim == 2;
      desc.MipLevels = 3; desc.SurfCount = count; desc.pSurfList = info.data();
      CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
      auto *src = static_cast<Surface *>(desc.hResource);
      CHECK(src->format == format.format && src->colorFormat == &format && src->pixelBytes() == bytes);
      auto *view = reinterpret_cast<View *>(src->view);
      const auto &mapping = view->info.components;
      for (auto pair : {std::pair{mapping.r,format.components.r},std::pair{mapping.g,format.components.g},
                        std::pair{mapping.b,format.components.b},std::pair{mapping.a,format.components.a}})
         if (pair.second != VK_COMPONENT_SWIZZLE_IDENTITY) CHECK(pair.first == pair.second);
      for (UINT sub = 0; sub < count; ++sub) {
         const auto &level = src->texture[sub]; const auto &gpu = f.io.images.at(R(src->resource()))[sub];
         CHECK(level.pitch == texture_blocks(level.width, block) * bytes && level.depth == info[sub].Depth);
         for (UINT z = 0; z < level.depth; ++z) for (UINT y = 0; y < texture_blocks(level.height, block); ++y) {
            const auto *expected = data[sub].data() + z * info[sub].SysMemSlicePitch + y * info[sub].SysMemPitch;
            CHECK(!std::memcmp(level.bytes + z * level.slicePitch + y * level.pitch, expected, level.pitch));
            CHECK(!std::memcmp(gpu.data() + (z * texture_blocks(level.height, block) + y) * level.pitch, expected, level.pitch));
         }
      }
      D3D10DDI_HSHADERRESOURCEVIEW srgb{}; f.legacy.begin();
      if (color_srgb_format(format.format) == DXGI_FORMAT_UNKNOWN) {
         CHECK(texture_view(src, true, &srgb) == D3DERR_NOTAVAILABLE && !src->srgbReady);
      } else {
         CHECK(texture_view(src, true, &srgb) == S_OK && src->srgbReady);
         CHECK(reinterpret_cast<View *>(srgb.pDrvPrivate)->format == color_srgb_format(format.format));
      }
      D3DDDIARG_LOCK lock{}; lock.hResource = src; lock.SubResourceIndex = count - 1;
      lock.Flags.WriteOnly = 1; CHECK(t.pfnLock(device, &lock) == S_OK && lock.Pitch == src->texture[count - 1].pitch);
      std::memset(lock.pSurfData, 0x3c, bytes);
      D3DDDIARG_UNLOCK unlock{}; unlock.hResource = src; unlock.SubResourceIndex = count - 1;
      CHECK(t.pfnUnlock(device, &unlock) == S_OK);
      const auto &last = f.io.images.at(R(src->resource()))[count - 1];
      for (UINT i = 0; i < bytes; ++i) CHECK(last[i] == 0x3c);
      if (dim == 2) continue;
      desc.hResource = nullptr; CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
      auto *dst = static_cast<Surface *>(desc.hResource);
      D3DDDIARG_BLT copy{}; copy.hSrcResource = src; copy.hDstResource = dst;
      copy.SrcSubResourceIndex = copy.DstSubResourceIndex = count - 1;
      copy.SrcRect = copy.DstRect = src->bounds(count - 1);
      CHECK(t.pfnBlt(device, &copy) == S_OK && !dst->texture[count - 1].cpuCurrent);
      lock.hResource = dst; lock.Flags.WriteOnly = 0; lock.Flags.ReadOnly = 1;
      CHECK(t.pfnLock(device, &lock) == S_OK);
      CHECK(!std::memcmp(lock.pSurfData, last.data(), last.size()));
      unlock.hResource = dst; CHECK(t.pfnUnlock(device, &unlock) == S_OK);
      desc.Flags.RenderTarget = 1; desc.hResource = nullptr;
      if (!format.target || format.format == DXGI_FORMAT_A8_UNORM) {
         CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !desc.hResource);
      } else {
         CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
         auto *target = static_cast<Surface *>(desc.hResource);
         const D3DDDIARG_SETRENDERTARGET bind{0,target,count - 1};
         CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
         CHECK(bool(f.device.rtv[0]->formatFlags & FMT_ALPHA_ONE) == target->alphaOne());
      }
   }
}

void native_compressed_updates()
{
   for (D3DDDIFORMAT format : {D3DDDIFMT_DXT1, D3DDDIFMT_DXT5}) {
      NativeFixture f; auto &t = f.table; HANDLE device = &f.legacy;
      const UINT bytes = format == D3DDDIFMT_DXT1 ? 8 : 16;
      std::array<D3DDDI_SURFACEINFO,4> info{}; std::array<std::vector<BYTE>,4> source{}, zeros{};
      for (UINT mip = 0; mip < 4; ++mip) {
         const UINT w = std::max(1u,12u >> mip), h = std::max(1u,8u >> mip), pitch = ((w + 3) / 4 + 1) * bytes;
         source[mip].assign(pitch * ((h + 3) / 4), BYTE(0x30 + mip)); zeros[mip].assign(source[mip].size(), 0);
         info[mip] = {w,h,1,source[mip].data(),pitch,0};
      }
      D3DDDIARG_CREATERESOURCE2 desc{}; desc.Format = format; desc.Pool = D3DDDIPOOL_SYSTEMMEM;
      desc.Flags.Texture = 1; desc.SurfCount = desc.MipLevels = 4; desc.pSurfList = info.data();
      CHECK(t.pfnCreateResource2(device, &desc) == S_OK); auto *src = static_cast<Surface *>(desc.hResource);
      for (UINT i = 0; i < 4; ++i) info[i].pSysMem = zeros[i].data();
      desc.Pool = D3DDDIPOOL_VIDEOMEMORY; desc.hResource = nullptr;
      f.adapter.vk.caps.textureCompressionBC = false;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE && !desc.hResource);
      f.adapter.vk.caps.textureCompressionBC = true;
      CHECK(t.pfnCreateResource2(device, &desc) == S_OK); auto *dst = static_cast<Surface *>(desc.hResource);
      D3DDDIARG_TEXBLT1 copy{}; copy.hSrcResource = src; copy.hDstResource = dst;
      copy.SrcRect = {4,0,12,8}; copy.DstPoint = {4,0};
      CHECK(t.pfnTexBlt1(device, &copy) == S_OK && f.io.imageUpdateBoxes.size() == 4);
      const auto &gpu = f.io.images.at(R(dst->resource()));
      for (UINT mip = 0; mip < 4; ++mip) {
         CHECK(f.io.imageUpdateBoxes[mip].left == (mip ? 0 : 4));
         CHECK(f.io.imageUpdateBoxes[mip].right == LONG(std::max(1u,12u >> mip)));
         for (UINT i = 0; i < gpu[mip].size(); ++i) {
            const BYTE expected = !mip && (i / bytes) % 3 == 0 ? 0 : BYTE(0x30 + mip);
            CHECK(gpu[mip][i] == expected);
         }
      }
      D3DDDIARG_LOCK lock{}; lock.hResource = dst; lock.Flags.WriteOnly = lock.Flags.AreaValid = 1;
      lock.Area = {1,0,4,4}; CHECK(t.pfnLock(device, &lock) == E_INVALIDARG && !lock.pSurfData);
      lock.Area = {4,4,8,8}; CHECK(t.pfnLock(device, &lock) == S_OK && lock.Pitch == 3 * bytes);
      std::memset(lock.pSurfData, 0x5c, bytes);
      D3DDDIARG_UNLOCK unlock{}; unlock.hResource = dst; CHECK(t.pfnUnlock(device, &unlock) == S_OK);
      for (UINT i = 0; i < bytes; ++i) CHECK(gpu[0][4 * bytes + i] == 0x5c);
      D3DDDIARG_UPDATESUBRESOURCEUP up{}; up.hResource = dst; up.Flags.BoxValid = 1;
      up.DstBox = {1,0,4,4,0,1}; up.RowPitch = bytes; up.pSysMemUP = source[0].data();
      const UINT uploads = f.io.textureUploads;
      CHECK(t.pfnUpdateSubresourceUP(device, &up) == E_INVALIDARG && f.io.textureUploads == uploads);
      copy.DstPoint = {0,0};
      CHECK(t.pfnTexBlt1(device, &copy) == D3DERR_NOTAVAILABLE && f.io.textureUploads == uploads);
   }
}

void native_render_target_textures()
{
   for (bool cube : {false, true}) {
      NativeFixture f; auto &t = f.table; HANDLE device = &f.legacy;
      std::vector<D3DDDI_SURFACEINFO> info(cube ? 24 : 4);
      for (UINT i = 0; i < info.size(); ++i) { info[i].Width = info[i].Height = 8u >> (i % 4); }
      D3DDDIARG_CREATERESOURCE2 desc{};
      desc.Format = D3DDDIFMT_A8R8G8B8; desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
      desc.Flags.Texture = desc.Flags.RenderTarget = 1; desc.Flags.CubeMap = cube;
      desc.SurfCount = UINT(info.size()); desc.MipLevels = 4; desc.pSurfList = info.data();
      auto make = [&]() {
         desc.hResource = nullptr; CHECK(t.pfnCreateResource2(device, &desc) == S_OK);
         return static_cast<Surface *>(desc.hResource);
      };
      f.io.failImageCreate = true;
      CHECK(t.pfnCreateResource2(device, &desc) == E_OUTOFMEMORY && !desc.hResource);
      auto *target = make();
      CHECK(target->target && !target->lockable && !target->texture[0].bytes && !target->needsTextureUpload);
      desc.Pool = D3DDDIPOOL_SYSTEMMEM;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE);
      desc.Pool = D3DDDIPOOL_VIDEOMEMORY; desc.Flags.Dynamic = 1;
      CHECK(t.pfnCreateResource2(device, &desc) == D3DERR_NOTAVAILABLE); desc.Flags.Dynamic = 0;
      desc.Flags.RenderTarget = 0; desc.Pool = D3DDDIPOOL_SYSTEMMEM;
      auto *readback = make(); desc.Pool = D3DDDIPOOL_VIDEOMEMORY;
      auto *sampled = make();
      D3DDDIARG_SETRENDERTARGET bind{0, target, 0};
      f.io.failViewCreate = true;
      f.legacy.stale = 0;
      CHECK(t.pfnSetRenderTarget(device, &bind) == E_OUTOFMEMORY && !target->texture[0].colorView && f.legacy.targets[0] == &f.target);
      for (UINT sub = 0; sub < target->subresources(); ++sub) {
         bind.SubResourceIndex = sub;
         CHECK(!f.legacy.stale && t.pfnSetRenderTarget(device, &bind) == S_OK && f.legacy.stale == STALE_ALL);
         CHECK(f.legacy.targets[0] == target && f.legacy.targetSubresources[0] == sub);
         const auto *v = f.device.rtv[0];
         CHECK(v && v->type == ViewType::RTV && v != reinterpret_cast<View *>(target->view));
         CHECK(v->info.subresourceRange.baseMipLevel == sub % 4 && v->info.subresourceRange.baseArrayLayer == sub / 4);
         const UINT views = f.io.targetViews;
         CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK && views == f.io.targetViews);
         D3DDDIARG_LOCK locked{}; locked.hResource = target; locked.SubResourceIndex = sub;
         f.legacy.stale = 0;
         CHECK(t.pfnLock(device, &locked) == D3DERR_INVALIDCALL && !locked.pSurfData && f.legacy.stale == STALE_ALL);
         D3DDDIARG_CLEAR clear{}; clear.Flags = D3DCLEAR_TARGET | 8; clear.FillColor = 0xff123400u + sub;
         CHECK(t.pfnClear(device, &clear, 0, nullptr) == S_OK);
         const auto &bytes = f.io.images.at(R(target->resource()))[sub];
         for (size_t i = 0; i < bytes.size(); i += 4) {
            UINT pixel = 0; std::memcpy(&pixel, bytes.data() + i, 4); CHECK(pixel == clear.FillColor);
         }
         D3DDDIARG_BLT copy{}; copy.hSrcResource = target; copy.hDstResource = readback;
         copy.SrcSubResourceIndex = copy.DstSubResourceIndex = sub;
         copy.SrcRect = copy.DstRect = target->bounds(sub);
         CHECK(t.pfnBlt(device, &copy) == S_OK);
         CHECK(!std::memcmp(readback->texture[sub].bytes, bytes.data(), bytes.size()));
         copy.hDstResource = sampled;
         CHECK(t.pfnBlt(device, &copy) == S_OK && !sampled->texture[sub].cpuCurrent);
         locked.hResource = sampled; locked.Flags.ReadOnly = locked.Flags.DoNotWait = 1;
         f.io.failReadMap = true;
         CHECK(t.pfnLock(device, &locked) == D3DERR_WASSTILLDRAWING && !sampled->texture[sub].locked && !sampled->texture[sub].cpuCurrent);
         CHECK(t.pfnLock(device, &locked) == S_OK && sampled->texture[sub].cpuCurrent);
         CHECK(!std::memcmp(locked.pSurfData, bytes.data(), bytes.size()));
         D3DDDIARG_UNLOCK unlock{}; unlock.hResource = sampled; unlock.SubResourceIndex = sub;
         CHECK(t.pfnUnlock(device, &unlock) == S_OK);
         const UINT maps = f.io.readMaps;
         f.legacy.stale = 0; // No draw samples this texture.
         CHECK(t.pfnLock(device, &locked) == S_OK && f.io.readMaps == maps);
         CHECK(t.pfnUnlock(device, &unlock) == S_OK && !f.legacy.stale);
      }
      bind.SubResourceIndex = target->subresources();
      CHECK(t.pfnSetRenderTarget(device, &bind) == E_INVALIDARG && !f.legacy.stale);
      bind.SubResourceIndex = 2; CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
      D3DDDIARG_VIEWPORTINFO viewport{0, 0, 3, 2};
      CHECK(t.pfnSetViewport(device, &viewport) == D3DERR_INVALIDCALL);
      viewport.Width = 2; CHECK(t.pfnSetViewport(device, &viewport) == S_OK);
      bind.RenderTargetIndex = 1;
      CHECK(t.pfnSetRenderTarget(device, &bind) == D3DERR_INVALIDCALL);
      if (cube) {
         bind.SubResourceIndex = 6;
         CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK && f.legacy.targetSubresources[1] == 6);
      }
      // Per-level UP and SYSTEMMEM uploads retain the other rendered levels.
      const UINT marker = 0xffabcdef;
      D3DDDIARG_UPDATESUBRESOURCEUP up{}; up.hResource = target; up.SubResourceIndex = 3;
      up.pSysMemUP = &marker; up.RowPitch = 4;
      CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK);
      CHECK(!std::memcmp(f.io.images.at(R(target->resource()))[3].data(), &marker, 4));
      D3DDDIARG_BLT copy{}; copy.hSrcResource = readback; copy.hDstResource = target;
      copy.SrcSubResourceIndex = copy.DstSubResourceIndex = 3; copy.SrcRect = copy.DstRect = {0, 0, 1, 1};
      CHECK(t.pfnBlt(device, &copy) == S_OK && !std::memcmp(f.io.images.at(R(target->resource()))[3].data(), readback->texture[3].bytes, 4));
      // Overlap retains the common copy semantics, and a failed copy does not invalidate
      // the destination's still-current mirror or report success.
      auto &bytes = f.io.images.at(R(target->resource()))[0];
      for (UINT i = 0; i < 64; ++i) std::memcpy(bytes.data() + i * 4, &i, 4);
      const auto before = bytes;
      copy.hSrcResource = copy.hDstResource = target; copy.SrcSubResourceIndex = copy.DstSubResourceIndex = 0;
      copy.SrcRect = {0, 0, 7, 8}; copy.DstRect = {1, 0, 8, 8};
      CHECK(t.pfnBlt(device, &copy) == S_OK);
      for (UINT y = 0; y < 8; ++y) CHECK(!std::memcmp(bytes.data() + (y * 8 + 1) * 4, before.data() + y * 32, 28));
      copy.hDstResource = sampled; copy.SrcRect = copy.DstRect = {0, 0, 8, 8};
      f.io.failCopy = true;
      CHECK(t.pfnBlt(device, &copy) == E_OUTOFMEMORY && sampled->texture[0].cpuCurrent);
      CHECK(t.pfnBlt(device, &copy) == S_OK && !sampled->texture[0].cpuCurrent);
      // Partial UP after GPU writes must not turn an incomplete CPU mirror valid.
      up.hResource = sampled; up.SubResourceIndex = 0; up.Flags.BoxValid = 1; up.DstBox = {0, 0, 1, 1, 0, 1};
      CHECK(t.pfnUpdateSubresourceUP(device, &up) == S_OK && !sampled->texture[0].cpuCurrent);
      D3DDDIARG_LOCK lock{}; lock.hResource = sampled; lock.Flags.WriteOnly = lock.Flags.AreaValid = 1; lock.Area = {7, 7, 8, 8};
      CHECK(t.pfnLock(device, &lock) == S_OK && sampled->texture[0].cpuCurrent);
      CHECK(!std::memcmp(sampled->texture[0].bytes, &marker, 4));
      std::memcpy(lock.pSurfData, &marker, 4);
      D3DDDIARG_UNLOCK unlock{}; unlock.hResource = sampled;
      f.io.failTextureUpload = true;
      CHECK(t.pfnUnlock(device, &unlock) == E_OUTOFMEMORY && sampled->needsTextureUpload);
      f.legacy.begin(); CHECK(prepare_texture(sampled) == S_OK && !sampled->needsTextureUpload);
      D3DDDIARG_TEXBLT1 tex{}; tex.hSrcResource = target; tex.hDstResource = sampled; tex.SrcRect = {0, 0, 8, 8};
      CHECK(t.pfnTexBlt1(device, &tex) == S_OK);
      for (UINT i = 0; i < 4; ++i) CHECK(!sampled->texture[i].cpuCurrent &&
         f.io.images.at(R(sampled->resource()))[i] == f.io.images.at(R(target->resource()))[i]);
      CHECK(t.pfnSetTexture(device, 0, target) == S_OK);
      // Exercise actual shader preparation, active feedback rejection and warm
      // sampling after switching the attachment to a different GPU-only texture.
      const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
         0x02000001, 0xc00f0000, 0x90e40000, 0x02000001, 0xe00f0000, 0xa0e40000, 0xffff};
      const UINT ps[]{0xffff0200, 0x0200001f, 0x80000000, 0xb00f0000,
         0x0200001f, cube ? 0x98000000u : 0x90000000u, 0xa00f0800,
         0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800, 0x02000001, 0x800f0800, 0x80e40000, 0xffff};
      D3DDDIARG_CREATEVERTEXSHADERFUNC vertex{sizeof(vs)}; D3DDDIARG_CREATEPIXELSHADER pixel{sizeof(ps)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &vertex, vs) == S_OK && t.pfnCreatePixelShader(device, &pixel, ps) == S_OK);
      CHECK(t.pfnSetVertexShaderFunc(device, vertex.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, pixel.ShaderHandle) == S_OK);
      const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{}; decl.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
      f.io.expected = {-1,-1,.5f,-1,3,.5f,3,-1,.5f}; const D3DDDIARG_SETSTREAMSOURCEUM stream{0,12};
      CHECK(t.pfnSetStreamSourceUm(device, &stream, f.io.expected.data()) == S_OK);
      bind = {1, nullptr, 0}; CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
      bind = {0, target, 0}; CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
      D3DDDIARG_DRAWPRIMITIVE draw{}; draw.PrimitiveType = D3DPT_TRIANGLELIST; draw.PrimitiveCount = 1;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL && !f.io.draws);
      desc.Flags.RenderTarget = 1; auto *output = make();
      bind.hRenderTarget = output; CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
      const UINT uploads = f.io.textureUploads, compiled = creates, maps = f.io.cbMapAttempts, views = f.io.viewCreates;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.textureUploads == uploads &&
         creates == compiled && f.io.cbMapAttempts == maps && f.io.viewCreates == views);
      if (!cube) {
         desc.SurfCount = desc.MipLevels = 1;
         auto *single = make();
         bind.hRenderTarget = single;
         CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK && t.pfnSetTexture(device, 0, single) == S_OK);
         const UINT before = f.io.draws, copies = f.io.imageCopies;
         f.io.failImageCreate = true;
         CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && !single->feedback);
         f.io.failViewCreate = true;
         CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && !single->feedback);
         f.io.failCopy = true;
         CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && single->feedback);
         CHECK(f.io.draws == before && f.io.imageCopies == copies);
         auto *snapshot = single->feedback->common();
         for (UINT i = 1; i <= 2; ++i) {
            f.io.images.at(single->common())[0][0] = BYTE(31 * i);
            CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
            CHECK(f.io.draws == before + i && f.io.imageCopies == copies + i);
            CHECK(f.device.stage[STAGE_PS].srv[0]->res == snapshot &&
                  f.io.images.at(snapshot) == f.io.images.at(single->common()));
         }
         bind.hRenderTarget = output;
         CHECK(t.pfnSetRenderTarget(device, &bind) == S_OK);
         CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.imageCopies == copies + 2);
         CHECK(f.device.stage[STAGE_PS].srv[0]->res == single->common());
         CHECK(t.pfnDestroyResource(device, single) == S_OK && !f.io.images.count(snapshot));
         std::puts("PASS: legacy9 2D feedback snapshot, retry, refresh, unbind and teardown");
      }
      CHECK(t.pfnDestroyResource(device, output) == S_OK);
      CHECK(t.pfnDestroyResource(device, target) == S_OK && !f.legacy.targets[0] && !f.legacy.targets[1] && !f.legacy.sampled[0]);
      CHECK(!f.legacy.targetSubresources[0] && !f.legacy.targetSubresources[1]);
   }
}

void native_mrt_outputs()
{
   NativeFixture f;auto &t=f.table;HANDLE device=&f.legacy;
   const UINT vs[]{0xfffe0200,0x0200001f,0x80000000,0x900f0000,0x02000001,0xc00f0000,0x90e40000,0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC vertex{sizeof(vs)};
   CHECK(t.pfnCreateVertexShaderFunc(device,&vertex,vs)==S_OK && t.pfnSetVertexShaderFunc(device,vertex.ShaderHandle)==S_OK);
   const D3DDDIVERTEXELEMENT element{0,0,D3DDECLTYPE_FLOAT3,D3DDECLMETHOD_DEFAULT,D3DDECLUSAGE_POSITION,0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};decl.NumVertexElements=1;
   CHECK(t.pfnCreateVertexShaderDecl(device,&decl,&element)==S_OK && t.pfnSetVertexShaderDecl(device,decl.ShaderHandle)==S_OK);
   f.io.expected={-1,-1,.5f,-1,3,.5f,3,-1,.5f};const D3DDDIARG_SETSTREAMSOURCEUM stream{0,12};
   CHECK(t.pfnSetStreamSourceUm(device,&stream,f.io.expected.data())==S_OK);
   Surface targets[3]{};
   for(UINT i=0;i<3;++i) {
      targets[i].owner=&f.legacy;targets[i].target=true;targets[i].width=96;targets[i].height=64;
      targets[i].format=DXGI_FORMAT_B8G8R8A8_UNORM;f.legacy.targets[i+1]=&targets[i];
   }
   D3DDDIARG_DRAWPRIMITIVE draw{};draw.PrimitiveType=D3DPT_TRIANGLELIST;draw.PrimitiveCount=1;
   for(UINT version:{0xffff0200u,0xffff0300u}) for(UINT mask:{1u,2u,3u,4u,7u,8u,15u}) {
      std::vector<UINT> ps{version};
      for(UINT i=0;i<4;++i) if(mask&(1u<<i)) ps.insert(ps.end(),{0x02000001,0x800f0800|i,0xa0e40000|i});
      ps.push_back(0xffff);D3DDDIARG_CREATEPIXELSHADER pixel{UINT(ps.size()*4)};
      if(version==0xffff0200u && (mask&(mask+1u))) {
         CHECK(t.pfnCreatePixelShader(device,&pixel,ps.data())==E_INVALIDARG && !pixel.ShaderHandle);
         continue;
      }
      CHECK(t.pfnCreatePixelShader(device,&pixel,ps.data())==S_OK && t.pfnSetPixelShader(device,pixel.ShaderHandle)==S_OK);
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK);
      CHECK(f.device.stage[STAGE_PS].shader && f.device.stage[STAGE_PS].shader->outputRegisters==mask);
      const UINT compiled=creates,maps=f.io.cbMapAttempts,draws=f.io.draws;
      CHECK(t.pfnDrawPrimitive(device,&draw,nullptr)==S_OK && creates==compiled && f.io.cbMapAttempts==maps && f.io.draws==draws+1);
   }
   const UINT invalid[]{0xffff0200,0x02000001,0x800f0804,0xa0e40000,0xffff};
   D3DDDIARG_CREATEPIXELSHADER rejected{sizeof(invalid)};
   CHECK(t.pfnCreatePixelShader(device,&rejected,invalid)==E_INVALIDARG && !rejected.ShaderHandle);
   for(UINT i=1;i<4;++i) f.legacy.targets[i]=nullptr;
}

void native_dynamic_textures()
{
   for (UINT minor : {1u, 2u, 3u, 4u}) {
      NativeFixture f;
      auto &t = f.table;
      HANDLE device = &f.legacy;
      const UINT slot = minor == 4 ? 5 : 3;
      Surface *textures[4]{}; // 2D, cube, volume, a second volume.
      for (UINT i = 0; i < 4; ++i) {
         const UINT dimension = std::min(i, 2u);
         D3DDDI_SURFACEINFO surfaces[6]{};
         D3DDDIARG_CREATERESOURCE2 create{};
         create.Format = D3DDDIFMT_A8R8G8B8;
         create.Pool = D3DDDIPOOL_VIDEOMEMORY;
         create.MipLevels = 1;
         create.SurfCount = dimension == 1 ? 6 : 1;
         create.Flags.Texture = 1;
         create.Flags.CubeMap = dimension == 1;
         create.Flags.Volume = dimension == 2;
         create.pSurfList = surfaces;
         for (UINT n = 0; n < create.SurfCount; ++n) {
            surfaces[n].Width = surfaces[n].Height = 2;
            surfaces[n].Depth = dimension == 2 ? 2 : 1;
         }
         CHECK(t.pfnCreateResource2(device, &create) == S_OK);
         textures[i] = static_cast<Surface *>(create.hResource);
      }
      const UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
         0x02000001, 0xc00f0000, 0x90e40000, 0x02000001, 0xe00f0000 | slot, 0xa0e40000, 0xffff};
      const std::vector<UINT> ps = minor == 4 ?
         std::vector<UINT>{0xffff0104, 0x42, 0x800f0005, 0xb0e40005, 1, 0x800f0000, 0x80e40005, 0xffff} :
         std::vector<UINT>{0xffff0100 | minor, 0x42, 0xb00f0003, 1, 0x800f0000, 0xb0e40003, 0xffff};
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
      D3DDDIARG_CREATEPIXELSHADER p{UINT(ps.size() * 4)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps.data()) == S_OK);
      CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
      const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
      decl.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
      f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
      const auto vertices = f.io.expected;
      D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
      CHECK(t.pfnSetStreamSourceUm(device, &stream, vertices.data()) == S_OK);
      const FLOAT coordinates[]{0.25f, 0.5f, 0.75f, 1};
      D3DDDIARG_SETVERTEXSHADERCONST constant{0, 1};
      CHECK(t.pfnSetVertexShaderConst(device, &constant, coordinates) == S_OK);
      D3DDDIARG_DRAWPRIMITIVE draw{};
      draw.PrimitiveType = D3DPT_TRIANGLELIST;
      draw.PrimitiveCount = 1;
      const auto render = [&]() { return t.pfnDrawPrimitive(device, &draw, nullptr); };
      const auto word = [&](UINT field) {
         auto *buffer = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Sampler)];
         CHECK(buffer && f.io.memory.count(buffer));
         const auto &bytes = f.io.memory.at(buffer);
         const UINT offset = (slot * 7 + field) * 4;
         CHECK(offset + 4 <= bytes.size());
         UINT value;
         std::memcpy(&value, bytes.data() + offset, 4);
         return value;
      };
      const auto bound = [&](Surface *texture, bool srgb = false) {
         for (UINT dimension = 0; dimension < 3; ++dimension) {
            auto *view = texture && texture->textureDimension() == dimension ?
               reinterpret_cast<View *>(srgb ? texture->srgbView : texture->view) : nullptr;
            CHECK(f.device.stage[STAGE_PS].srv[shader_texture_slot(slot, dimension)] == view);
         }
         CHECK(word(0) == (texture ? shader_sampler_type(texture->textureDimension()) : 0));
         CHECK(word(3) == (texture ? 0u : 1u));
      };
      CHECK(render() == S_OK && f.io.samplerCreates == 1);
      bound(nullptr);
      const UINT compiled = creates;
      CHECK(legacy_pixel_projection(&f.legacy) == (minor <= 3));
      const UINT projectionMaps = f.io.cbMapAttempts;
      D3DDDIARG_TEXTURESTAGESTATE projection{slot,D3DDDITSS_TEXTURETRANSFORMFLAGS,D3DTTFF_PROJECTED};
      CHECK(t.pfnSetTextureStageState(device,&projection)==S_OK && f.legacy.projectedSamplers==(1u<<slot));
      CHECK(render()==S_OK && word(2)==1 && f.io.cbMapAttempts==projectionMaps+1 && creates==compiled);
      CHECK(t.pfnSetTextureStageState(device,&projection)==S_OK && render()==S_OK && f.io.cbMapAttempts==projectionMaps+1);
      projection.Value=0;CHECK(t.pfnSetTextureStageState(device,&projection)==S_OK && render()==S_OK);
      CHECK(!word(2) && !f.legacy.projectedSamplers && f.io.cbMapAttempts==projectionMaps+2 && creates==compiled);
      for (UINT i = 0; i < 4; ++i) {
         const UINT maps = f.io.cbMapAttempts;
         CHECK(t.pfnSetTexture(device, slot, textures[i]) == S_OK);
         CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)] == (i == 3 ? 0u : 1u << slot));
         CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)]);
         CHECK(render() == S_OK);
         bound(textures[i]);
         CHECK(f.io.cbMapAttempts == maps + (i == 3 ? 0 : 1));
         CHECK(creates == compiled && f.io.samplerCreates == 1);
         const UINT warm = f.io.cbMapAttempts;
         CHECK(t.pfnSetTexture(device, slot, textures[i]) == S_OK && render() == S_OK);
         CHECK(f.io.cbMapAttempts == warm && creates == compiled && f.io.samplerCreates == 1);
         D3DDDIARG_TEXTURESTAGESTATE srgb{slot, D3DDDITSS_SRGBTEXTURE, 1};
         CHECK(t.pfnSetTextureStageState(device, &srgb) == S_OK && render() == S_OK);
         bound(textures[i], true);
         srgb.Value = 0;
         CHECK(t.pfnSetTextureStageState(device, &srgb) == S_OK && render() == S_OK);
         bound(textures[i]);
         CHECK(f.io.cbMapAttempts == warm && creates == compiled && f.io.samplerCreates == 1);
      }
      CHECK(t.pfnSetTexture(device, slot, textures[1]) == S_OK);
      f.io.failConstantMap = true;
      const UINT before = f.io.draws;
      CHECK(render() == E_OUTOFMEMORY && f.io.draws == before);
      CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)]); // CPU snapshot captured, GPU dirty retained.
      CHECK(render() == S_OK);
      bound(textures[1]);
      CHECK(t.pfnDestroyResource(device, textures[1]) == S_OK);
      CHECK(render() == S_OK);
      bound(nullptr);
      CHECK(t.pfnSetTexture(device, slot, textures[1]) == D3DERR_INVALIDCALL); // Stale handle does not mutate binding.
      CHECK(render() == S_OK && creates == compiled && f.io.samplerCreates == 1);
      bound(nullptr);
      CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   }
}

void common_sampler_cube_mode()
{
   Fixture f;
   D3D10DDI_DEVICEFUNCS table{};
   state_fill_table(&table);
   static struct {
      VkSamplerCreateInfo info;
      UINT created, destroyed;
      HRESULT error;
   } observed;
   f.device.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *info,
         const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
      observed.info = *info;
      ++observed.created;
      *out = (VkSampler)(uintptr_t)1;
      return VK_SUCCESS;
   };
   f.device.vk.DestroySampler = [](VkDevice, VkSampler sampler, const VkAllocationCallbacks *) VKAPI_CALL {
      CHECK(sampler == (VkSampler)(uintptr_t)1);
      ++observed.destroyed;
   };
   f.device.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { observed.error = hr; };
   for (bool supported : {false, true}) {
      f.adapter.vk.caps.nonSeamlessCubeMap = supported;
      for (bool legacy : {false, true}) {
         observed = {};
         Sampler sampler{};
         D3D10_DDI_SAMPLER_DESC desc{};
         desc.Filter = static_cast<D3D10_DDI_FILTER>(legacy ? sampler_non_seamless_cube_bit : 0);
         desc.AddressU = desc.AddressV = desc.AddressW = D3D10_DDI_TEXTURE_ADDRESS_CLAMP;
         table.pfnCreateSampler(f.legacy.handle(), &desc, {&sampler}, {});
         if (legacy && !supported) {
            CHECK(observed.error == DXGI_ERROR_UNSUPPORTED && !observed.created && !sampler.sampler);
            continue;
         }
         CHECK(observed.error == S_OK && observed.created == 1);
         CHECK(observed.info.flags == (legacy ? VK_SAMPLER_CREATE_NON_SEAMLESS_CUBE_MAP_BIT_EXT : 0));
         CHECK(observed.info.minFilter == VK_FILTER_NEAREST && observed.info.magFilter == VK_FILTER_NEAREST &&
               observed.info.mipmapMode == VK_SAMPLER_MIPMAP_MODE_NEAREST);
         CHECK(observed.info.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
         table.pfnDestroySampler(f.legacy.handle(), {&sampler});
         retire(&f.device, true);
         CHECK(observed.destroyed == 1);
      }
   }
}

void native_sampler_states()
{
   // Both alpha families and all image dimensions share sampler semantics but
   // need different linear/sRGB views. These controls still require Windows.
   for (UINT kind = 0; kind < 6; ++kind) {
      NativeFixture f;
      auto &t = f.table;
      HANDLE device = &f.legacy;
      const UINT dimension = kind % 3;
      std::array<D3DDDI_SURFACEINFO, 12> info{};
      D3DDDIARG_CREATERESOURCE2 create{};
      create.Format = kind < 3 ? D3DDDIFMT_A8R8G8B8 : D3DDDIFMT_X8R8G8B8;
      create.Pool = D3DDDIPOOL_VIDEOMEMORY;
      create.MipLevels = 2;
      create.SurfCount = dimension == 1 ? 12 : 2;
      create.Flags.Texture = 1;
      create.Flags.CubeMap = dimension == 1;
      create.Flags.Volume = dimension == 2;
      create.pSurfList = info.data();
      for (UINT sub = 0; sub < create.SurfCount; ++sub) {
         info[sub].Width = info[sub].Height = 4 >> (sub % 2);
         info[sub].Depth = dimension == 2 ? info[sub].Width : 0;
      }
      CHECK(t.pfnCreateResource2(device, &create) == S_OK);
      auto *texture = static_cast<Surface *>(create.hResource);
      if (dimension == 1) {
         f.adapter.vk.caps.nonSeamlessCubeMap = false;
         CHECK(t.pfnSetTexture(device, 15, texture) == D3DERR_NOTAVAILABLE && !f.legacy.sampled[15]);
         CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)]);
         CHECK(t.pfnSetTexture(device, D3DVERTEXTEXTURESAMPLER3, texture) == D3DERR_NOTAVAILABLE &&
               !f.legacy.sampled[pixel_sampler_count + 3]);
         CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)]);
         f.adapter.vk.caps.nonSeamlessCubeMap = true;
      }
      auto *linear = reinterpret_cast<View *>(texture->view);
      CHECK(!texture->srgbReady && f.io.imageCreates == 1 && f.io.viewCreates == 1);
      CHECK(linear->format == texture->format && (format_info(R(texture->resource())->format)->flags & FMT_TYPELESS));
      const UINT type = dimension == 0 ? 0x90000000 : dimension == 1 ? 0x98000000 : 0xa0000000;
      UINT vs[]{0xfffe0300,
         0x0200001f, 0x80000000, 0x900f0000,
         0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
         0x0200001f, type, 0xa00f0803,
         0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
         0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff};
      UINT ps[]{0xffff0300,
         0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, type, 0xa00f080f,
         0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
         0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
      D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
      CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK && t.pfnCreatePixelShader(device, &p, ps) == S_OK);
      CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
      const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
      D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
      decl.NumVertexElements = 1;
      CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
      f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
      const auto vertices = f.io.expected;
      D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
      CHECK(t.pfnSetStreamSourceUm(device, &stream, vertices.data()) == S_OK);
      const FLOAT coordinates[]{0.25f, 0.5f, 0.75f, 0}, tint[]{0.5f, 0.25f, 0.75f, 1};
      D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
      D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
      CHECK(t.pfnSetVertexShaderConst(device, &vc, coordinates) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
      CHECK(t.pfnSetTexture(device, 15, texture) == S_OK && t.pfnSetTexture(device, 20, texture) == S_OK);
      D3DDDIARG_DRAWPRIMITIVE draw{};
      draw.PrimitiveType = D3DPT_TRIANGLELIST;
      draw.PrimitiveCount = 1;
      const auto render = [&]() { return t.pfnDrawPrimitive(device, &draw, nullptr); };
      const auto set = [&](D3DDDITEXTURESTAGESTATETYPE id, UINT value, UINT slot = 15) {
         const D3DDDIARG_TEXTURESTAGESTATE state{slot, id, value};
         return t.pfnSetTextureStageState(device, &state);
      };
      const auto bits = [](float value) { UINT result; std::memcpy(&result, &value, sizeof(result)); return result; };
      const auto sampler = [&](Stage stage, UINT slot) -> const D3D10_DDI_SAMPLER_DESC & {
         return f.io.samplerDescriptions.at(f.device.stage[stage].sampler[slot]);
      };
      CHECK(render() == S_OK && f.io.samplerCreates == 1);
      CHECK((UINT(sampler(STAGE_PS, 15).Filter) & sampler_non_seamless_cube_bit) &&
            (UINT(sampler(STAGE_VS, 3).Filter) & sampler_non_seamless_cube_bit));
      const UINT compiled = creates, maps = f.io.cbMapAttempts, uploads = f.io.textureUploads;
      auto *vsSampler = f.device.stage[STAGE_VS].sampler[3];
      const VkSampler vsHandle = vsSampler->sampler;
      const UINT psSlot = shader_texture_slot(15, dimension), vsSlot = shader_texture_slot(3, dimension);
      CHECK(f.device.stage[STAGE_PS].srv[psSlot] == linear && f.device.stage[STAGE_VS].srv[vsSlot] == linear);
      CHECK(set(D3DDDITSS_MAXANISOTROPY, 8) == S_OK && set(D3DDDITSS_BORDERCOLOR, 0x80402010) == S_OK);
      CHECK(render() == S_OK && f.io.samplerCreates == 1 && !f.io.samplerDestroys); // Stored but inactive.
      CHECK(set(D3DDDITSS_MAXMIPLEVEL, 3) == S_OK && render() == S_OK && f.io.samplerCreates == 1);
      CHECK(sampler(STAGE_PS, 15).MinLOD == 0 && sampler(STAGE_PS, 15).MaxLOD == 0);
      CHECK(set(D3DDDITSS_MAXMIPLEVEL, 1) == S_OK && render() == S_OK && f.io.samplerCreates == 1);
      CHECK(sampler(STAGE_PS, 15).MinLOD == 0 && sampler(STAGE_PS, 15).MaxLOD == 0);
      CHECK(set(D3DDDITSS_ADDRESSU, D3DTADDRESS_MIRROR) == S_OK && set(D3DDDITSS_ADDRESSV, D3DTADDRESS_BORDER) == S_OK);
      CHECK(set(D3DDDITSS_ADDRESSW, D3DTADDRESS_MIRRORONCE) == S_OK && set(D3DDDITSS_MINFILTER, D3DTEXF_ANISOTROPIC) == S_OK);
      CHECK(set(D3DDDITSS_MIPFILTER, D3DTEXF_POINT) == S_OK && set(D3DDDITSS_MIPMAPLODBIAS, bits(-2.5f)) == S_OK);
      CHECK(set(D3DDDITSS_MAXMIPLEVEL, 1) == S_OK && render() == S_OK);
      const auto &a = sampler(STAGE_PS, 15);
      const auto decoded = sampler_filter(UINT(a.Filter));
      CHECK(a.AddressU == D3D10_DDI_TEXTURE_ADDRESS_MIRROR && a.AddressV == D3D10_DDI_TEXTURE_ADDRESS_BORDER && a.AddressW == D3D10_DDI_TEXTURE_ADDRESS_MIRRORONCE);
      CHECK(decoded.anisotropic && decoded.minLinear && !decoded.magLinear && !decoded.mipLinear && !decoded.comparison);
      // MinGW's public D3D10 macro is an unsuffixed double literal; the DDI
      // field and the WDK constant are FLOAT. Compare after the API conversion.
      const bool expectedLod = a.MaxAnisotropy == 8 && a.MipLODBias == -2.5f && a.MinLOD == 1 && a.MaxLOD == FLOAT(D3D10_FLOAT32_MAX);
      if (!expectedLod)
         std::fprintf(stderr, "sampler kind=%u aniso=%u bias=%a min=%a max=%a expectedMax=%a\n",
            kind, a.MaxAnisotropy, double(a.MipLODBias), double(a.MinLOD), double(a.MaxLOD), double(FLOAT(D3D10_FLOAT32_MAX)));
      CHECK(expectedLod);
      CHECK(a.BorderColor[0] == 64.f / 255 && a.BorderColor[1] == 32.f / 255 && a.BorderColor[2] == 16.f / 255 && a.BorderColor[3] == 128.f / 255);
      CHECK(f.device.stage[STAGE_VS].sampler[3] == vsSampler && vsSampler->sampler == vsHandle);
      CHECK(UINT(sampler(STAGE_VS, 3).Filter) == sampler_non_seamless_cube_bit && sampler(STAGE_VS, 3).MaxAnisotropy == 1);
      CHECK(set(D3DDDITSS_MINFILTER, D3DTEXF_POINT) == S_OK && set(D3DDDITSS_MAGFILTER, D3DTEXF_ANISOTROPIC) == S_OK);
      CHECK(set(D3DDDITSS_MIPFILTER, D3DTEXF_LINEAR) == S_OK && render() == S_OK);
      const auto mag = sampler_filter(UINT(sampler(STAGE_PS, 15).Filter));
      CHECK(mag.anisotropic && !mag.minLinear && mag.magLinear && mag.mipLinear);
      for (UINT mode = D3DTADDRESS_WRAP; mode <= D3DTADDRESS_MIRRORONCE; ++mode) {
         CHECK(set(D3DDDITSS_ADDRESSU, mode) == S_OK && set(D3DDDITSS_ADDRESSV, mode) == S_OK && set(D3DDDITSS_ADDRESSW, mode) == S_OK);
         CHECK(render() == S_OK);
         const auto &d = sampler(STAGE_PS, 15);
         CHECK(UINT(d.AddressU) == mode && UINT(d.AddressV) == mode && UINT(d.AddressW) == mode);
         CHECK(d.BorderColor[0] == (mode == D3DTADDRESS_BORDER ? 64.f / 255 : 0));
      }
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(20.f)) == S_OK && render() == S_OK && sampler(STAGE_PS, 15).MipLODBias == 16);
      const UINT clamped = f.io.samplerCreates;
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(30.f)) == S_OK && render() == S_OK && f.io.samplerCreates == clamped);
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(-20.f)) == S_OK && render() == S_OK && sampler(STAGE_PS, 15).MipLODBias == -16);
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(-0.f)) == S_OK && render() == S_OK);
      const UINT zero = f.io.samplerCreates;
      CHECK(set(D3DDDITSS_MIPMAPLODBIAS, bits(0.f)) == S_OK && render() == S_OK && f.io.samplerCreates == zero);
      for (auto id : {D3DDDITSS_ADDRESSU, D3DDDITSS_ADDRESSV, D3DDDITSS_ADDRESSW})
         CHECK(set(id, 0) == E_INVALIDARG && set(id, 6) == E_INVALIDARG);
      CHECK(set(D3DDDITSS_MAXANISOTROPY, 0) == E_INVALIDARG && set(D3DDDITSS_MAXANISOTROPY, 17) == E_INVALIDARG);
      for (UINT value : {0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u}) CHECK(set(D3DDDITSS_MIPMAPLODBIAS, value) == E_INVALIDARG);
      CHECK(set(D3DDDITSS_MIPFILTER, D3DTEXF_ANISOTROPIC) == D3DERR_NOTAVAILABLE && set(D3DDDITSS_MAGFILTER, D3DTEXF_NONE) == D3DERR_NOTAVAILABLE);
      for (auto id : {D3DDDITSS_BUMPENVMAT00, D3DDDITSS_BUMPENVMAT01, D3DDDITSS_BUMPENVMAT10, D3DDDITSS_BUMPENVMAT11,
                      D3DDDITSS_BUMPENVLSCALE, D3DDDITSS_BUMPENVLOFFSET, D3DDDITSS_CONSTANT, D3DDDITSS_ELEMENTINDEX, D3DDDITSS_DMAPOFFSET})
         CHECK(set(id, 0x80402010) == D3DERR_NOTAVAILABLE);
      CHECK(render() == S_OK && f.io.samplerCreates == zero); // Invalid state did not mutate the effective descriptor.

      const UINT beforeFailure = f.io.draws;
      CHECK(set(D3DDDITSS_MAXMIPLEVEL, 0) == S_OK);
      f.io.failSamplerCreate = true;
      CHECK(render() == E_OUTOFMEMORY && f.io.draws == beforeFailure && !f.device.stage[STAGE_PS].sampler[15]);
      CHECK(render() == S_OK && sampler(STAGE_PS, 15).MinLOD == 0);
      const UINT ready = f.io.samplerCreates;
      f.io.failViewCreate = true;
      CHECK(set(D3DDDITSS_SRGBTEXTURE, 1) == S_OK && render() == E_OUTOFMEMORY);
      CHECK(!texture->srgbReady && f.io.viewCreates == 1 && f.io.samplerCreates == ready);
      CHECK(render() == S_OK && texture->srgbReady && f.io.viewCreates == 2);
      auto *srgb = reinterpret_cast<View *>(texture->srgbView);
      const DXGI_FORMAT expectedSrgb = kind < 3 ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
      CHECK(srgb->format == expectedSrgb && srgb->res == linear->res && f.io.imageViews.at(srgb) == UINT(R(texture->resource())->dim));
      CHECK(f.device.stage[STAGE_PS].srv[psSlot] == srgb && f.device.stage[STAGE_VS].srv[vsSlot] == linear);
      VkFormat format;
      VkImageAspectFlags aspect;
      VkComponentMapping swizzle;
      CHECK(view_vk_format(&f.device, R(texture->resource())->format, R(texture->resource())->bind, expectedSrgb, &format, &aspect, &swizzle));
      CHECK(format == VK_FORMAT_B8G8R8A8_SRGB && swizzle.a == (kind < 3 ? VK_COMPONENT_SWIZZLE_IDENTITY : VK_COMPONENT_SWIZZLE_ONE));
      CHECK(set(D3DDDITSS_SRGBTEXTURE, 7, D3DVERTEXTEXTURESAMPLER3) == S_OK && set(D3DDDITSS_SRGBTEXTURE, 0) == S_OK && render() == S_OK);
      CHECK(f.device.stage[STAGE_PS].srv[psSlot] == linear && f.device.stage[STAGE_VS].srv[vsSlot] == srgb);
      CHECK(set(D3DDDITSS_ADDRESSU, D3DTADDRESS_BORDER, D3DVERTEXTEXTURESAMPLER3) == S_OK && render() == S_OK);
      CHECK(sampler(STAGE_VS, 3).AddressU == D3D10_DDI_TEXTURE_ADDRESS_BORDER && sampler(STAGE_PS, 15).AddressU == D3D10_DDI_TEXTURE_ADDRESS_MIRRORONCE);
      const UINT warm = f.io.samplerCreates;
      CHECK(render() == S_OK && f.io.viewCreates == 2 && f.io.samplerCreates == warm && warm == ready + 1);
      CHECK(creates == compiled && f.io.cbMapAttempts == maps && f.io.textureUploads == uploads);
      CHECK(set(D3DDDITSS_SRGBTEXTURE, 1) == S_OK && t.pfnSetTexture(device, 15, nullptr) == S_OK && render() == S_OK);
      CHECK(!f.device.stage[STAGE_PS].srv[psSlot] && f.device.stage[STAGE_VS].srv[vsSlot] == srgb && f.io.viewCreates == 2);
      CHECK(t.pfnSetTexture(device, 15, texture) == S_OK && render() == S_OK && f.device.stage[STAGE_PS].srv[psSlot] == srgb);
      if (kind == 0) {
         // Distinct border colors fill the cache. Eviction must preserve the
         // other stage's live immutable sampler, and the current key on repeat.
         Sampler *held = f.device.stage[STAGE_VS].sampler[3];
         CHECK(set(D3DDDITSS_ADDRESSU, D3DTADDRESS_BORDER) == S_OK);
         for (UINT i = 0; i < 160; ++i) {
            CHECK(set(D3DDDITSS_BORDERCOLOR, 0xff000000u | i) == S_OK && render() == S_OK);
            CHECK(sampler(STAGE_PS, 15).BorderColor[2] == float(i) / 255);
            CHECK(f.io.samplerDescriptions.size() <= 128 && f.device.stage[STAGE_VS].sampler[3] == held);
         }
         const UINT count = f.io.samplerCreates;
         CHECK(f.io.samplerDestroys && render() == S_OK && f.io.samplerCreates == count);
      }
      CHECK(t.pfnDestroyResource(device, texture) == S_OK && f.io.imageViews.empty() && f.io.images.empty());
      CHECK(f.io.viewDestroys == 2 && f.io.imageDestroys == 1 && !f.legacy.sampled[15] && !f.legacy.sampled[19]);
      CHECK(!f.device.stage[STAGE_PS].srv[psSlot] && !f.device.stage[STAGE_VS].srv[vsSlot] && render() == S_OK);
      CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   }
}

void native_sampler_slots()
{
   NativeFixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   const UINT vs[]{0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0x90000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff};
   const UINT ps[]{0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x90000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
   const UINT multi[]{0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000,
      0x0200001f, 0x90000000, 0xa00f0800, 0x0200001f, 0x90000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800,
      0x03000042, 0x800f0001, 0x90e40000, 0xa0e4080f,
      0x03000002, 0x800f0800, 0x80e40000, 0x80e40001, 0xffff};
   D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
   D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)}, m{sizeof(multi)};
   CHECK(t.pfnCreateVertexShaderFunc(device, &v, vs) == S_OK);
   CHECK(t.pfnCreatePixelShader(device, &p, ps) == S_OK && t.pfnCreatePixelShader(device, &m, multi) == S_OK);
   CHECK(t.pfnSetVertexShaderFunc(device, v.ShaderHandle) == S_OK && t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK);
   const D3DDDIVERTEXELEMENT element{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0};
   D3DDDIARG_CREATEVERTEXSHADERDECL decl{};
   decl.NumVertexElements = 1;
   CHECK(t.pfnCreateVertexShaderDecl(device, &decl, &element) == S_OK && t.pfnSetVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
   f.io.expected = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
   const auto source = f.io.expected;
   D3DDDIARG_SETSTREAMSOURCEUM stream{0, 12};
   CHECK(t.pfnSetStreamSourceUm(device, &stream, source.data()) == S_OK);
   const FLOAT uv[]{0.25f, 0.75f, 0, 0}, tint[]{0.5f, 0.25f, 0.75f, 1};
   D3DDDIARG_SETVERTEXSHADERCONST vc{0, 1};
   D3DDDIARG_SETPIXELSHADERCONST pc{0, 1};
   CHECK(t.pfnSetVertexShaderConst(device, &vc, uv) == S_OK && t.pfnSetPixelShaderConst(device, &pc, tint) == S_OK);
   auto &first = native_texture(f);
   auto &second = native_texture(f);
   auto *firstView = reinterpret_cast<View *>(first.view);
   auto *secondView = reinterpret_cast<View *>(second.view);
   const auto ddiStage = [](UINT i) { return i < pixel_sampler_count ? i : ddi_vertex_sampler_first + i - pixel_sampler_count; };
   for (UINT i = 0; i < legacy_sampler_count; ++i) CHECK(t.pfnSetTexture(device, ddiStage(i), &first) == S_OK);
   for (UINT i = 0; i < vertex_sampler_count; ++i)
      CHECK(t.pfnSetTexture(device, D3DVERTEXTEXTURESAMPLER0 + i, &first) == S_OK && f.legacy.sampled[pixel_sampler_count + i] == &first);
   CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)] == 0xf);
   CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)] == 0xffff);
   CHECK(t.pfnSetTexture(device, 21, &first) == E_INVALIDARG && t.pfnSetTexture(device, UINT_MAX, nullptr) == E_INVALIDARG);
   CHECK(t.pfnSetTexture(device, 16, &first) == D3DERR_NOTAVAILABLE && t.pfnSetTexture(device, 16, nullptr) == S_OK);
   CHECK(t.pfnSetTexture(device, D3DDMAPSAMPLER, &first) == D3DERR_NOTAVAILABLE);
   CHECK(t.pfnSetTexture(device, D3DDMAPSAMPLER, nullptr) == S_OK);
   D3DDDIARG_TEXTURESTAGESTATE mag{ddi_vertex_sampler_first + 3, D3DDDITSS_MAGFILTER, D3DTEXF_LINEAR};
   D3DDDIARG_TEXTURESTAGESTATE address{D3DVERTEXTEXTURESAMPLER3, D3DDDITSS_ADDRESSU, D3DTADDRESS_CLAMP};
   CHECK(t.pfnSetTextureStageState(device, &mag) == S_OK && t.pfnSetTextureStageState(device, &address) == S_OK);
   first.needsTextureUpload = true;
   first.texture[0].pendingUpload = {0, 0, 2, 2};
   D3DDDIARG_DRAWPRIMITIVE draw{};
   draw.PrimitiveType = D3DPT_TRIANGLELIST;
   draw.PrimitiveCount = 1;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.textureUploads == 1 && f.io.samplerCreates == 2); // Shared image uploads once; unused bindings allocate nothing.
   CHECK(f.device.stage[STAGE_VS].srv[9] == firstView && f.device.stage[STAGE_PS].srv[45] == firstView);
   auto *vsSampler = f.device.stage[STAGE_VS].sampler[3];
   auto *psSampler = f.device.stage[STAGE_PS].sampler[15];
   CHECK(vsSampler && psSampler && !f.device.stage[STAGE_PS].sampler[3]);
   CHECK(UINT(f.io.samplerDescriptions.at(vsSampler).Filter) == (sampler_non_seamless_cube_bit | 4) && f.io.samplerDescriptions.at(vsSampler).AddressU == D3D10_DDI_TEXTURE_ADDRESS_CLAMP);
   CHECK(UINT(f.io.samplerDescriptions.at(psSampler).Filter) == sampler_non_seamless_cube_bit && f.io.samplerDescriptions.at(psSampler).AddressU == D3D10_DDI_TEXTURE_ADDRESS_WRAP);
   const auto word = [&](Stage stage, UINT index) {
      auto *buffer = f.device.stage[stage].cb[UINT(ShaderBuffer::Sampler)];
      CHECK(buffer && f.io.memory.count(buffer));
      const auto &bytes = f.io.memory.at(buffer);
      CHECK(index * 4 + 4 <= bytes.size());
      UINT value;
      std::memcpy(&value, bytes.data() + index * 4, 4);
      return value;
   };
   const auto allNullFlags = [&](UINT expected) {
      for (UINT stage = 0; stage < 2; ++stage)
         for (UINT i = 0; i < shader_sampler_count(ShaderStage(stage)); ++i)
            CHECK(word(stage == UINT(ShaderStage::Vertex) ? STAGE_VS : STAGE_PS, i * 7 + 3) == expected);
   };
   allNullFlags(0);
   CHECK(!f.legacy.samplerBindingDirty[0] && !f.legacy.samplerBindingDirty[1]);
   const UINT maps = f.io.cbMapAttempts, compiled = creates;
   for (UINT i = 0; i < legacy_sampler_count; ++i) CHECK(t.pfnSetTexture(device, ddiStage(i), &first) == S_OK);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.cbMapAttempts == maps && f.io.samplerCreates == 2 && f.io.textureUploads == 1 && creates == compiled);
   CHECK(t.pfnSetTexture(device, 15, &second) == S_OK);
   CHECK(!f.legacy.samplerBindingDirty[0] && !f.legacy.samplerBindingDirty[1]);
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.device.stage[STAGE_PS].srv[45] == secondView);
   CHECK(f.io.cbMapAttempts == maps && f.io.samplerCreates == 2 && creates == compiled);
   D3DDDIARG_TEXTURESTAGESTATE filter{15, D3DDDITSS_MINFILTER, D3DTEXF_LINEAR};
   const VkSampler vsHandle = vsSampler->sampler;
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.samplerCreates == 3 && !f.io.samplerDestroys && vsSampler->sampler == vsHandle);
   CHECK(f.device.stage[STAGE_PS].sampler[15] != psSampler); // The prior immutable description remains reusable.
   psSampler = f.device.stage[STAGE_PS].sampler[15];
   CHECK(UINT(f.io.samplerDescriptions.at(psSampler).Filter) == (sampler_non_seamless_cube_bit | 0x10) &&
         UINT(f.io.samplerDescriptions.at(vsSampler).Filter) == (sampler_non_seamless_cube_bit | 4));
   CHECK(f.io.cbMapAttempts == maps && creates == compiled);
   CHECK(t.pfnSetTextureStageState(device, &filter) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.io.samplerCreates == 3 && f.io.cbMapAttempts == maps);

   CHECK(t.pfnSetTexture(device, 15, nullptr) == S_OK);
   CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)] == 0x8000 && !f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)]);
   f.io.failConstantMap = true;
   const UINT before = f.io.draws;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == E_OUTOFMEMORY && f.io.draws == before);
   CHECK(!f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)]); // Captured CPU values; GPU dirty retry must survive.
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == maps + 2);
   CHECK(word(STAGE_PS, 15 * 7 + 3) == 1 && word(STAGE_VS, 3 * 7 + 3) == 0);
   CHECK(!f.device.stage[STAGE_PS].srv[45] && f.device.stage[STAGE_VS].srv[9] == firstView && creates == compiled);
   CHECK(t.pfnSetTexture(device, 15, &first) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   allNullFlags(0);
   CHECK(t.pfnSetPixelShader(device, m.ShaderHandle) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   CHECK(f.device.stage[STAGE_PS].srv[0] == firstView && f.device.stage[STAGE_PS].srv[45] == firstView && f.io.samplerCreates == 3);
   const UINT multiMaps = f.io.cbMapAttempts, multiCompiled = creates;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == multiMaps && creates == multiCompiled);
   CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK && t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK);
   auto *color = f.device.stage[STAGE_PS].cb[UINT(ShaderBuffer::Float)];
   CHECK(color && !std::memcmp(f.io.memory.at(color).data(), tint, sizeof(tint)));
   CHECK(t.pfnDestroyResource(device, &second) == S_OK);
   HANDLE stale = &first;
   CHECK(t.pfnDestroyResource(device, &first) == S_OK && !f.legacy.surfaces);
   for (auto *bound : f.legacy.sampled) CHECK(!bound);
   CHECK(!f.device.stage[STAGE_PS].srv[0] && !f.device.stage[STAGE_PS].srv[45] && !f.device.stage[STAGE_VS].srv[9]);
   CHECK(f.legacy.samplerBindingDirty[UINT(ShaderStage::Vertex)] == 0xf && f.legacy.samplerBindingDirty[UINT(ShaderStage::Pixel)] == 0xffff);
   CHECK(t.pfnSetTexture(device, 15, stale) == D3DERR_INVALIDCALL && t.pfnDestroyResource(device, stale) == E_INVALIDARG);
   const UINT beforeNull = f.io.cbMapAttempts;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == beforeNull + 2);
   allNullFlags(1);
   const UINT warmed = f.io.cbMapAttempts;
   CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == S_OK && f.io.cbMapAttempts == warmed);
   CHECK(f.io.samplerCreates == 3 && f.io.textureUploads == 1 && creates == multiCompiled);
   CHECK(t.pfnDeleteVertexShaderDecl(device, decl.ShaderHandle) == S_OK);
}
#include "legacy9_index_window.inc"
#include "legacy9_call_queue.inc"
}

// Each allocation which a shader of Direct3D 9 takes when it is created fails
// once, those of the translator as well. That is an error of the call and no
// exception. Nothing is left of the shader, and there is one the next time.
void shader_memory_failures()
{
   Fixture f;
   auto &t = f.table;
   HANDLE device = &f.legacy;
   f.device.hRTCoreLayer = {&f.legacy};
   f.device.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER layer, HRESULT hr) APIENTRY { static_cast<LegacyDevice *>(layer.handle)->error = hr; };
   // Position and a constant go through; a sampled texture times a constant.
   const UINT vs[]{0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0xa0e40000, 0xffff};
   const UINT ps[]{0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x90000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff};
   unsigned failures[2] = {};
   for (const unsigned round : {0u, 1u}) for (const bool pixel : {false, true}) for (int count = 0;; ++count) {
      D3DDDIARG_CREATEVERTEXSHADERFUNC v{sizeof(vs)};
      D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
      const auto live = [&] { return program_own_allocations() - long(f.device.freeDeferred.size()); };
      const long before = live();
      HRESULT hr = S_OK;
      bool escaped = false;
      program_fail_new_after(count);
      try {
         hr = pixel ? t.pfnCreatePixelShader(device, &p, ps) : t.pfnCreateVertexShaderFunc(device, &v, vs);
      } catch (const std::bad_alloc &) {
         escaped = true;
      }
      const int left = program_fail_new_after(-1);
      CHECK(!escaped && SUCCEEDED(f.device.lost));
      if (hr == S_OK) {
         CHECK((pixel ? t.pfnDeletePixelShader(device, p.ShaderHandle) : t.pfnDeleteVertexShaderFunc(device, v.ShaderHandle)) == S_OK);
         retire(&f.device, true);
         if (left > 0) break;
         continue;
      }
      CHECK(hr == E_OUTOFMEMORY && !left && !v.ShaderHandle && !p.ShaderHandle);
      retire(&f.device, true); // If it was there already its code waits for the GPU, as ever.
      if (round) CHECK(live() == before); // The tables of a device, which stay, are there now.
      ++failures[pixel];
   }
   CHECK(failures[0] > 100 && failures[1] > 100);
   std::printf("%u times an allocation of a vertex shader fails and %u times one of a pixel shader: an error, no exception, nothing left\n",
               failures[0], failures[1]);
}

void legacy9_shader_ddi_contracts()
{
   creates = destroys = attempts = 0;
   completed = 0;
   backendResult = VK_SUCCESS;
   {
      Fixture f;
      auto &t = f.table;
      HANDLE device = &f.legacy;
      UINT vs[]{0xfffe0200, 0x0200001f, 0x80000000, 0x900f0000,
                0x02000001, 0xc00f0000, 0x90e40000, 0xffff};
      const UINT ps[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
      D3DDDIARG_CREATEVERTEXSHADERFUNC a{sizeof(vs), (HANDLE)(uintptr_t)0x111};
      D3DDDIARG_CREATEVERTEXSHADERFUNC b{sizeof(vs)};
      D3DDDIARG_CREATEPIXELSHADER p{sizeof(ps)};
      CHECK(t.pfnCreateVertexShaderFunc && t.pfnCreatePixelShader && t.pfnDeleteVertexShaderFunc && t.pfnDeletePixelShader);
      CHECK(t.pfnSetVertexShaderFunc(device, nullptr) == S_OK && !has_programmable_shaders(&f.legacy));
      CHECK(t.pfnCreateVertexShaderFunc(device, &a, vs) == S_OK && a.ShaderHandle != (HANDLE)(uintptr_t)0x111);
      CHECK(t.pfnCreateVertexShaderFunc(device, &b, vs) == S_OK && b.ShaderHandle != a.ShaderHandle);
      CHECK(creates == 1 && attempts == 1); // Common program reuse; no duplicate Vk shader (disk cache is disabled).
      vs[0] = 0; // Existing objects cannot observe later runtime-buffer mutation.
      D3DDDIARG_CREATEVERTEXSHADERFUNC invalid{sizeof(vs), (HANDLE)(uintptr_t)0x222};
      CHECK(t.pfnCreateVertexShaderFunc(device, &invalid, vs) == E_INVALIDARG && invalid.ShaderHandle == (HANDLE)(uintptr_t)0x222);
      CHECK(creates == 1 && attempts == 1);
      CHECK(t.pfnCreatePixelShader(device, &p, ps) == S_OK && creates == 2);
      CHECK(t.pfnSetVertexShaderFunc(device, a.ShaderHandle) == S_OK);
      CHECK(t.pfnSetPixelShader(device, p.ShaderHandle) == S_OK && has_programmable_shaders(&f.legacy));
      f.device.dirty = DIRTY_VERTEX_BUFFERS;
      CHECK(t.pfnSetVertexShaderFunc(device, a.ShaderHandle) == S_OK && f.device.dirty == DIRTY_VERTEX_BUFFERS);
      CHECK(t.pfnSetPixelShader(device, a.ShaderHandle) == E_INVALIDARG);
      CHECK(t.pfnSetVertexShaderFunc(device, (HANDLE)(uintptr_t)0xdead) == E_INVALIDARG);
      CHECK(t.pfnDeletePixelShader(device, a.ShaderHandle) == E_INVALIDARG);
      LegacyDevice other;
      other.slot.state = &f.device;
      CHECK(t.pfnSetVertexShaderFunc(&other, a.ShaderHandle) == E_INVALIDARG);
      D3DDDIARG_DRAWPRIMITIVE draw{};
      draw.PrimitiveType = D3DPT_TRIANGLELIST;
      draw.PrimitiveCount = 1;
      CHECK(t.pfnDrawPrimitive(device, &draw, nullptr) == D3DERR_INVALIDCALL);
      CHECK(!f.device.stage[STAGE_VS].shader && !f.device.stage[STAGE_PS].shader);
      // Missing target/stream/declaration must not invoke a fixed-function substitute.
      const UINT different[]{0xffff0200, 0x02000001, 0x800f0800, 0xa0e40001, 0xffff};
      D3DDDIARG_CREATEPIXELSHADER retry{sizeof(different), (HANDLE)(uintptr_t)0x333};
      backendResult = VK_ERROR_OUT_OF_HOST_MEMORY;
      CHECK(t.pfnCreatePixelShader(device, &retry, different) == E_OUTOFMEMORY && retry.ShaderHandle == (HANDLE)(uintptr_t)0x333);
      CHECK(creates == 2 && has_programmable_shaders(&f.legacy));
      backendResult = VK_SUCCESS;
      CHECK(t.pfnCreatePixelShader(device, &retry, different) == S_OK && creates == 3);
      f.device.submitted = 7;
      CHECK(t.pfnDeleteVertexShaderFunc(device, a.ShaderHandle) == S_OK && destroys == 0);
      CHECK(t.pfnDeleteVertexShaderFunc(device, a.ShaderHandle) == E_INVALIDARG);
      CHECK(t.pfnSetVertexShaderFunc(device, b.ShaderHandle) == S_OK);
      CHECK(t.pfnDeletePixelShader(device, retry.ShaderHandle) == S_OK);
      CHECK(t.pfnDeletePixelShader(device, p.ShaderHandle) == S_OK);
      f.device.lost = D3DDDIERR_DEVICEREMOVED;
      CHECK(t.pfnSetVertexShaderFunc(device, nullptr) == D3DDDIERR_DEVICEREMOVED);
      CHECK(t.pfnDeleteVertexShaderFunc(device, b.ShaderHandle) == S_OK); // cleanup remains legal after loss
      CHECK(!has_programmable_shaders(&f.legacy));
      f.device.lost = S_OK; // CPU fixture only; not device recovery.
      completed = 6;
      retire(&f.device);
      CHECK(destroys == 0);
      completed = 7;
      retire(&f.device);
      CHECK(destroys == creates);
   }
   CHECK(destroys == creates);
   shader_memory_failures();
   CHECK(destroys == creates);
   native_draw_controls();
   native_index_pool();
   native_buffer_pool();
   native_constant_ranges();
   render_state_groups();
   for (const bool atOnce : {false, true}) {
      texturesAtOnce = atOnce;
      native_state_reuse();
      for (UINT seed = 0; seed < 8; ++seed) native_shader_switches(seed);
      native_dynamic_textures();
      native_fixed_stages();
      native_render_target_textures();
      native_shared_textures();
   }
   texturesAtOnce = false;
   native_resident_buffers();
   native_buffer_reuse();
   native_locked_draws();
   native_nested_locks();
   queued_device_contracts();
   for (uint32_t seed = 1; seed <= 4; ++seed) native_buffer_streams(seed);
   shader_storage_rebind();
   native_index_windows(true);
   native_index_residency();
   CHECK(destroys == creates);
   native_texture_controls();
   native_cube_controls();
   native_volume_controls();
   CHECK(destroys == creates);
   native_sampler_slots();
   CHECK(destroys == creates);
   native_sampler_states();
   common_sampler_cube_mode();
   native_missing_vertex_inputs();
   native_diffuse_input();
   for (uint32_t seed = 1; seed <= 4; ++seed) native_memory_draws(seed);
   native_memory_limits();
   native_memory_rings();
   native_memory_failures();
   native_failed_draws();
   native_vertex_formats();
   native_multiple_streams();
   native_small_topology(D3DPT_TRIANGLEFAN);
   native_small_topology(D3DPT_LINELIST);
   native_small_topology(D3DPT_LINESTRIP);
   native_inclusive_lines();
   native_linked_pixels();
   native_scene_capture();
   native_w_info();
   native_validate_device();
   native_fragment_states();
   native_bump_environment();
   native_points();
   native_all_streams();
   native_instancing();
   native_depth_states();
   native_multisample_format_caps();
   native_mrt_outputs();
   native_color_formats();
   native_system_surface_notifications();
   native_loss_codes();
   native_compressed_updates();
   CHECK(destroys == creates);
   std::printf("legacy9 shader DDI: %u CPU checks passed (counting backend, no pixels)\n", checks.load());
}
