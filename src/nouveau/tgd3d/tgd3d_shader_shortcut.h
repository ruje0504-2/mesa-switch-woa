/* SPDX-License-Identifier: MIT */
#pragma once

#include "tgd3d.h"
#include "util/disk_cache.h"

namespace tgd3d {

inline HRESULT shader_compile_status(VkResult result)
{
   return result == VK_SUCCESS ? S_OK :
      result == VK_ERROR_DEVICE_LOST ? D3DDDIERR_DEVICEREMOVED :
      result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY ?
         E_OUTOFMEMORY : E_FAIL;
}

/* v2 wire header. The tail contains one kind per used SRV, followed by
 * (type, slot, kind) triples in the original descriptor-layout order.
 * `samples` has the bits of Shader::sampleKey, shifted down by 32.
 * Last comes what a Direct3D 9 shader takes and gives, reflection_bytes(). */
struct GraphicsShaderRecord {
   uint64_t uavMask, uavBufferMask, tessIoMask;
   cache_key binaryKey;
   uint32_t cbMask, samplerMask, inputRegisters, outputRegisters;
   uint32_t srvMask[4], srvBufferMask[4];
   uint16_t bindingCount, groupSize;
   uint8_t inputControlPoints, tessDomain, stage, samples;
};
static_assert(sizeof(GraphicsShaderRecord) == 112);

struct GraphicsShaderShortcut {
   Shader *source = nullptr;
   cache_key key;
   GraphicsShaderRecord record;
   uint8_t srvKind[D3D_SRV_SLOTS];
   std::vector<ShaderBinding> bindings;
   std::shared_ptr<const legacy9::ShaderInterface> legacy;
};

struct ShaderProgramRequest {
   Shader *source;
   uint64_t variant;
   const StreamOutput *capture;
   ShaderProgram **program;
   /* The shader is not needed yet. Success without a handle then means that the
    * program gets its code later, see finish_shader_program(). */
   bool background = false;
};

VkResult create_compute_shader_layout(Device *dev, const std::vector<ShaderBinding> &bindings,
                                      VkDescriptorSetLayout &set, VkPipelineLayout &pipeline);
bool lookup_graphics_shader(Shader *shader, uint64_t variant, const StreamOutput *capture,
                            const std::vector<uint8_t> &container, GraphicsShaderShortcut &shortcut);
VkResult import_graphics_shader(GraphicsShaderShortcut &shortcut, const VkShaderCreateInfoEXT &info,
                                VkShaderEXT *handle, ShaderProgramRequest *program = nullptr);

}
