/* SPDX-License-Identifier: MIT
 * Runs the native front-end and shared IR/SPIR-V compiler, never a GPU/runtime.
 */
#include "tgd3d_legacy9_shader.h"
#include "tgd3d_legacy9_constants.h"
#include "tgd3d_legacy9_buffer.h"
#include "tgd3d_legacy9_fixed.h"
#include "tgd3d_legacy9_texture.h"
#include "tgd3d_legacy9_multisample.h"
#include "tgd3d_legacy9_sampler.h"
#include "ir/ir_legalize.h"
#include "ir/ir_disasm.h"
#include "ir/passes/ir_pass_lower_io.h"
#include "spirv/spirv_builder.h"
#include "spirv/spirv_mapping.h"
#include "util/util_log.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <tuple>
#include <type_traits>
#include <utility>

namespace {
using namespace tgd3d::legacy9;
using namespace dxbc_spv;
size_t checks;
void require(bool value, const char *message) {
   ++checks;
   if (!value) { std::fprintf(stderr, "legacy9 shader: %s\n", message); std::abort(); }
}

struct QuietLog : util::Logger {
   util::LogLevel getMinimumSeverity() override { return util::LogLevel::eError; }
   void message(util::LogLevel, const char *) override { }
};

struct Mapping : spirv::ResourceMapping {
   std::set<uint32_t> cb, samplers, textures;
   spirv::DescriptorBinding mapDescriptor(ir::ScalarType type, uint32_t space, uint32_t slot) override {
      require(space == 0, "resource namespaces remapped");
      switch (type) {
      case ir::ScalarType::eCbv:
         require(slot < shader_buffer_count, "constant buffer slot"); cb.insert(slot); return {0, slot};
      case ir::ScalarType::eSampler:
         require(slot < 16, "sampler slot"); samplers.insert(slot); return {1, slot};
      case ir::ScalarType::eSrv:
         require(slot < 48, "texture slot"); textures.insert(slot); return {2, slot};
      default: require(false, "unexpected descriptor type"); return {};
      }
   }
   uint32_t mapPushData(ir::ShaderStageMask) override { require(false, "no private push-data dependency"); return 0; }
};

struct Fixture { const char *name; ShaderStage stage; std::vector<uint32_t> code; };

// Dynamic constants keep the control flow alive through legalization. The
// constant variant is used separately to check the actual selected branches.
Fixture predicate_flow(const char *name, ShaderStage stage, uint32_t opcode,
                       uint32_t component, bool negate, bool constants = false, uint32_t major = 3) {
   const bool vs = stage == ShaderStage::Vertex;
   Fixture f{name, stage, {(vs ? 0xfffe0000u : 0xffff0000u) | (major << 8)}};
   auto emit = [&](std::initializer_list<uint32_t> words) { f.code.insert(f.code.end(), words); };
   if (vs && major == 3) emit({0x0200001f, 0x80000000, 0xe00f0000}); // dcl_position o0
   if (constants) {
      emit({0x05000051, 0xa00f0000, 0x3f800000, 0, 0x3f800000, 0}); // c0=(1,0,1,0)
      emit({0x05000051, 0xa00f0001, 0x3f000000, 0x3f000000, 0x3f000000, 0x3f000000});
      emit({0x05000051, 0xa00f0002, 0x40000000, 0x40000000, 0x40000000, 0x40000000}); // 2
      emit({0x05000051, 0xa00f0003, 0x40400000, 0x40400000, 0x40400000, 0x40400000}); // 3
   }
   emit({0x05000030, 0xf00f0000, 3, 0, 1, 0}); // defi i0,3,0,1,0
   emit({0x0301005e, 0xb00f1000, 0xa0e40000, 0xa0e40001}); // setp_gt p0,c0,c1
   emit({0x02000001, 0x800f0000, 0xa0e40002}); // mov r0,c2
   const uint32_t predicate = 0xb0001000 | (component * 0x55 << 16) | (negate ? 0x0d000000 : 0);
   if (opcode == 1) {
      emit({0x13000001, 0x800f0000, predicate, 0xa0e40003}); // (p0.component) mov r0,c3
   } else if (opcode == 0x28) {
      emit({0x01000028, predicate, 0x02000001, 0x800f0000, 0xa0e40003, 0x2b});
   } else if (opcode == 0x1a) {
      emit({0x0200001a, 0xa0e41000, predicate}); // callnz l0,p0.component
   } else {
      emit({0x01000026, 0xf0e40000}); // rep i0
      emit({0x01000026, 0xf0e40000}); // nested rep: break must target the inner loop
      emit({0x01000060, predicate, 0x02000001, 0x800f0000, 0xa0e40003, 0x27, 0x27});
   }
   emit({0x02000001, vs ? (major == 3 ? 0xe00f0000u : 0xc00f0000u) : 0x800f0800u, 0x80e40000});
   if (opcode == 0x1a) {
      emit({0x1c, 0x0100001e, 0xa0001000, 0x02000001, 0x800f0000, 0xa0e40003, 0x1c});
   }
   emit({0xffff});
   return f;
}

const std::vector<Fixture> fixtures = {
   {"vs_1_1", ShaderStage::Vertex, {0xfffe0101, 1, 0xc00f0000, 0x90e40000, 0xffff}},
   {"vs_1_1_declared", ShaderStage::Vertex, {0xfffe0101,
      0x1f, 0x80000000, 0x900f0000, 1, 0xc00f0000, 0x90e40000, 0xffff}},
   {"ps_1_1", ShaderStage::Pixel, {0xffff0101, 1, 0x800f0000, 0xa0e40000, 0xffff}},
   {"ps_1_4_texture", ShaderStage::Pixel, {0xffff0104, 0x42, 0x800f0000, 0xb0e40000, 0xffff}},
   {"ps_1_1_dynamic3", ShaderStage::Pixel, {0xffff0101, 0x42, 0xb00f0003, 1, 0x800f0000, 0xb0e40003, 0xffff}},
   {"ps_1_2_dynamic3", ShaderStage::Pixel, {0xffff0102, 0x42, 0xb00f0003, 1, 0x800f0000, 0xb0e40003, 0xffff}},
   {"ps_1_3_dynamic3", ShaderStage::Pixel, {0xffff0103, 0x42, 0xb00f0003, 1, 0x800f0000, 0xb0e40003, 0xffff}},
   {"ps_1_4_dynamic5", ShaderStage::Pixel, {0xffff0104, 0x42, 0x800f0005, 0xb0e40005, 1, 0x800f0000, 0x80e40005, 0xffff}},
   {"ps_1_4_dynamic_multi", ShaderStage::Pixel, {0xffff0104,
      0x42, 0x800f0000, 0xb0e40000, 0x42, 0x800f0005, 0xb0e40005,
      2, 0x800f0000, 0x80e40000, 0x80e40005, 0xffff}},
   {"vs_2_0", ShaderStage::Vertex, {0xfffe0200,
      0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000, 0xffff}},
   {"vs_2_0_texcoord", ShaderStage::Vertex, {0xfffe0200,
      0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000,
      0x02000001, 0xe00f0000, 0xa0e40000, 0xffff}},
   {"ps_2_0", ShaderStage::Pixel, {0xffff0200, 0x02000001, 0x800f0800, 0xa0e40000, 0xffff}},
   {"ps_2_0_mrt", ShaderStage::Pixel, {0xffff0200,
      0x02000001,0x800f0800,0xa0e40000,0x02000001,0x800f0801,0xa0e40001,
      0x02000001,0x800f0802,0xa0e40002,0x02000001,0x800f0803,0xa0e40003,0xffff}},
   {"ps_3_0_resource_2d", ShaderStage::Pixel, {0xffff0300,
      0x0200001f,0x80000005,0x900f0000,0x0200001f,0x90000000,0xa00f0800,
      0x0300005f,0x800f0000,0x90e40000,0xa0e40800,
      0x04000004,0x800f0800,0x80e40000,0xa0e40000,0xa0e40001,0xffff}},
   {"ps_3_0_resource_cube", ShaderStage::Pixel, {0xffff0300,
      0x0200001f,0x80000005,0x900f0000,0x0200001f,0x98000000,0xa00f0800,
      0x0300005f,0x800f0000,0x90e40000,0xa0e40800,
      0x04000004,0x800f0800,0x80e40000,0xa0e40000,0xa0e40001,0xffff}},
   {"ps_3_0_resource_volume", ShaderStage::Pixel, {0xffff0300,
      0x0200001f,0x80000005,0x900f0000,0x0200001f,0xa0000000,0xa00f0800,
      0x0300005f,0x800f0000,0x90e40000,0xa0e40800,
      0x04000004,0x800f0800,0x80e40000,0xa0e40000,0xa0e40001,0xffff}},
   {"ps_3_0_rt1", ShaderStage::Pixel, {0xffff0300,0x02000001,0x800f0801,0xa0e40000,0xffff}},
   {"ps_3_0_rt2", ShaderStage::Pixel, {0xffff0300,0x02000001,0x800f0802,0xa0e40000,0xffff}},
   {"ps_3_0_rt3", ShaderStage::Pixel, {0xffff0300,0x02000001,0x800f0803,0xa0e40000,0xffff}},
   {"ps_2_0_texture_modulate", ShaderStage::Pixel, {0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0x90000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}},
   {"ps_2_0_texture", ShaderStage::Pixel, {0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0x90000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x02000001, 0x800f0800, 0x80e40000, 0xffff}},
   {"vs_3_0_sampler3", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0x90000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff}},
   {"ps_3_0_sampler15", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x90000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}},
   {"vs_3_0_cube_sampler3", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0x98000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff}},
   {"ps_3_0_cube_sampler15", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x98000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}},
   {"vs_3_0_volume_sampler3", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001,
      0x0200001f, 0xa0000000, 0xa00f0803,
      0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40803,
      0x02000001, 0xe00f0000, 0x90e40000, 0x02000001, 0xe00f0001, 0x80e40000, 0xffff}},
   {"ps_3_0_volume_sampler15", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0xa0000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e4080f,
      0x03000005, 0x800f0800, 0x80e40000, 0xa0e40000, 0xffff}},
   {"ps_3_0_multi_sampler", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000005, 0x900f0000,
      0x0200001f, 0x90000000, 0xa00f0800, 0x0200001f, 0x90000000, 0xa00f080f,
      0x03000042, 0x800f0000, 0x90e40000, 0xa0e40800,
      0x03000042, 0x800f0001, 0x90e40000, 0xa0e4080f,
      0x03000002, 0x800f0800, 0x80e40000, 0x80e40001, 0xffff}},
   {"vs_3_0", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x8000000a, 0x900f0001,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x8000000a, 0xe00f0001,
      0x02000001, 0xe00f0000, 0x90e40000,
      0x03000005, 0xe00f0001, 0x90e40001, 0xa0e40000, 0xffff}},
   {"ps_3_0", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x8000000a, 0x900f0000,
      0x02000001, 0x800f0800, 0x90e40000, 0xffff}},
   {"vs_3_0_custom", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
      0x0200001f, 0x80000006, 0xe00f0002, 0x0200001f, 0x80000007, 0xe00f0001,
      0x02000001, 0xe00f0000, 0x90e40000,
      0x02000001, 0xe00f0002, 0xa0e40000, 0x02000001, 0xe00f0001, 0xa0e40001, 0xffff}},
   {"vs_3_0_custom_reordered", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
      0x0200001f, 0x80000007, 0xe00f0001, 0x0200001f, 0x80000006, 0xe00f0002,
      0x02000001, 0xe00f0000, 0x90e40000,
      0x02000001, 0xe00f0002, 0xa0e40000, 0x02000001, 0xe00f0001, 0xa0e40001, 0xffff}},
   {"ps_3_0_custom", ShaderStage::Pixel, {0xffff0300,
      0x0200001f, 0x80000007, 0x900f0000, 0x0200001f, 0x80000006, 0x900f0001,
      0x03000003, 0x800f0800, 0x90e40000, 0x90e40001, 0xffff}},
   {"vs_3_0_input_order", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x8000000a, 0x900f0005, 0x0200001f, 0x80000000, 0x900f0003,
      0x0200001f, 0x80000000, 0xe00f0000, 0x0200001f, 0x8000000a, 0xe00f0001,
      0x02000001, 0xe00f0000, 0x90e40003, 0x02000001, 0xe00f0001, 0x90e40005, 0xffff}},
   {"vs_3_0_relative", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
      0x0200002e, 0xb0010000, 0x90000000,
      0x03000001, 0xe00f0000, 0xa0e42000, 0xb0000000, 0xffff}},
   {"ps_3_0_flow", ShaderStage::Pixel, {0xffff0300,
      0x02000001, 0x800f0000, 0xa0e40000,
      0x01000026, 0xf0e40000, // rep i0
      0x03000002, 0x800f0000, 0x80e40000, 0xa0e40001, 0x27,
      0x01000028, 0xe0e40800, // if b0
      0x03000005, 0x800f0000, 0x80e40000, 0xa0e40002, 0x2a,
      0x03000002, 0x800f0000, 0x80e40000, 0xa0e40003, 0x2b,
      0x02000001, 0x800f0800, 0x80e40000, 0xffff}},
   {"vs_2_0_loop", ShaderStage::Vertex, {0xfffe0200,
      0x0200001f, 0x80000000, 0x900f0000,
      0x02000001, 0xc00f0000, 0x90e40000,
      0x0200001b, 0xf0000800, 0xf0e40000,
      0x03000002, 0xc00f0000, 0x90e40000, 0xa0e40000, 0x1d, 0xffff}},
   {"vs_2_x_temp31", ShaderStage::Vertex, {0xfffe0200,
      0x02000001, 0x800f001f, 0xa0e40000,
      0x02000001, 0xc00f0000, 0x80e4001f, 0xffff}},
   {"vs_2_1_ff2vs", ShaderStage::Vertex, {0xfffe0201,
      0x02000001, 0xc00f0000, 0xa0e400ff, 0xffff}},
   {"vs_2_1_sincos", ShaderStage::Vertex, {0xfffe0201,
      0x04000025, 0x80030000, 0xa0000000, 0xa0e40001, 0xa0e40002, // sincos r0.xy, c0.x, c1, c2
      0x02000001, 0xc00f0000, 0x80000000, 0xffff}},
   {"vs_2_0_ff2vs_lighting_loop", ShaderStage::Vertex, {0xfffe0200,
      0x02000001, 0x800f0000, 0xa0e40000,
      0x0200001b, 0xf0e40800, 0xf0e40000, // loop aL, i0
      0x04000002, 0x800f0000, 0x80e40000, 0xa0e42001, 0xf0e40800, // add r0, r0, c[aL + 1]
      0x1d, 0x02000001, 0xc00f0000, 0x80e40000, 0xffff}},
   {"vs_2_0_subroutine", ShaderStage::Vertex, {0xfffe0200,
      0x0200001f, 0x80000000, 0x900f0000,
      0x01000019, 0xa0e41000, 0x1c, 0x0100001e, 0xa0001000,
      0x02000001, 0xc00f0000, 0x90e40000, 0x1c, 0xffff}},
   {"vs_3_0_predicated", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000, 0xe00f0000,
      0x0301005e, 0xb00f1000, 0x90000000, 0xa0000000,
      0x02000001, 0xe00f0000, 0x90e40000,
      0x13000001, 0xe00f0000, 0xb0001000, 0xa0e40001, 0xffff}},
   {"vs_2_0_legacy_zero", ShaderStage::Vertex, {0xfffe0200,
      0x05000051, 0xa00f0000, 0, 0x80000000, 0x40400000, 0xbf800000,
      0x05000051, 0xa00f0001, 0x7f800000, 0x7fc00000, 0x40800000, 0x40000000,
      0x03000005, 0xc00f0000, 0xa0e40000, 0xa0e40001, 0xffff}},
   {"ps_2_0_cube", ShaderStage::Pixel, {0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0x98000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x02000001, 0x800f0800, 0x80e40000, 0xffff}},
   {"ps_2_0_volume", ShaderStage::Pixel, {0xffff0200,
      0x0200001f, 0x80000000, 0xb00f0000, 0x0200001f, 0xa0000000, 0xa00f0800,
      0x03000042, 0x800f0000, 0xb0e40000, 0xa0e40800,
      0x02000001, 0x800f0800, 0x80e40000, 0xffff}},
   predicate_flow("vs_3_0_if_pred", ShaderStage::Vertex, 0x28, 1, true),
   predicate_flow("ps_3_0_if_pred", ShaderStage::Pixel, 0x28, 2, false),
   predicate_flow("vs_3_0_callnz_pred", ShaderStage::Vertex, 0x1a, 3, true),
   predicate_flow("ps_3_0_callnz_pred", ShaderStage::Pixel, 0x1a, 0, false),
   predicate_flow("vs_3_0_breakp", ShaderStage::Vertex, 0x60, 2, true),
   predicate_flow("ps_3_0_breakp", ShaderStage::Pixel, 0x60, 1, false),
};

const Fixture &fixture(const char *name) {
   for (const auto &f : fixtures) if (!std::strcmp(f.name, name)) return f;
   require(false, "named bytecode fixture exists");
   return fixtures.front();
}

using ScalarArgs = std::vector<std::pair<ir::SsaDef, uint32_t>>;

uint32_t evaluate_scalar(const ir::Builder &module, ir::SsaDef def, const ScalarArgs &args = {}, uint32_t depth = 0,
                         uint32_t component = UINT32_MAX) {
   // Deliberately small independent evaluator for this numerical fixture. It
   // evaluates emitted operations, not an assumed host version of legacy MUL.
   require(depth < 64, "bounded scalar expression");
   for (const auto &[value, bits] : args)
      if (value == def) return bits;
   const auto &op = module.getOp(def);
   require(op.getType().isScalarType() || component != UINT32_MAX, "scalar or selected composite numerical expression");
   auto eval = [&](uint32_t operand) {
      return evaluate_scalar(module, ir::SsaDef(op.getOperand(operand)), args, depth + 1);
   };
   auto as_float = [](uint32_t bits) { float value; std::memcpy(&value, &bits, 4); return value; };
   switch (op.getOpCode()) {
   case ir::OpCode::eConstant: return uint32_t(op.getOperand(component == UINT32_MAX ? 0 : component));
   case ir::OpCode::eCompositeConstruct:
      require(component < op.getOperandCount(), "composite selection is in range");
      return eval(component);
   case ir::OpCode::eCompositeExtract:
      return evaluate_scalar(module, ir::SsaDef(op.getOperand(0)), args, depth + 1, eval(1));
   case ir::OpCode::eParamLoad:
      for (const auto &[param, value] : args)
         if (param == ir::SsaDef(op.getOperand(1))) return value;
      break;
   case ir::OpCode::eFEq: return as_float(eval(0)) == as_float(eval(1));
   case ir::OpCode::eIEq: return eval(0) == eval(1);
   case ir::OpCode::eISub: return eval(0) - eval(1);
   case ir::OpCode::eSelect: return eval(0) ? eval(1) : eval(2);
   case ir::OpCode::eFMul: {
      const float value = as_float(eval(0)) * as_float(eval(1));
      uint32_t bits;
      std::memcpy(&bits, &value, 4);
      return bits;
   }
   case ir::OpCode::eFunctionCall: {
      const auto &function = module.getOpForOperand(op, 0);
      require(function.getOpCode() == ir::OpCode::eFunction && function.getOperandCount() + 1 == op.getOperandCount(),
         "numerical helper arguments");
      ScalarArgs call;
      for (uint32_t i = 0; i < function.getOperandCount(); ++i)
         call.emplace_back(ir::SsaDef(function.getOperand(i)), eval(i + 1));
      for (auto it = module.iter(function.getDef()); it != module.end(); ++it) {
         if (it->getOpCode() == ir::OpCode::eReturn)
            return evaluate_scalar(module, ir::SsaDef(it->getOperand(0)), call, depth + 1, component);
         if (it->getOpCode() == ir::OpCode::eFunctionEnd) break;
      }
      break;
   }
   default: break;
   }
   require(false, "unsupported operation in scalar numerical fixture");
   return 0;
}

void constant_position_oracle(const ir::Builder &module) {
   // Exercise the real compiler's DEF + MUL path, independently check its
   // constant outputs. D3D9 zero*Inf and zero*NaN must be zero, not IEEE NaN.
   const float expected[]{0, 0, 12, -2};
   unsigned found = 0;
   for (auto [it, end] = module.getCode(); it != end; ++it) {
      if (it->getOpCode() != ir::OpCode::eOutputStore) continue;
      const auto &decl = module.getOpForOperand(*it, 0);
      if (decl.getOpCode() != ir::OpCode::eDclOutputBuiltIn || ir::BuiltIn(decl.getOperand(1)) != ir::BuiltIn::ePosition)
         continue;
      const auto &value = module.getOpForOperand(*it, 2);
      uint32_t start = 0;
      if (ir::SsaDef(it->getOperand(1))) {
         const auto &address = module.getOpForOperand(*it, 1);
         require(address.isConstant() && address.getOperandCount() == 1, "constant position address");
         start = uint32_t(address.getOperand(0));
      }
      require(start < 4 && value.getType().isScalarType(), "scalarized position output");
      const uint32_t bits = evaluate_scalar(module, value.getDef());
      float actual;
      std::memcpy(&actual, &bits, 4);
      require(actual == expected[start], "legacy multiply numerical oracle");
      require(!(found & (1u << start)), "single write per output component");
      found |= 1u << start;
   }
   require(found == 15, "position oracle observes all compiler outputs");
}

std::shared_ptr<const ShaderSource> snapshot(const Fixture &f) {
   ShaderError error{};
   auto source = ShaderSource::snapshot(f.code.data(), f.code.size() * 4, f.stage, error);
   require(bool(source) && error == ShaderError::None, f.name);
   return source;
}

void predicate_output_oracle(const ir::Builder &module, ShaderStage stage, uint32_t expected) {
   // Interpret only the scalar branch/phi subset emitted by these constant
   // fixtures. This follows the actual IR edges (including nested loop exits),
   // not the bytecode's expected branch structure. Unrelated clip/point work
   // and alpha-test coverage are not evaluated; all four main output values
   // are checked, independently of whether the fragment would be discarded.
   ir::SsaDef entry;
   for (auto [it, end] = module.getDeclarations(); it != end; ++it)
      if (it->getOpCode() == ir::OpCode::eEntryPoint) entry = ir::SsaDef(it->getOperand(0));
   require(bool(entry), "predicate oracle entry point");
   ScalarArgs values;
   ir::SsaDef label, previous;
   uint32_t found = 0, steps = 0;
   for (auto it = module.iter(entry); it != module.end(); ++it) {
      require(++steps < 2048, "predicate oracle has a finite control-flow trace");
      const auto eval = [&](ir::SsaDef def) { return evaluate_scalar(module, def, values); };
      if (it->getOpCode() == ir::OpCode::eLabel) {
         label = it->getDef();
         ScalarArgs updates;
         auto next = it;
         for (++next; next != module.end() && next->getOpCode() == ir::OpCode::ePhi; ++next) {
            bool matched = false;
            for (uint32_t i = 0; i < next->getOperandCount(); i += 2) {
               if (ir::SsaDef(next->getOperand(i)) != previous) continue;
               updates.emplace_back(next->getDef(), eval(ir::SsaDef(next->getOperand(i + 1))));
               matched = true;
            }
            require(matched, "phi has an incoming value for the executed edge");
         }
         // Phi values are simultaneous; evaluate all incoming values first.
         for (const auto &update : updates) {
            const auto old = std::find_if(values.begin(), values.end(), [&](const auto &v) { return v.first == update.first; });
            if (old == values.end()) values.push_back(update); else *old = update;
         }
      } else if (it->getOpCode() == ir::OpCode::eBranch || it->getOpCode() == ir::OpCode::eBranchConditional) {
         uint32_t target = 0;
         if (it->getOpCode() == ir::OpCode::eBranchConditional) {
            auto discarded = module.iter(ir::SsaDef(it->getOperand(1)));
            ++discarded;
            const bool demote = discarded->getOpCode() == ir::OpCode::eDemote;
            ++discarded;
            // The compiler's alpha-test branch only demotes then rejoins; it
            // cannot change a color value. No application branch is skipped.
            const bool coverageOnly = stage == ShaderStage::Pixel && demote &&
               discarded->getOpCode() == ir::OpCode::eBranch && discarded->getOperand(0) == it->getOperand(2);
            target = coverageOnly ? 2 : eval(ir::SsaDef(it->getOperand(0))) ? 1 : 2;
         }
         previous = label;
         it = module.iter(ir::SsaDef(it->getOperand(target)));
         --it; // Process the target label and its phis on the next iteration.
      } else if (it->getOpCode() == ir::OpCode::eOutputStore) {
         const auto &decl = module.getOpForOperand(*it, 0);
         if (stage == ShaderStage::Vertex ?
             (decl.getOpCode() != ir::OpCode::eDclOutputBuiltIn || ir::BuiltIn(decl.getOperand(1)) != ir::BuiltIn::ePosition) :
             decl.getOpCode() != ir::OpCode::eDclOutput) continue;
         require(eval(ir::SsaDef(it->getOperand(2))) == expected,
            "predicate component/negation selects the specified branch value");
         ++found;
      } else if (it->getOpCode() == ir::OpCode::eReturn) break;
   }
   require(found == 4, "predicate oracle observes all four scalar output components");
}

// Whatever the optimized code still loads of a register bank lies in the part
// which the reflection says is read; the rest of the bank may be left out.
void register_range_oracle(const ir::Builder &module, const ShaderInterface &reflection) {
   for (uint32_t slot = 0; slot < shader_buffer_count; ++slot)
      require(reflection.usedBytes[slot] <= reflection.bufferBytes[slot], "no more is read than there is");
   for (auto [it, end] = module.getCode(); it != end; ++it) {
      if (it->getOpCode() != ir::OpCode::eBufferLoad) continue;
      const auto &declaration = module.getOpForOperand(module.getOpForOperand(*it, 0), 0);
      const uint32_t slot = uint32_t(declaration.getOperand(2)), used = reflection.usedBytes[slot];
      const auto &address = module.getOpForOperand(*it, 1);
      if (slot > uint32_t(ShaderBuffer::Bool)) {
         require(used == reflection.bufferBytes[slot], "other parameter blocks are whole");
      } else if (address.isConstant()) {
         const uint32_t stride = declaration.getType().getSubType(0).byteSize(), number = uint32_t(address.getOperand(0));
         require((number + 1) * stride <= used, "a register the code names is in the part that is read");
      } else {
         require(used == reflection.bufferBytes[slot], "a computed register number may be any");
      }
   }
}

void compile_fixture(const Fixture &f, const char *out, std::shared_ptr<const ShaderSource> source = {}, uint32_t classes = 0,
                     uint32_t expectedOutput = 0) {
   if (!source) source = snapshot(f);
   ShaderInterface reflection;
   auto module = source->convert(&reflection);
   require(bool(module), f.name);
   if (classes) require(lower_vertex_input_w(*module, classes), "packed vertex input lowering");
   require(reflection.bufferBytes[uint32_t(ShaderBuffer::Float)] ==
      (f.stage == ShaderStage::Vertex ? 256 : 224) * 16, "float bank layout");
   require(reflection.bufferBytes[uint32_t(ShaderBuffer::Int)] == 16 * 16, "int bank layout");
   require(reflection.bufferBytes[uint32_t(ShaderBuffer::Bool)] == 16 * 4, "32-bit bool bank layout");
   for (auto [it, end] = module->getDeclarations(); it != end; ++it) {
      if (it->getOpCode() != ir::OpCode::eDclCbv) continue;
      for (uint32_t i = 0; i < it->getType().getStructMemberCount(); ++i)
         require(!it->getType().getBaseType(i).isBoolType(), "no bool in Uniform storage");
   }
   for (auto [it, end] = module->getCode(); it != end; ++it)
      if (it->getOpCode() == ir::OpCode::eBufferLoad)
         require(uint32_t(it->getOperand(2)) == 4, "scalar-layout load alignment, not vector size");
   ir::legalizeIr(*module, {});
   register_range_oracle(*module, reflection);
   if (out) {
      std::ofstream file(std::string(out) + "/" + f.name + ".ir");
      ir::Disassembler(*module, {}).disassemble(file);
      require(file.good(), "legalized IR evidence write");
   }
   if (!std::strcmp(f.name, "vs_2_0_legacy_zero")) constant_position_oracle(*module);
   if (expectedOutput && f.stage == ShaderStage::Pixel && (f.code[0] & 0xff00) == 0x0200) {
      // SM2 has the fixed fog epilogue. Evaluate predicate results with fog
      // disabled, while retaining the unspecialized production SPIR-V below.
      auto oracle = source->convert();
      std::vector<ir::SsaDef> fogLoads;
      for (const auto &op : *oracle) if (op.getOpCode() == ir::OpCode::eBufferLoad) {
         const auto &descriptor = oracle->getOpForOperand(op, 0);
         const auto &declaration = oracle->getOpForOperand(descriptor, 0);
         if (uint32_t(declaration.getOperand(2)) == uint32_t(ShaderBuffer::Fog)) fogLoads.push_back(op.getDef());
      }
      for (auto def : fogLoads) {
         const auto type = oracle->getOp(def).getType();
         auto zero = ir::Op(ir::OpCode::eConstant, type);
         for (uint32_t i = 0; i < type.computeFlattenedScalarCount(); ++i) zero.addOperand(0u);
         oracle->rewriteDef(def, oracle->add(std::move(zero)));
      }
      ir::legalizeIr(*oracle, {});
      predicate_output_oracle(*oracle, f.stage, expectedOutput);
   } else if (expectedOutput) predicate_output_oracle(*module, f.stage, expectedOutput);
   for (auto [it, end] = module->getDeclarations(); it != end; ++it)
      if (it->getOpCode() == ir::OpCode::eDclInputBuiltIn)
         require(uint32_t(it->getOperand(1)) < uint32_t(ir::BuiltIn::eLegacyAlphaTest), "no legacy inputs escape lowering");
   Mapping mapping;
   spirv::SpirvBuilder::Options options{};
   options.floatControls2 = false;
   spirv::SpirvBuilder builder(*module, mapping, options);
   builder.buildSpirvBinary();
   const auto &binary = builder.getSpirvBinary();
   require(binary.size() > 5 && binary[0] == 0x07230203, "SPIR-V emitted");
   if (std::strstr(f.name, "texture")) {
      require(mapping.samplers.count(0), "texture sampler reflected");
      require(mapping.textures.count(shader_texture_slot(0, 0)), "2D image descriptor");
   }
   if (std::strstr(f.name, "sampler")) {
      std::set<uint32_t> expectedSamplers;
      if (std::strstr(f.name, "sampler3")) expectedSamplers = {3};
      else if (std::strstr(f.name, "sampler15")) expectedSamplers = {15};
      else expectedSamplers = {0, 15};
      require(mapping.samplers == expectedSamplers, "high/multiple sampler indices preserved");
      std::set<uint32_t> expectedTextures;
      uint32_t samplerMask = 0, srvMask[4]{};
      for (auto i : expectedSamplers) {
         const auto slot = shader_texture_slot(i, std::strstr(f.name, "cube") ? 1 : std::strstr(f.name, "volume") ? 2 : 0);
         expectedTextures.insert(slot);
         samplerMask |= 1u << i;
         srvMask[slot / 32] |= 1u << (slot % 32);
      }
      require(mapping.textures == expectedTextures, "dimension-distinct high SRV slots");
      require(shader_native_bindings(f.stage, samplerMask, srvMask), "native static dimension binding qualification");
      require(reflection.bufferBytes[uint32_t(ShaderBuffer::Sampler)] == shader_sampler_count(f.stage) * 28,
         "maximum per-stage sampler parameter layout");
   }
   if (source->stage() == ShaderStage::Pixel && source->major() == 1 && !mapping.samplers.empty()) {
      const std::set<uint32_t> expectedSamplers = std::strstr(f.name, "dynamic3") ? std::set<uint32_t>{3} :
         std::strstr(f.name, "dynamic5") ? std::set<uint32_t>{5} :
         std::strstr(f.name, "dynamic_multi") ? std::set<uint32_t>{0, 5} :
         !std::strncmp(f.name, "bump_", 5) ? std::set<uint32_t>{0, 1} : std::set<uint32_t>{0};
      require(mapping.samplers == expectedSamplers, "SM1 TEX/TEXLD destination selects the sampler stage");
      uint32_t samplerMask = 0, srvMask[4]{};
      std::set<uint32_t> expectedTextures;
      for (uint32_t i : expectedSamplers) {
         samplerMask |= 1u << i;
         for (uint32_t dimension = 0; dimension < 3; ++dimension) {
            const auto slot = shader_texture_slot(i, dimension);
            expectedTextures.insert(slot);
            srvMask[slot / 32] |= 1u << (slot % 32);
         }
         require(shader_texture_dimension(i, srvMask) == dynamic_texture_dimension, "complete SM1 typed trio");
      }
      require(mapping.textures == expectedTextures, "SM1 has separate 2D/cube/volume descriptors for each stage");
      require(shader_native_bindings(f.stage, samplerMask, srvMask, true), "SM1 dynamic reflection qualifies");
      require(!shader_native_bindings(f.stage, samplerMask, srvMask), "SM2+ cannot opt into dynamic trios accidentally");
      require(reflection.bufferBytes[uint32_t(ShaderBuffer::Sampler)] == pixel_sampler_count * 28,
         "SM1 uses the same type/null constant layout as static samplers");
   }
   if (!std::strcmp(f.name, "ps_2_0_cube"))
      require(mapping.textures == std::set<uint32_t>{shader_texture_slot(0, 1)}, "cube resource slot");
   if (std::strstr(f.name, "cube") || std::strstr(f.name, "volume")) {
      bool typedImage = false;
      const uint32_t expectedDim = std::strstr(f.name, "cube") ? 3 : 2;
      for (size_t i = 5; i < binary.size();) {
         const uint32_t words = binary[i] >> 16;
         require(words && words <= binary.size() - i, "bounded SPIR-V instructions");
         if ((binary[i] & 0xffff) == 25 && words >= 9 && binary[i + 3] == expectedDim)
            typedImage = true; // Actual OpTypeImage cube/3D dimension, not a 2D alias.
         i += words;
      }
      require(typedImage, "actual SPIR-V cube/volume image type emitted");
   }
   if (!std::strcmp(f.name, "ps_2_0_volume"))
      require(mapping.textures == std::set<uint32_t>{shader_texture_slot(0, 2)}, "volume resource slot");
   if (!std::strcmp(f.name, "ps_3_0_flow")) {
      require(mapping.cb.count(uint32_t(ShaderBuffer::Float)), "flow float constants");
      require(mapping.cb.count(uint32_t(ShaderBuffer::Int)), "flow integer constants");
      require(mapping.cb.count(uint32_t(ShaderBuffer::Bool)), "flow bool constants");
   }
   if (out) {
      std::ofstream file(std::string(out) + "/" + f.name + ".spv", std::ios::binary);
      file.write(reinterpret_cast<const char *>(binary.data()), binary.size() * 4);
      require(file.good(), "SPIR-V file write");
   }
   std::printf("compiled %s (%zu SPIR-V words)\n", f.name, binary.size());
}

void vertex_input_controls(const char *out) {
   for (const char *name : {"vs_1_1_declared", "vs_2_0", "vs_3_0"}) {
      auto f = fixture(name);
      const std::string label = std::string(name) + "_packed_w";
      f.name = label.c_str();
      compile_fixture(f, out, {}, 3);
   }
   const Fixture relative{"vs_3_0_relative_input_packed_w", ShaderStage::Vertex, {0xfffe0300,
      0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000005, 0x900f0001,
      0x0200001f, 0x80000000, 0xe00f0000,
      0x0200002e, 0xb0010000, 0xa0000000,
      0x03000001, 0xe00f0000, 0x90e42000, 0xb0000000, 0xffff}};
   compile_fixture(relative, out, {}, 15);

   // Evaluate the actual lowered position outputs with independently supplied
   // fetched components. This checks W replacement, not hardware format decode.
   const auto source = snapshot(fixture("vs_2_0"));
   const auto identity = source->identity();
   for (uint32_t location = 0; location < 16; ++location) {
      for (bool force : {false, true}) for (float inputW : {-1.0f, 0.0f, 3.0f}) {
         auto module = source->convert();
         for (auto [it, end] = module->getDeclarations(); it != end; ++it)
            if (it->getOpCode() == ir::OpCode::eDclInput)
               module->rewriteOp(it->getDef(), ir::Op(*it).setOperand(it->getFirstLiteralOperandIndex(), location));
         require(lower_vertex_input_w(*module, force ? 3u << (2 * location) : 0), "full input-location key range");
         require(!lower_vertex_input_w(*module, 1u << (2 * location)) &&
                 !lower_vertex_input_w(*module, 2u << (2 * location)), "integer legacy classes stay invalid");
         ir::legalizeIr(*module, {});
         const float fetched[]{-17.0f, 0.125f, 99.0f, inputW};
         std::vector<std::pair<ir::SsaDef, float>> loads;
         for (auto [it, end] = module->getCode(); it != end; ++it) {
            if (it->getOpCode() != ir::OpCode::eInputLoad) continue;
            const auto &decl = module->getOpForOperand(*it, 0);
            if (decl.getOpCode() != ir::OpCode::eDclInput) continue;
            require(it->getType().isScalarType(), "legalized scalar vertex fetch");
            uint32_t c = uint32_t(decl.getOperand(decl.getFirstLiteralOperandIndex() + 1));
            if (ir::SsaDef(it->getOperand(1))) {
               const auto &address = module->getOpForOperand(*it, 1);
               require(address.isConstant() && address.getType().isScalarType(), "constant fetch component");
               c += uint32_t(address.getOperand(0));
            }
            require(c < 4 && (!force || c != 3), "packed W never reads the source's top two bits");
            loads.emplace_back(it->getDef(), fetched[c]);
         }
         for (const auto &[def, value] : loads) module->rewriteDef(def, module->makeConstant(value));
         uint32_t written = 0;
         for (auto [it, end] = module->getCode(); it != end; ++it) {
            if (it->getOpCode() != ir::OpCode::eOutputStore) continue;
            const auto &decl = module->getOpForOperand(*it, 0);
            if (decl.getOpCode() != ir::OpCode::eDclOutputBuiltIn || ir::BuiltIn(decl.getOperand(1)) != ir::BuiltIn::ePosition) continue;
            const auto &address = module->getOpForOperand(*it, 1);
            const uint32_t c = address ? uint32_t(address.getOperand(0)) : 0;
            require(c < 4 && !(written & (1u << c)), "position output component");
            const uint32_t bits = evaluate_scalar(*module, ir::SsaDef(it->getOperand(2)));
            float actual; std::memcpy(&actual, &bits, 4);
            require(actual == (c == 3 && force ? 1.0f : fetched[c]), "XYZ unchanged and W selected by format key");
            written |= 1u << c;
         }
         require(written == 15, "all four position components checked");
      }
   }
   require(source->identity() == identity, "format variants preserve original shader identity");
   auto pixel = snapshot(fixture("ps_2_0"))->convert();
   require(!lower_vertex_input_w(*pixel, 3), "vertex format lowering cannot alter pixel stages");
}

void register_range_controls() {
   struct { const char *name; uint32_t floats, ints, bools; } const expected[] = {
      {"vs_2_0", 0, 0, 0}, {"ps_2_0", 1, 0, 0}, {"ps_2_0_mrt", 4, 0, 0}, {"vs_3_0_custom", 2, 0, 0},
      {"vs_2_0_legacy_zero", 0, 0, 0}, // Both registers are defined by the code itself.
      {"vs_2_1_ff2vs", 256, 0, 0},     // c255
      {"vs_2_0_loop", 1, 1, 0}, {"ps_3_0_flow", 4, 1, 1}, {"vs_3_0_sampler3", 1, 0, 0},
      {"vs_3_0_relative", 256, 0, 0}, {"vs_2_0_ff2vs_lighting_loop", 256, 1, 0},
   };
   for (const auto &e : expected) {
      const auto reflection = snapshot(fixture(e.name))->reflection();
      const auto used = [&](ShaderBuffer slot) { return reflection->usedBytes[uint32_t(slot)]; };
      require(used(ShaderBuffer::Float) == e.floats * 16 && used(ShaderBuffer::Int) == e.ints * 16 &&
         used(ShaderBuffer::Bool) == e.bools * 4, "exact ranges of the register banks");
   }
   const auto sampled = snapshot(fixture("ps_2_0_texture_modulate"))->reflection();
   require(sampled->usedBytes[uint32_t(ShaderBuffer::Sampler)] == pixel_sampler_count * 28 &&
      sampled->usedBytes[uint32_t(ShaderBuffer::Fog)] == sampled->bufferBytes[uint32_t(ShaderBuffer::Fog)], "whole parameter blocks");
}

// Generated shaders are found by the state they were generated from: equal keys
// have to mean one program and one hash, whatever the ignored state holds.
void fixed_key_controls() {
   uint32_t seed = 1;
   const auto below = [&](uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; };
   const FixedKeyHash hash;
   uint32_t programs = 0, equal = 0, others = 0;
   for (uint32_t n = 0; n < 40000; ++n) {
      FixedPixelKey key;
      for (auto &s : key.stages) {
         const auto argument = [&] { return below(7) | below(4) << 4; };
         s.color = {below(5) ? 2 + below(25) : 1, argument(), argument(), argument()};
         s.alpha = {1 + below(17), argument(), argument(), argument()};
         s.result = below(2) ? 5 : 1;
         s.dimension = below(3) ? 2 + below(3) : 0;
         s.projected = below(3) ? 0 : 2 + below(3);
      }
      key.specular = below(2) != 0;
      const auto code = fixed_pixel_code(key);
      require(!code.empty(), "valid stage state generates a program");
      ++programs;
      const uint32_t active = key.active();
      for (uint32_t change = 0; change < 4; ++change) {
         auto other = key;
         const uint32_t i = below(8);
         auto &s = other.stages[i];
         switch (below(5)) {
         case 0: s.color[below(4)] ^= 1; break;
         case 1: s.alpha[below(4)] ^= 1; break;
         case 2: s.result ^= 4; break;
         case 3: s.projected ^= 2; break;
         default: other.specular = !other.specular;
         }
         const bool ignored = i > active && other.specular == key.specular;
         require(!ignored || other == key, "stages behind the end of the chain are ignored");
         if (other == key) {
            ++equal;
            require(hash(other) == hash(key) && fixed_pixel_code(other) == code, "equal pixel keys are one program");
         } else {
            others += hash(other) != hash(key);
         }
      }
   }
   require(programs == 40000 && equal > 40000 && others > 20000, "both kinds of changes occur");
   FixedTransformedKey vertex;
   std::set<size_t> hashes{hash(vertex)};
   for (uint32_t i = 0; i < fixed_texture_stages; ++i) {
      auto other = vertex;
      other.coordinateIndex[i] ^= 1;
      require(!(other == vertex) && hashes.insert(hash(other)).second, "coordinate sets are part of the vertex key");
      other = vertex;
      other.projected[i] = 3;
      require(!(other == vertex) && hashes.insert(hash(other)).second, "projection is part of the vertex key");
   }
   for (uint32_t i = 0; i < 4; ++i) {
      auto other = vertex;
      if (i == 0) other.colors = 1;
      if (i == 1) other.coordinates = 1;
      if (i == 2) other.pointSize = true;
      if (i == 3) other.fog = true;
      require(!(other == vertex) && hashes.insert(hash(other)).second, "vertex elements are part of the vertex key");
   }
}

void constant_controls() {
   ShaderConstants values;
   for (auto stage : {ShaderStage::Vertex, ShaderStage::Pixel}) {
      for (auto bank : {ShaderBuffer::Float, ShaderBuffer::Int, ShaderBuffer::Bool}) {
         const uint32_t limit = ShaderConstants::register_limit(stage, bank);
         const uint32_t stride = bank == ShaderBuffer::Bool ? 4 : 16;
         uint32_t bits[4]{0x7fc01234, 0x80000000, 0, 0xffffffff};
         require(values.take_changes(stage, bank) == 0, "initial constants require upload");
         require(values.take_changes(stage, bank) == UINT32_MAX, "a change is reported once");
         require(values.update(stage, bank, limit, 0, nullptr) == ConstantUpdate::Unchanged, "empty boundary update");
         require(values.update(stage, bank, limit, 1, bits) == ConstantUpdate::Invalid, "constant end bound");
         require(values.update(stage, bank, UINT32_MAX, 1, bits) == ConstantUpdate::Invalid, "constant first overflow");
         require(values.update(stage, bank, 0, UINT32_MAX, bits) == ConstantUpdate::Invalid, "constant count overflow");
         require(values.update(stage, bank, 0, 1, nullptr) == ConstantUpdate::Invalid && values.take_changes(stage, bank) == UINT32_MAX,
            "invalid update leaves bank unchanged");
         require(values.update(stage, bank, limit - 1, 1, bits) == ConstantUpdate::Changed, "last legal register");
         require(values.take_changes(stage, bank) == (limit - 1) * stride, "a change starts at its register");
         require(values.update(stage, bank, limit - 1, 1, bits) == ConstantUpdate::Unchanged && values.take_changes(stage, bank) == UINT32_MAX,
            "exact duplicate does not trigger another GPU upload");
         // Registers which stay the same in front of the first different one are no change.
         std::vector<uint32_t> all(limit * stride / 4);
         std::memcpy(all.data(), values.data(stage, bank), all.size() * 4);
         for (uint32_t number : {limit - 1, limit / 2, 5u, 0u}) {
            all[number * stride / 4] ^= 1;
            require(values.update(stage, bank, 0, limit, all.data()) == ConstantUpdate::Changed, "one register of many");
            const uint32_t from = values.take_changes(stage, bank);
            require(from <= number * stride && number * stride - from < 16, "the change is found where it is");
            require(!std::memcmp(values.data(stage, bank), all.data(), all.size() * 4), "and stored");
         }
         all[0] ^= 1;
         all[7 * stride / 4] ^= 1;
         require(values.update(stage, bank, 7, 1, &all[7 * stride / 4]) == ConstantUpdate::Changed &&
            values.update(stage, bank, 0, 1, &all[0]) == ConstantUpdate::Changed &&
            values.update(stage, bank, 7, 1, &all[7 * stride / 4]) == ConstantUpdate::Unchanged &&
            values.take_changes(stage, bank) == 0, "the lowest of several changes counts");
         require(values.bytes(stage, bank) == limit * stride, "API units match scalar CBV layout");
      }
   }
   const uint32_t raw[]{0, 2, 0xffffffff, 0x80000000};
   const uint32_t normalized[]{0, 1, 1, 1};
   require(values.update(ShaderStage::Vertex, ShaderBuffer::Bool, 0, 4, raw) == ConstantUpdate::Changed, "boolean truth values");
   require(!std::memcmp(values.data(ShaderStage::Vertex, ShaderBuffer::Bool), normalized, sizeof(raw)), "normalized scalar U32 bool bank");
   values.take_changes(ShaderStage::Vertex, ShaderBuffer::Bool);
   require(values.update(ShaderStage::Vertex, ShaderBuffer::Bool, 0, 4, normalized) == ConstantUpdate::Unchanged &&
      values.take_changes(ShaderStage::Vertex, ShaderBuffer::Bool) == UINT32_MAX, "equivalent BOOL encodings do not upload");
   uint32_t exact[]{0x7fc01234, 0x80000000, 0xff800000, 0x3f800001};
   require(values.update(ShaderStage::Vertex, ShaderBuffer::Float, 0, 1, exact) == ConstantUpdate::Changed, "float payload snapshot");
   const auto *stored = static_cast<const uint32_t *>(values.data(ShaderStage::Vertex, ShaderBuffer::Float));
   require(!std::memcmp(stored, exact, sizeof(exact)), "NaN payload, signed zero and precision are not normalized");
   exact[0] = 0;
   require(stored[0] == 0x7fc01234 && values.take_changes(ShaderStage::Pixel, ShaderBuffer::Float) == UINT32_MAX,
      "owned data and stage isolation");
   require(values.take_changes(ShaderStage(2), ShaderBuffer::Float) == UINT32_MAX &&
      values.take_changes(ShaderStage::Vertex, ShaderBuffer::Fog) == UINT32_MAX, "nothing to report about other banks");
   require(values.update(ShaderStage(2), ShaderBuffer::Float, 0, 1, raw) == ConstantUpdate::Invalid &&
      values.update(ShaderStage::Vertex, ShaderBuffer::Fog, 0, 1, raw) == ConstantUpdate::Invalid, "typed bank validation");
}

// Random operations against one flag per byte. Returns how often a list of
// `least` ranges, which grows to `most`, had to cover more than it was given.
template<uint32_t least, uint32_t most, uint32_t size>
uint32_t byte_ranges(uint32_t runs, uint32_t steps, uint32_t rare, uint32_t few, uint32_t seed) {
   using List = RangeList<least, most>;
   using Flags = std::array<bool, size>;
   const auto random = [&](uint32_t limit) {
      seed = seed * 1664525u + 1013904223u;
      return uint32_t(uint64_t(seed) * limit >> 32);
   };
   struct Model {
      List ranges;
      Flags exact{};
      bool overflowed = false; // Since when it has been empty or a single range.
      void set(uint32_t first, uint32_t end, bool value) {
         std::fill(exact.begin() + std::min(first, end), exact.begin() + end, value);
      }
      static uint32_t pieces(const Flags &flags) {
         uint32_t count = 0;
         for (uint32_t i = 0; i < size; ++i) count += flags[i] && (!i || !flags[i - 1]);
         return count;
      }
      Flags check() {
         overflowed |= pieces(exact) > most;
         Flags listed{};
         uint32_t previous = 0;
         uint64_t bytes = 0;
         ranges.parts(ranges.cover(0, size), [&](uint32_t from, uint32_t to) {
            require(from >= previous && from < to && to <= size, "listed ranges are sorted, disjoint and not empty");
            previous = to;
            bytes += to - from;
            std::fill(listed.begin() + from, listed.begin() + to, true);
         });
         for (uint32_t i = 0; i < size; ++i) {
            require(listed[i] == exact[i] || (ranges.coalesced() && listed[i]), "a full list never lacks anything");
            require(ranges.intersects(i, i + 1) == listed[i], "single bytes");
         }
         require(!ranges.coalesced() || (overflowed && !ranges.empty()), "it knows whether it has closed gaps");
         require(ranges.bytes() == bytes && ranges.empty() == !bytes, "listed size");
         require(ranges.many() == (pieces(listed) >= least - least / 8), "whether it is long");
         return listed;
      }
   };
   uint32_t full = 0;
   for (uint32_t run = 0; run < runs; ++run) {
      Model model, other;
      const uint32_t longest = 1 + random(run % 2 ? few : size);
      uint32_t end = 0;
      for (uint32_t step = 0; step < steps; ++step) {
         const uint32_t first = random(3) ? random(size) : end; // Often where the last one ended.
         const uint32_t what = random(rare) ? 5 + random(95) : random(5);
         end = std::min(size, first + random(longest + 1));
         if (what < 2) {
            what ? model.ranges.clear() : model.ranges.reset(); model.exact = {}; model.overflowed = false;
         } else if (what == 2) {
            model.ranges.assign(first, end); model.exact = {}; model.set(first, end, true); model.overflowed = false;
         } else if (what < 5) {
            const Flags listed = other.check();
            const bool coalesced = model.ranges.coalesced() || other.ranges.coalesced();
            model.overflowed |= other.overflowed;
            model.ranges.take(other.ranges);
            require(!coalesced || model.ranges.coalesced(), "it says that also of what it takes");
            require(other.ranges.empty() && !other.ranges.coalesced(), "nothing stays behind");
            other.exact = {}; other.overflowed = false;
            // They come one after the other.
            model.overflowed |= Model::pieces(model.exact) + Model::pieces(listed) > most;
            for (uint32_t i = 0; i < size; ++i) model.exact[i] |= listed[i];
         } else if (what < 40) {
            model.ranges.remove(first, end); model.set(first, end, false);
            require(!model.ranges.intersects(first, end), "nothing of it stays, however full the list is");
         } else {
            auto &to = what < 45 ? other : model;
            to.ranges.add(first, end); to.set(first, end, true);
            to.overflowed |= Model::pieces(to.exact) > most;
         }
         const Flags listed = model.check();
         full += model.overflowed;
         if (!random(4)) require(model.ranges.nearly_full() == (Model::pieces(listed) >= most - most / 8), "how much room there is");
         const uint32_t from = random(size), to = std::min(size, from + random(size));
         require(model.ranges.intersects(from, to) == std::any_of(listed.begin() + from, listed.begin() + to, [](bool b) { return b; }),
            "overlapping ranges");
         Flags inside{}, visited{};
         uint32_t low = size, high = 0;
         for (uint32_t i = from; i < to; ++i) {
            if (!(inside[i] = listed[i])) continue;
            low = std::min(low, i);
            high = i + 1;
         }
         const auto cover = model.ranges.cover(from, to);
         require(cover.empty() == !high, "whether anything is listed");
         require(!high || (cover.first == low && cover.end == high && cover.gaps == (Model::pieces(inside) > 1)),
            "the smallest cover");
         model.ranges.parts(cover, [&](uint32_t begin, uint32_t behind) {
            require(begin < behind && (!cover.gaps || behind < cover.end || begin > cover.first), "parts are not empty");
            for (; begin < behind; ++begin) require(!std::exchange(visited.at(begin), true), "each part comes once");
         });
         require(visited == inside, "all parts of the range");
         if (high) {
            while (low && listed[low - 1]) --low;
            while (high < size && listed[high]) ++high;
            const auto around = model.ranges.around(cover);
            require(around.first == low && around.end == high && around.gaps == cover.gaps, "with all of the first and the last part");
         }
         const uint32_t wanted = 1 + random(size);
         uint32_t begin = 0, behind = 0, count = 0;
         while (begin < size && !listed[begin]) ++begin;
         for (uint32_t i = begin; i < size && count < wanted; ++i)
            if (listed[i]) { ++count; behind = i + 1; }
         const auto front = model.ranges.front(wanted);
         require(front.empty() == model.ranges.empty() && (front.empty() || (front.first == begin && front.end == behind)), "the first ones");
         require(front.gaps == (!front.empty() && !std::all_of(listed.begin() + begin, listed.begin() + behind, [](bool b) { return b; })),
            "with what lies between them");
      }
   }
   return full;
}

void byte_ranges() {
   // As it is used, one which is soon full, and one with more ranges than fit.
   static_assert(std::is_same_v<ByteRanges, RangeList<8, 512>>);
   require(!byte_ranges<8, 512, 97>(400, 60, 12, 6, 1), "enough room for all of them");
   require(byte_ranges<3, 8, 97>(800, 60, 12, 6, 2) > 1000, "full lists are covered");
   require(byte_ranges<2, 2, 40>(800, 60, 12, 6, 4) > 1000, "the shortest ones");
   require(byte_ranges<8, 512, 4000>(4, 5000, 3000, 2, 3) > 1000, "large ones, too");
   RangeList<3, 8> alike; // Meshes of one size, every other one of them.
   for (uint32_t i = 0; i < 9; ++i) alike.add(4 * i, 4 * i + 2);
   for (uint32_t i = 0; i < 36; i += 4) require(alike.cover(i, i + 2).end == i + 2 && !alike.cover(i, i + 2).gaps, "a full list makes room");
   require(alike.bytes() == 9 * 2 + 4 * 2, "with half of the gaps at most");
}

// Many meshes in one buffer, drawn in an order of their own in every frame.
void index_windows() {
   uint32_t state = 5;
   const auto random = [&](uint32_t limit) {
      state = state * 1664525u + 1013904223u;
      return uint32_t(uint64_t(state) * limit >> 32);
   };
   for (uint32_t bytes : {2u, 4u})
      for (uint32_t meshes : {2u, 5u, 40u, 192u, 1000u, 3000u})
         for (uint32_t longest : {4u, 400u}) {
            IndexBoundsCache cache;
            std::vector<IndexBoundsCache::Window> windows(meshes);
            uint32_t indices = 0;
            for (auto &window : windows) {
               window = {0, indices * bytes, 3 * (1 + random(longest))};
               indices += window.count;
            }
            uint32_t entries = 4; // As many as the table may have at last.
            while (entries < 4096 && indices >= entries * 32) entries *= 2;
            for (uint64_t version = 0; version < 4; ++version)
               for (uint32_t frame = 0; frame < 3; ++frame) {
                  uint32_t scans = 0;
                  for (uint32_t i = 0; i < meshes; ++i) {
                     auto window = windows[i * 1009 % meshes];
                     window.version = version;
                     const IndexBounds bounds{window.start + uint32_t(version), window.start + window.count};
                     const auto *known = cache.find(window);
                     if (!known) known = cache.find_displaced(window);
                     if (known) {
                        require(known->low == bounds.low && known->high == bounds.high, "bounds of this window and these contents");
                        continue;
                     }
                     ++scans;
                     cache.store(window, bounds, indices);
                     known = cache.find(window);
                     if (!known) known = cache.find_displaced(window);
                     require(known && known->low == bounds.low && known->high == bounds.high, "the bounds found last are kept");
                  }
                  require(frame || scans == meshes, "a write invalidates what was known");
                  if (frame > 1 && meshes * 3 <= entries)
                     require(scans <= meshes / 20, "windows which come back are not scanned again");
                  require(!frame || scans + entries >= meshes, "a table does not grow beyond the size of its buffer");
               }
         }
   // Windows which all want the same place, however large the table.
   IndexBoundsCache cache;
   std::vector<uint32_t> starts;
   for (uint32_t start = 0; starts.size() < 12; ++start)
      if (((start ^ 3 << 7) * 0x9e3779b1u) >> 19 == 77) starts.push_back(start);
   const auto known = [&](uint32_t start) {
      const auto *bounds = cache.find({1, start, 3});
      if (!bounds) bounds = cache.find_displaced({1, start, 3});
      require(!bounds || (bounds->low == start && bounds->high == start), "bounds of this window");
      return bounds != nullptr;
   };
   for (uint32_t i = 0; i < 40; ++i) {
      const uint32_t start = starts[i % starts.size()];
      if (!known(start)) cache.store({1, start, 3}, {start, start}, UINT32_MAX);
      require(known(start), "the bounds found last are kept");
      require(std::count_if(starts.begin(), starts.end(), known) == std::min<int>(i + 1, 4), "as many as there are places");
   }
}

/* An application which keeps the promises it makes and a GPU which is late,
 * sometimes by a lot. Every piece knows its contents, the last submission which
 * reads it from the storage and whether the application has locked it since it
 * was uploaded. What a submission has still to read must not be written, not
 * even with the same value: only a lock with the promise allows to do that. */
struct UploadCounts {
   uint32_t uploads, widened, avoided, needless, renewed, copies, settled, early;
   uint32_t kept; // What the list has forgotten, and the GPU is reading.
};
template<uint32_t size> UploadCounts upload_model(uint32_t runs, uint32_t steps, uint32_t longest, uint32_t many, uint32_t seed, bool asks = false) {
   const auto random = [&](uint32_t limit) {
      seed = seed * 1664525u + 1013904223u;
      return uint32_t(uint64_t(seed) * limit >> 32);
   };
   struct Uses {
      uint64_t reads = 0, through = 0;
      uint64_t last() const { return reads; }
      bool done(uint64_t submission) const { return submission <= through; }
   };
   UploadCounts n{};
   for (uint32_t run = 0; run < runs; ++run) {
      // Any draw may get a copy, or as many as the state wants to give.
      const uint32_t piece = asks ? 64u << random(7) : 1, all = size * piece;
      BufferUploadState state;
      Uses uses;
      uint64_t recording = 1;
      std::array<uint32_t, size> store{}, storage{};
      std::array<uint64_t, size> read{};      // By which submission, from this storage.
      std::array<uint64_t, size> before{};    // The same as of the last lock without the promise.
      std::array<bool, size> promised{};      // Read since then.
      std::array<bool, size> locked{};        // Since it was uploaded.
      uint32_t serial = 0;
      // In bytes, for the current storage. Discarding counts as writing all,
      // and whenever following begins the storage may be worth all it has.
      uint64_t sent = 0, written = all, copied = 0;
      state.created(all);
      const auto lock = [&](uint32_t first, uint32_t end, bool promise, bool discard) {
         if (!promise) { promised.fill(false); before = read; }
         if (discard) locked.fill(true);
         written += (end - first) * piece + (discard ? all : 0);
         for (uint32_t i = first; i < end; ++i) {
            locked[i] = true;
            if (random(4) && !(promise && promised[i])) store[i] = ++serial;
         }
      };
      const auto upload = [&](const BufferUploadState::Lack &lack) {
         state.missing(lack, [&](uint32_t first, uint32_t end) {
            for (uint32_t i = first / piece; i < end / piece; ++i) {
               require(before[i] <= uses.through, "no draw loses what it has yet to read");
               require(read[i] <= uses.through || (locked[i] && storage[i] == store[i]), "and nothing is written there without need");
               storage[i] = store[i];
               locked[i] = false;
            }
         });
         state.uploaded(lack);
         ++n.uploads;
      };
      // As use_buffer() does it.
      const auto draw = [&](uint32_t first, uint32_t end) {
         const uint32_t from = first * piece, to = end * piece;
         if (!state.settled()) {
            if (const auto wanted = state.lacks(from, to); !wanted.empty()) {
               auto lack = wanted;
               const bool kept = state.may_rewrite(wanted);
               if (!state.unhindered() && !state.widen_in_place(&lack, uses)) {
                  require(lack.first == wanted.first && lack.end == wanted.end, "what does not fit is not widened");
                  bool used = false;
                  state.missing(lack, [&](uint32_t a, uint32_t b) {
                     for (uint32_t i = a / piece; i < b / piece; ++i) used |= read[i] > uses.through;
                  });
                  ++(used ? n.avoided : n.needless);
                  n.kept += used && kept;
                  if (asks ? state.prefer_copy(to - from) : random(3)) { // This draw gets a copy of the store.
                     std::fill(promised.begin() + first, promised.begin() + end, true);
                     state.copied(to - from);
                     copied += BufferUploadState::copy_cost + (to - from);
                     ++n.copies;
                     return;
                  }
                  require(!asks || sent <= written + copied + BufferUploadState::copy_cost + (to - from),
                     "draws do not need more sent than the application writes and copies would cost");
                  state.replaced();
                  storage.fill(UINT32_MAX);
                  read.fill(0);
                  before.fill(0);
                  uses.reads = sent = written = copied = 0;
                  ++n.renewed;
                  lack = state.lacks(from, to);
               }
               require(lack.first <= wanted.first && lack.end >= wanted.end, "a draw gets all it lacks");
               n.widened += lack.first < from || lack.end > to;
               state.missing(state.lacks(from, to), [&](uint32_t a, uint32_t b) { sent += b - a; });
               upload(lack);
               require(state.lacks(from, to).empty(), "and need not ask again");
            } else if (state.chore()) {
               state.release(uses);
               if (const auto more = state.chore_lack(); more.empty()) {
                  const bool late = uses.reads > uses.through;
                  state.settle();
                  ++(state.settled() ? n.settled : n.early);
                  require(state.settled() || late, "nobody waits for a GPU which is through with everything");
                  if (state.settled()) written += all;
               } else if (state.fits_in_place(more, uses)) {
                  upload(more);
               }
            }
            if (!state.settled()) state.read(from, to);
         }
         for (uint32_t i = first; i < end; ++i) {
            require(storage[i] == store[i], "a draw finds what the application has written");
            read[i] = recording;
            promised[i] = true;
         }
         uses.reads = recording;
      };
      const auto range = [&](uint32_t most) {
         const uint32_t pieces = 1 + random(most), first = random(size - pieces + 1);
         return std::pair(first, first + pieces);
      };
      const auto change = [&](uint32_t kind, uint32_t first, uint32_t end) {
         const bool promise = kind < 3; // Of the others one discards, one only reads and one is no lock.
         if (kind == 4) {
            state.locked(false, false, uses);
            lock(first, first, false, false);
            return;
         }
         if (kind == 5) {
            state.written(first * piece, (end - first) * piece, uses);
         } else {
            state.locked(promise, kind == 3, uses);
            state.unlocked(first * piece, (end - first) * piece);
         }
         lock(first, end, promise, kind == 3);
      };
      for (uint32_t step = 0; step < steps; ++step) {
         const uint32_t what = random(16);
         if (what < 8) {
            const auto [first, end] = range(longest);
            draw(first, end);
         } else if (what < 13) {
            const auto [first, end] = range(longest * 2);
            change(random(6), first, end);
         } else if (what < 15) {
            if (random(3)) ++recording;
            if (run % 3) uses.through = recording - 1 - random(uint32_t(recording - uses.through)); // Else it stands still.
         } else if (!random(3)) {
            // For some time every draw wants the same.
            const auto [first, end] = range(longest);
            for (uint32_t i = random(1500); i; --i) draw(first, end);
         } else if (!many) {
            const bool settled = state.settled();
            state.settle(); // It knows itself whether it may.
            if (state.settled() && !settled) written += all;
         } else if (const uint32_t kind = random(6), count = random(many); random(3)) {
            // Much changes here and there, or much is drawn.
            const bool drawn = random(2);
            for (uint32_t i = 0; i < count; ++i) {
               const auto [first, end] = range(2);
               if (drawn) draw(first, end); else change(kind, first, end);
            }
         } else {
            // What lies between the parts which are drawn changes, before they are drawn again.
            const uint32_t parts = std::min(count, size / 6), start = random(size - parts * 6 + 1);
            for (uint32_t i = 0; i < parts; ++i) draw(start + i * 6, start + i * 6 + 2);
            for (uint32_t i = 0; i < parts; ++i) change(kind, start + i * 6 + 3, start + i * 6 + 4);
            for (uint32_t i = 0; i < parts; ++i) draw(start + i * 6, start + i * 6 + 2);
         }
      }
   }
   return n;
}

void upload_models() {
   // Some pieces, for which the lists always have room.
   auto n = upload_model<48>(300, 300, 12, 0, 7);
   require(n.uploads > 15000 && n.avoided > 5000 && n.copies > 4000 && n.settled > 400 && n.early > 100, "all of that happens");
   require(n.needless * 5 < n.avoided && !n.kept, "and what is taken for busy mostly is");
   n = upload_model<48>(100, 300, 12, 0, 13, true);
   require(n.uploads > 4000 && n.renewed > 500 && n.copies > 500, "copies and new storage are chosen");
   // More than they have room for.
   n = upload_model<4800>(40, 300, 40, 3000, 11);
   require(n.uploads > 100000 && n.widened > 30000 && n.avoided > 500 && n.copies > 400 && n.settled > 50 && n.early > 50, "and here, too");
   require(n.kept > 50, "closed gaps are not written while they are read");
}

void buffer_controls() {
   byte_ranges();
   index_windows();
   upload_models();
   const auto lacks = [](const BufferUploadState &state, uint32_t size) {
      std::vector<std::pair<uint32_t, uint32_t>> result;
      state.missing(state.lacks(0, size), [&](uint32_t first, uint32_t end) { result.emplace_back(first, end); });
      return result;
   };
   const auto current = [](const BufferUploadState &state, uint32_t first, uint32_t end) { return state.lacks(first, end).empty(); };
   const auto busy = [](const BufferUploadState &state, uint32_t first, uint32_t end) { return state.busy(state.lacks(first, end)); };
   const auto uploaded = [](BufferUploadState &state, uint32_t first, uint32_t end) { state.uploaded(state.lacks(first, end)); };
   using Ranges = std::vector<std::pair<uint32_t, uint32_t>>;
   struct Uses {
      uint64_t reads = 1, through = 0; // The last submission which reads the storage, and the last which the GPU has made.
      uint64_t last() const { return reads; }
      bool done(uint64_t submission) const { return submission <= through; }
   } gpu;
   // For a buffer no draw may still read from: there is nothing to ask.
   struct Nobody {
      uint64_t last() const { return 9; }
      bool done(uint64_t) const { require(false, "nobody asks for a submission which does not matter"); return true; }
   } nobody;
   for (uint32_t first : {0u, 1u, 7u, 48u, 999u}) {
      for (uint32_t bytes : {0u, 1u, 4u, 16u}) {
         BufferUploadState upload;
         require(!upload.ready && !upload.contentVersion, "buffer starts unallocated");
         upload.created(1024);
         require(upload.ready && current(upload, 0, 1024), "creation uploads the store");
         require(!upload.release(nobody), "and nothing has been read before that");
         upload.written(first, bytes, gpu);
         require(upload.contentVersion == (bytes ? 1 : 0) && lacks(upload, 1024) == (bytes ? Ranges{{first, first + bytes}} : Ranges{}),
            "exact validated write interval");
         require(busy(upload, 0, 1024) == bool(bytes), "earlier draws may have read everything");
         upload.idle();
         require(!busy(upload, 0, 1024) && !upload.release(nobody), "nothing is busy after the last draw completed");
         uploaded(upload, 0, 1024);
         require(lacks(upload, 1024).empty(), "an upload completes the storage");
      }
   }
   BufferUploadState upload;
   upload.created(1024);
   upload.locked(true, false, gpu);
   upload.unlocked(0, 64);
   require(!busy(upload, 0, 1024), "the promise covers all draws since creation");
   uploaded(upload, 0, 64);
   upload.read(0, 64);
   upload.locked(true, false, gpu);
   upload.unlocked(0, 128);
   require(!busy(upload, 0, 128), "and those since the last lock without it");
   uploaded(upload, 0, 128);
   upload.read(64, 128);
   upload.locked(false, false, gpu); // Reading breaks the promise as well.
   upload.unlocked(0, 0);
   upload.locked(true, false, gpu);
   upload.unlocked(120, 80);
   require(busy(upload, 100, 200) && !busy(upload, 200, 1024), "but not those before");
   require(!upload.prefer_copy(1), "a copy costs more than filling a storage as small as this one");
   upload.replaced();
   require(!current(upload, 0, 1) && !busy(upload, 0, 1024), "new storage holds nothing and is not in use");
   uploaded(upload, 0, 1024);
   upload.read(300, 400);
   upload.locked(false, false, gpu);
   upload.unlocked(200, 100);
   upload.unlocked(400, 100);
   require(lacks(upload, 1024) == Ranges{{200, 300}, {400, 500}} && !busy(upload, 0, 1024) && !busy(upload, 250, 450),
      "what lies between two missing parts may be in use");
   upload.unlocked(399, 1);
   require(busy(upload, 0, 1024) && !busy(upload, 0, 399), "one byte of them may not");
   upload.locked(false, true, gpu);
   require(!current(upload, 0, 1) && !upload.prefer_copy(1), "a discarded, fully used storage is replaced at once");
   for (const bool filled : {false, true}) {
      BufferUploadState large;
      large.created(1 << 20, filled);
      require(current(large, 0, 1) == filled && large.prefer_copy(100) != filled, "an empty storage has cost nothing to fill");
   }
   // A full list closes older gaps, but never that of the latest upload.
   {
      BufferUploadState sparse;
      constexpr uint32_t bytes = 96 * 512 + 48;
      sparse.created(bytes);
      sparse.locked(false, true, gpu);
      sparse.unlocked(0, bytes);
      sparse.replaced();
      for (uint32_t i = 0; i < 512; ++i) {
         const uint32_t first = 48 + 96 * i, end = first + 48;
         uploaded(sparse, first, end);
         sparse.read(first, end);
         require(current(sparse, first, end), "repeating a sparse draw needs no upload");
      }
      require(sparse.may_rewrite(sparse.lacks(48, 96)), "a coalesced gap may still be in use");
      require(!sparse.may_rewrite(sparse.lacks(0, 48)), "adjacent untouched bytes remain available");
      constexpr uint32_t middle = 96 * 256; // It has closed the first half of the gaps.
      auto lack = sparse.lacks(middle - 48, middle + 144);
      require(lack.gaps && sparse.may_rewrite(lack), "one of several parts is enough");
      lack = sparse.lacks(middle, middle + 144);
      require(lack.gaps && !sparse.may_rewrite(lack), "what lies between them is not written");
      // That holds for a short list, too, as long as it has closed any.
      uploaded(sparse, 1000, bytes);
      gpu = {5, 4};
      lack = sparse.lacks(48, 96);
      require(!sparse.unhindered() && !sparse.busy(lack), "the list itself is in the way");
      require(!sparse.fits_in_place(lack, gpu) && !sparse.widen_in_place(&lack, gpu) && lack.first == 48 && lack.end == 96, "no draw or chore uploads it");
      lack = sparse.lacks(0, 48);
      require(sparse.fits_in_place(lack, gpu) && sparse.widen_in_place(&lack, gpu) && lack.end == 48, "nobody reads this");
      gpu.through = 5;
      lack = sparse.lacks(48, 96);
      require(sparse.fits_in_place(lack, gpu) && sparse.widen_in_place(&lack, gpu) && lack.first == 48 && lack.end == 96, "now the GPU is through");
      sparse.idle();
      require(!sparse.may_rewrite(sparse.lacks(48, 96)), "completed reads are no longer protected");
      gpu = {1, 0};
   }
   // What is missing beside an upload goes along if the list is long: if it is
   // not larger, or if there is no room for both sides of it. Never if a draw
   // may still read it.
   {
      constexpr uint32_t apart = 4000, part = 1000;
      const auto wanted = [&](BufferUploadState &state, uint32_t first, uint32_t end) {
         auto lack = state.lacks(first, end);
         return std::tuple(state.widen_in_place(&lack, gpu), lack.first, lack.end);
      };
      const auto fits = [](uint32_t first, uint32_t end) { return std::tuple(true, first, end); };
      for (uint32_t parts : {6u, 7u, 447u, 448u}) {
         gpu = {1, 0};
         BufferUploadState holes;
         holes.created(parts * apart);
         for (uint32_t i = 0; i < parts; ++i) {
            holes.locked(true, false, gpu);
            holes.unlocked(i * apart, part);
         }
         const bool many = parts > 6, full = parts > 447;
         require(holes.unhindered() == !many, "a few are uploaded as they are");
         require(wanted(holes, 0, 1000) == fits(0, 1000) && wanted(holes, 100, 101) == (full ? fits(0, 101) : fits(100, 101)), "both sides are larger");
         require(wanted(holes, 400, 500) == (full ? fits(0, 500) : fits(400, 500)) && wanted(holes, 500, 600) == (full ? fits(500, 1000) : fits(500, 600)),
            "the smaller side");
         require(wanted(holes, 450, 550) == (full ? fits(0, 1000) : fits(450, 550)), "both are the same");
         require(wanted(holes, 50, 150) == (many ? fits(0, 150) : fits(50, 150)) && wanted(holes, 900, 960) == (many ? fits(900, 1000) : fits(900, 960)),
            "one side is not larger");
         require(wanted(holes, 100, 800) == (many ? fits(0, 1000) : fits(100, 800)), "neither is");
         require(wanted(holes, 900, 4100) == (many ? fits(0, 5000) : fits(900, 4100)), "beside the first and the last of several parts");
         holes.idle();
         holes.read(0, 50);
         holes.locked(false, false, gpu);
         require(!holes.unhindered(), "draws may be in the way");
         require(wanted(holes, 50, 150) == fits(50, 150) && wanted(holes, 0, 100) == std::tuple(false, 0u, 100u), "a draw in flight reads the one side");
         require(wanted(holes, 900, 960) == (many ? fits(900, 1000) : fits(900, 960)), "but not the other one");
         gpu.through = 1;
         require(wanted(holes, 50, 150) == (many ? fits(0, 150) : fits(50, 150)), "until the GPU is through");
      }
      gpu = {1, 0};
   }
   // What earlier draws read is in use until the GPU is through with the last of them.
   {
      BufferUploadState pool;
      pool.created(1024);
      gpu = {4, 0};
      pool.written(0, 64, gpu); // Submission 4 and those before may read everything.
      uploaded(pool, 0, 64);
      gpu.reads = 5;
      pool.read(100, 200);
      pool.written(100, 100, gpu);
      require(busy(pool, 100, 200) && !pool.release(gpu) && busy(pool, 100, 200), "nothing is through");
      uploaded(pool, 100, 200);
      gpu = {6, 0};
      pool.read(300, 400);
      pool.written(0, 1024, gpu);
      gpu.through = 4;
      require(busy(pool, 0, 1024) && pool.release(gpu) && busy(pool, 100, 101) && busy(pool, 399, 400), "the later two are not");
      require(!busy(pool, 0, 100) && !busy(pool, 200, 300) && !busy(pool, 400, 1024) && !pool.release(gpu), "what only the first one had read");
      gpu.through = 5;
      require(!pool.release(gpu) && busy(pool, 100, 200), "both are kept as one part");
      gpu.through = 6;
      require(pool.release(gpu) && !busy(pool, 0, 1024) && lacks(pool, 1024) == Ranges{{0, 1024}}, "now all are");
      // New storage is in nobody's use, whenever the old one was read.
      BufferUploadState renewed;
      renewed.created(1024);
      gpu = {1, 0};
      renewed.written(0, 1024, gpu);
      gpu.reads = 2;
      renewed.read(0, 100);
      renewed.written(0, 1024, gpu);
      require(busy(renewed, 0, 100) && busy(renewed, 200, 300), "both have been read");
      renewed.replaced();
      renewed.read(500, 600);
      renewed.written(0, 1024, gpu);
      require(busy(renewed, 500, 600) && !busy(renewed, 0, 500) && !busy(renewed, 600, 1024), "only what has been read of the new one");
      // The same submission reads on: nothing is to be gained from two parts.
      pool.replaced();
      uploaded(pool, 0, 1024);
      gpu = {8, 7};
      for (uint32_t i = 0; i < 3; ++i) {
         pool.read(i * 100, i * 100 + 50);
         pool.written(i * 100, 50, gpu);
         gpu.reads += i; // 8, 8, 9 and 11 in the end.
      }
      gpu.through = 8;
      require(pool.release(gpu) && !busy(pool, 0, 150) && busy(pool, 200, 250), "two of three locks in one submission");
      // A lock of any kind ends a quiet time. Nothing is forgotten before all is there.
      uint32_t quiet = 0;
      while (!pool.chore()) ++quiet;
      require(quiet + 1 == BufferUploadState::chore_draws, "chores are rare");
      for (uint32_t i = 0; i < 100; ++i) pool.chore();
      pool.locked(true, false, gpu);
      for (quiet = 0; !pool.chore(); ++quiet) { }
      require(quiet + 1 == BufferUploadState::chore_draws, "quiet draws count from the last lock");
      require(!pool.settled() && pool.chore_lack().first == 0 && pool.chore_lack().end == 250 && pool.chore_lack().gaps, "all that is missing");
      uploaded(pool, 0, 1024);
      require(pool.chore_lack().empty() && !pool.settled(), "nothing is left to do");
      pool.settle();
      require(!pool.settled(), "but the GPU has not made all draws from before the last lock without the promise");
      gpu.through = gpu.reads;
      require(pool.release(gpu) && !pool.release(nobody), "now it has");
      pool.unlocked(30, 10);
      pool.settle();
      require(!pool.settled() && lacks(pool, 1024) == Ranges{{30, 40}}, "but something is missing again");
      uploaded(pool, 30, 40);
      pool.settle();
      require(pool.settled() && !busy(pool, 0, 1024) && !pool.release(nobody), "nobody follows any more");
      pool.read(500, 600);
      pool.locked(true, false, gpu);
      pool.unlocked(0, 100);
      require(!pool.settled() && !busy(pool, 0, 100), "the promise covers the draws of that time");
      pool.locked(false, false, gpu);
      require(busy(pool, 0, 100), "which may have read everything");
      // The next promise does not cover what was drawn before the last lock
      // without it, however long ago that was. Submission 1 may read all, 2
      // reads some of it before that lock and 3 something else after it.
      for (uint64_t through = 0; through <= 3; ++through) {
         BufferUploadState waits;
         waits.created(1024);
         gpu = {1, 0};
         waits.written(900, 10, gpu);
         uploaded(waits, 900, 910);
         gpu.reads = 2;
         waits.read(100, 200);
         waits.locked(false, false, gpu);
         gpu.reads = 3;
         for (uint32_t i = 0; i < 3 * BufferUploadState::chore_draws; ++i) {
            waits.read(500, 600);
            if (!waits.chore()) continue;
            require(waits.chore_lack().empty(), "all is there");
            if (i > BufferUploadState::chore_draws) gpu.through = through; // Some of them come too early.
            waits.release(gpu);
            waits.settle();
         }
         require(waits.settled() == (through >= 2), "following ends once the GPU is through with 1 and 2");
         waits.locked(true, false, gpu);
         waits.unlocked(0, 1024);
         require(busy(waits, 0, 100) == (through < 1) && busy(waits, 100, 200) == (through < 2) && busy(waits, 200, 1024) == (through < 1),
            "what unfinished draws from before the last lock read is still in use");
      }
      // The meshes of a level: every one is uploaded once, in any order, and
      // only those are in use which have been drawn.
      BufferUploadState crowd;
      constexpr uint32_t meshes = 400, bytes = 100;
      crowd.created(meshes * bytes);
      gpu = {1, 0};
      crowd.locked(false, true, gpu);
      crowd.unlocked(0, meshes * bytes);
      crowd.replaced();
      const auto mesh = [](uint32_t i) { return i * 147 % meshes * bytes; };
      for (uint32_t i = 0; i < meshes; i += 2) {
         const auto lack = crowd.lacks(mesh(i), mesh(i) + bytes);
         require(lack.first == mesh(i) && lack.end == lack.first + bytes && !lack.gaps, "nobody has uploaded it before");
         crowd.uploaded(lack);
         crowd.read(mesh(i), mesh(i) + bytes);
         for (uint32_t j = 0; j < meshes; j += 7) require(current(crowd, mesh(j), mesh(j) + bytes) == (j <= i && !(j & 1)), "and not again");
      }
      crowd.locked(false, false, gpu);
      crowd.unlocked(0, meshes * bytes);
      for (uint32_t i = 0; i < meshes; ++i) require(busy(crowd, mesh(i), mesh(i) + bytes) == !(i & 1), "drawn before the lock or not");
      gpu.through = 1;
      require(crowd.release(gpu) && !busy(crowd, 0, meshes * bytes), "until the GPU is through");
      // Copies count against new storage as long as the same draws are in the way.
      BufferUploadState copies;
      constexpr uint32_t size = 8000, worth = size - 100 - BufferUploadState::copy_cost;
      copies.created(size);
      gpu = {1, 0};
      for (uint32_t round = 0; round < 20; ++round) {
         copies.read(0, size);
         copies.written(0, 100, gpu);
         for (int i = 0; i < 20; ++i)
            require(busy(copies, 0, 100) && copies.prefer_copy(worth) && !copies.prefer_copy(worth + 1), "asking costs nothing");
         copies.copied(600);
         constexpr uint32_t left = worth - 600 - BufferUploadState::copy_cost;
         require(!copies.release(gpu) && copies.prefer_copy(left) && !copies.prefer_copy(left + 1), "but copies add up");
         gpu.through = gpu.reads++;
         require(copies.release(gpu) && !busy(copies, 0, 100), "now they are not in the way");
         uploaded(copies, 0, 100);
      }
      // What the application writes again before each draw is worth nothing to
      // the next one. Of the storage it finds at first nobody knows that.
      BufferUploadState ring;
      constexpr uint32_t part = 1000, parts = 64, some = 62 * part - BufferUploadState::copy_cost;
      ring.created(part * parts);
      gpu = {1, 1};
      for (uint32_t i = 0; i < 5 * parts; ++i) {
         const uint32_t first = i % parts * part;
         ring.written(first, part, gpu);
         if (!i) require(ring.release(gpu), "the draws from before are made");
         gpu.reads = 2; // These are not.
         const bool again = i >= parts && !(i % parts);
         require(busy(ring, first, first + part) == again, "in use is what has been drawn from this storage");
         if (again) {
            require(ring.prefer_copy(part) == (i == parts), "only the first one may be worth something");
            ring.replaced();
         }
         uploaded(ring, first, first + part);
         ring.read(first, first + part);
      }
      ring.written(0, 2 * part, gpu);
      require(busy(ring, 0, part) && !ring.prefer_copy(1), "as before");
      for (uint32_t i = 0; i < 2 * parts; ++i) ring.read(20 * part, 21 * part);
      require(ring.prefer_copy(some) && !ring.prefer_copy(some + 1), "now others draw from it, but it is not worth more than it holds");
      // The same once more, after nobody has counted for a while.
      gpu.through = 2;
      require(ring.release(gpu), "all of them are made");
      uploaded(ring, 0, 2 * part);
      ring.settle();
      require(ring.settled(), "it has all");
      ring.written(0, 2 * part, gpu);
      require(ring.prefer_copy(some) && !ring.prefer_copy(some + 1), "again it may be worth all it holds");
   }
   require(resident_vertex_range(256, 16, 32) && resident_vertex_range(256, 0, 0), "direct padded/zero stride bindings");
   require(resident_vertex_range(4096, 2048, 4), "native stride boundary");
   require(!resident_vertex_range(0, 12, 0) && !resident_vertex_range(UINT32_MAX, 12, 0), "signed update-box size boundary");
   require(!resident_vertex_range(256, 12, 256) && !resident_vertex_range(256, 12, UINT64_MAX), "resident offset bounds");
   require(!resident_vertex_range(256, 2052, 0) && !resident_vertex_range(256, 14, 0), "wide/unaligned strides retain snapshot");
   require(!resident_vertex_range(256, 12, 1), "unaligned binding retains snapshot");
   require(resident_index_range(10, 2, 4) && resident_index_range(20, 4, 8), "16/32-bit index byte offsets");
   require(!resident_index_range(10, 2, 3) && !resident_index_range(20, 4, 6), "unaligned index snapshots");
   require(!resident_index_range(0, 2, 0) && !resident_index_range(UINT32_MAX, 2, 0), "index signed-box size bounds");
   require(!resident_index_range(10, 2, 10) && !resident_index_range(10, 2, UINT64_MAX), "index offset bounds");
   require(!resident_index_range(10, 0, 0) && !resident_index_range(10, 3, 0), "invalid index size never divides");
   require(index_strip_cut(UINT16_MAX, 2) && !index_strip_cut(UINT16_MAX, 4) && index_strip_cut(UINT32_MAX, 4),
      "D3D10 strip-cut values must not silently change D3D9 topology");
   const uint32_t strip32[]{UINT32_MAX-3, UINT32_MAX-1, UINT32_MAX, UINT32_MAX-2};
   const auto scan = [&](const IndexWindow &window) {
      return check_index_window(index_bounds(reinterpret_cast<const uint8_t *>(strip32), window.count, window.size), window);
   };
   IndexWindow window{4,4,UINT32_MAX-3,4,true};
   auto high = scan(window);
   require(high.valid && high.stripCut, "full-width strip marker selects the gather path in a representable window");
   require(high.bounds.low == UINT32_MAX-3 && high.bounds.high == UINT32_MAX, "bounds of a scanned window");
   window.triangleStrip = false;
   high = scan(window);
   require(high.valid && !high.stripCut, "full-width list marker remains an ordinary vertex");
   window.minimum = 0; window.vertices = 0x100000; window.triangleStrip = true;
   require(!scan(window).valid, "published 20-bit vertex window rejects out-of-range 32-bit indices");
   // Vector and scalar paths, both sizes, every alignment, against a plain loop.
   std::vector<uint8_t> bytes(4 * 700 + 16);
   uint32_t seed = 7;
   for (uint32_t size : {2u, 4u})
      for (uint32_t count : {1u, 2u, 7u, 8u, 31u, 255u, 256u, 257u, 700u})
         for (uint32_t skew = 0; skew < 4; ++skew) {
            IndexBounds reference;
            for (uint32_t i = 0; i < count; ++i) {
               seed = seed * 1664525u + 1013904223u;
               const uint32_t value = 100 + (seed >> 8) % 900;
               std::memcpy(bytes.data() + skew + i * size, &value, size);
               reference = {std::min(reference.low, value), std::max(reference.high, value)};
            }
            const auto bounds = index_bounds(bytes.data() + skew, count, size);
            require(bounds.low == reference.low && bounds.high == reference.high, "index bounds");
            std::vector<uint8_t> copy(count * size + 1, 0x5a);
            const IndexWindow exact{count, size, reference.low, reference.high - reference.low + 1, false};
            const auto copied = copy_index_window(copy.data(), bytes.data() + skew, exact);
            require(copied.valid && copied.bounds.low == reference.low && copied.bounds.high == reference.high, "copied bounds");
            require(!std::memcmp(copy.data(), bytes.data() + skew, count * size) && copy.back() == 0x5a, "exact index copy");
            for (const IndexWindow narrow : {IndexWindow{count, size, reference.low + 1, UINT32_MAX - reference.low - 1, false},
                                             IndexWindow{count, size, 0, reference.high, false}})
               require(!copy_index_window(copy.data(), bytes.data() + skew, narrow).valid, "one index outside the window");
         }
   IndexBoundsCache cache;
   const auto known = [&](uint64_t version, uint32_t start, uint32_t count) {
      const auto *bounds = cache.find({version, start, count});
      return bounds && bounds->low == start && bounds->high == start + count;
   };
   require(!cache.find({0, 0, 3}), "nothing is known at first");
   for (uint64_t version : {0u, 1u}) {
      for (uint32_t i = 0; i < 12; ++i) {
         cache.store({version, i * 6, 3}, {i * 6, i * 6 + 3}, 65536);
         require(known(version, i * 6, 3) && !cache.find({version, i * 6, 6}) && !cache.find({version + 1, i * 6, 3}),
            "windows match in contents, place and length");
      }
      uint32_t kept = 0;
      for (uint32_t i = 0; i < 12; ++i) kept += known(version, i * 6, 3);
      require(kept >= 10, "the windows of several meshes are kept together");
   }
   for (uint32_t minimum : {0u, 1u, 65535u})
      for (uint32_t vertices : {0u, 1u, 2u, 65536u})
         for (uint32_t value : {0u, 1u, 65534u, 65535u, UINT32_MAX}) {
            const bool reference = uint64_t(value) >= minimum && uint64_t(value) < uint64_t(minimum) + vertices;
            require(index_in_range(value, minimum, vertices) == reference, "index subtraction bounds match wide reference");
         }
}

void sampler_controls() {
   require(shader_sampler_type(0) == 0 && shader_sampler_type(1) == 2 && shader_sampler_type(2) == 1,
      "sampler state type maps 2D/cube/volume to compiler ABI 0/2/1");
   for (uint32_t i = 0; i < legacy_sampler_count; ++i) {
      const uint32_t ddi = i < pixel_sampler_count ? i : ddi_vertex_sampler_first + i - pixel_sampler_count;
      require(legacy_sampler_index(ddi) == i, "canonical DDI pixel/vertex sampler encoding");
      if (i >= pixel_sampler_count)
         require(legacy_sampler_index(api_vertex_sampler_first + i - pixel_sampler_count) == i, "API vertex alias matches DDI slot");
   }
   for (uint32_t dmap : {16u, 256u})
      require(legacy_displacement_sampler(dmap) && legacy_sampler_index(dmap) == legacy_sampler_count,
         "neither displacement sampler aliases VS0");
   for (uint32_t invalid : {21u, 255u, 261u, UINT32_MAX})
      require(!legacy_displacement_sampler(invalid) && legacy_sampler_index(invalid) == legacy_sampler_count,
         "invalid API/DDI sampler number rejected");
   require(legacy_sampler_count == 20 && shader_sampler_base(ShaderStage::Pixel) == 0 &&
      shader_sampler_base(ShaderStage::Vertex) == 16, "independent pixel/vertex sampler namespaces");
   for (auto stage : {ShaderStage::Vertex, ShaderStage::Pixel}) {
      uint32_t allSrv[4]{}, mixedSrv[4]{}, unused[4]{};
      require(shader_native_bindings(stage, shader_sampler_mask(stage), unused), "unused declarations need no image");
      const uint32_t count = shader_sampler_count(stage);
      for (uint32_t i = 0; i < count; ++i) {
         uint32_t srv[4]{};
         const uint32_t slot = shader_texture_slot(i, 0);
         srv[slot / 32] = 1u << (slot % 32);
         allSrv[slot / 32] |= srv[slot / 32];
         require(shader_native_bindings(stage, 1u << i, srv), "every stage-valid 2D sampler accepted");
         require(shader_texture_dimension(i, srv) == 0 && shader_texture_dimension(i, unused) == 3,
            "2D and unused reflection remain distinct");
         const uint32_t mixedSlot = shader_texture_slot(i, i % 3);
         mixedSrv[mixedSlot / 32] |= 1u << (mixedSlot % 32);
         require(!shader_native_bindings(stage, 0, srv), "orphan SRV rejected");
         for (uint32_t dimension : {1u, 2u}) {
            uint32_t other[4]{};
            const auto index = shader_texture_slot(i, dimension);
            other[index / 32] = 1u << (index % 32);
            require(shader_native_bindings(stage, 1u << i, other), "static cube/volume accepted at every slot");
            require(shader_texture_dimension(i, other) == dimension, "actual immutable dimension lookup");
            other[slot / 32] |= 1u << (slot % 32);
            require(!shader_native_bindings(stage, 1u << i, other), "dynamic/multiple dimensions rejected");
         }
         for (uint32_t bits : {3u, 5u, 6u, 7u}) {
            const uint64_t mask = uint64_t(bits) << slot;
            const uint32_t bad[4]{uint32_t(mask), uint32_t(mask >> 32), 0, 0};
            require(!shader_native_bindings(stage, 1u << i, bad), "all multi-dimension masks rejected");
            require(shader_native_bindings(stage, 1u << i, bad, true) == (stage == ShaderStage::Pixel && bits == 7),
               "only a complete pixel dynamic trio is accepted; partial and vertex trios remain invalid");
            require(shader_texture_dimension(i, bad) == (bits == 7 ? dynamic_texture_dimension : 3),
               "dynamic and invalid partial dimensions remain distinct");
         }
      }
      require(shader_native_bindings(stage, shader_sampler_mask(stage), allSrv), "all stage samplers simultaneously fit");
      require(shader_native_bindings(stage, shader_sampler_mask(stage), mixedSrv), "mixed static 2D/cube/volume slots fit");
      require(!shader_native_bindings(stage, 1u << count, allSrv), "stage sampler overflow rejected");
      allSrv[3] = 1;
      require(!shader_native_bindings(stage, shader_sampler_mask(stage), allSrv), "unmapped high SRV rejected");
   }
}

void sampler_state_controls() {
   const auto bits = [](float value) {
      uint32_t result;
      std::memcpy(&result, &value, sizeof(result));
      return result;
   };
   for (uint32_t value = 0; value < 10; ++value) {
      require(sampler_address_valid(value) == (value >= 1 && value <= 5), "all D3D9 address modes and invalid values");
      require(sampler_filter_valid(value, false) == (value >= 1 && value <= 3), "independent min/mag filter validation");
      require(sampler_filter_valid(value, true) == (value <= 2), "mip NONE/POINT/LINEAR, never anisotropic/quad");
   }
   require(!sampler_address_valid(UINT32_MAX) && !sampler_filter_valid(UINT32_MAX, false), "invalid wide sampler enum");
   for (uint32_t value : {0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7f800001u, 0xffffffffu})
      require(!sampler_bias_valid(value), "infinite/quiet/signalling NaN LOD bias rejected before state mutation");
   for (float value : {0.f, -0.f, 2.f, -2.f, 100.f, -100.f, std::numeric_limits<float>::max()})
      require(sampler_bias_valid(bits(value)) && sampler_float(bits(value)) == value, "finite DWORD float bias round trip");

   // Execute the actual common CreateSampler decoder. Every public low-bit
   // filter/reduction combination and TEXT_1BIT bit retain the old behavior.
   for (uint32_t high : {0u, 0x80000000u})
      for (uint32_t value = 0; value < 512; ++value) {
         const auto d = tgd3d::sampler_filter(high | value);
         const bool a = (value & 0x40) != 0;
         require(d.anisotropic == a && d.comparison == bool(value & 0x80), "public aniso/comparison decode unchanged");
         require(d.minLinear == (a || bool(value & 0x10)), "public min filter decode unchanged");
         require(d.magLinear == (a || bool(value & 4)), "public mag filter decode unchanged");
         require(d.mipLinear == (a || bool(value & 1)), "public mip filter decode unchanged");
      }
   for (uint32_t min = 1; min <= 3; ++min)
      for (uint32_t mag = 1; mag <= 3; ++mag)
         for (uint32_t mip = 0; mip <= 2; ++mip) {
            SamplerParameters p;
            p.minFilter = min;
            p.magFilter = mag;
            p.mipFilter = mip;
            p.maxAnisotropy = 8;
            const auto d = p.description(16, 16);
            const auto f = tgd3d::sampler_filter(d.filter);
            const bool a = min == 3 || mag == 3;
            require(f.minLinear == (min >= 2) && f.magLinear == (mag >= 2) && f.mipLinear == (mip == 2),
               "D3D9 anisotropy preserves independent point/linear/NONE axes");
            require(f.anisotropic == a && !f.comparison && d.maxAnisotropy == (a ? 8u : 1u), "effective anisotropy and no comparison");
            require(bool(d.filter & tgd3d::sampler_independent_filter_bit) == a, "private independent flag used only for legacy anisotropy");
            require(d.minLOD == 0 && d.maxLOD == (mip ? std::numeric_limits<float>::max() : 0), "no-mip clamps versus mip chain");
            auto cube = p.description(16, 16, true);
            require((cube.filter & tgd3d::sampler_non_seamless_cube_bit) &&
                    !(d.filter & tgd3d::sampler_non_seamless_cube_bit), "legacy cube mode is explicit");
            const auto cf = tgd3d::sampler_filter(cube.filter);
            require(cf.minLinear == f.minLinear && cf.magLinear == f.magLinear && cf.mipLinear == f.mipLinear &&
                    cf.anisotropic == f.anisotropic && cf.comparison == f.comparison, "cube edge mode preserves filter axes");
            cube.filter &= ~tgd3d::sampler_non_seamless_cube_bit;
            require(cube == d, "cube edge mode preserves all other effective sampler fields");
         }
   SamplerParameters p;
   const auto initial = p.description(16, 16);
   require(initial.filter == 0 && initial.addressU == 1 && initial.addressV == 1 && initial.addressW == 1 &&
      initial.maxAnisotropy == 1 && initial.bias == 0 && initial.minLOD == 0 && initial.maxLOD == 0 &&
      initial.border == std::array<float, 4>{}, "native sampler defaults");
   p.maxAnisotropy = 8;
   p.borderColor = 0x80402010;
   p.srgb = true;
   require(p.description(16, 16) == initial, "inactive anisotropy/border and sRGB view do not rebuild sampler");
   p.lodBias = bits(-0.f);
   require(p.description(16, 16) == initial, "signed zero bias is same effective sampler");
   for (uint32_t axis = 0; axis < 3; ++axis) {
      SamplerParameters color = p;
      (axis == 0 ? color.addressU : axis == 1 ? color.addressV : color.addressW) = 4;
      const auto d = color.description(16, 16);
      require(d.border == std::array<float, 4>{64.f / 255, 32.f / 255, 16.f / 255, 128.f / 255}, "ARGB border to normalized RGBA on any axis");
      require(d != initial, "active border is part of actual sampler identity");
   }
   p.minFilter = 3;
   p.maxMip = 3;
   p.lodBias = bits(20.f);
   auto d = p.description(4, 16);
   require(d.maxAnisotropy == 4 && d.bias == 16 && d.minLOD == 0 && d.maxLOD == 0, "physical aniso/bias limits and disabled mip chain");
   for (uint32_t level : {0u, 1u, 2u, 3u, UINT32_MAX}) {
      auto noMip = p;
      noMip.maxMip = level;
      require(noMip.description(4, 16) == d, "NONE ignores MAXMIPLEVEL without changing the effective sampler");
   }
   p.lodBias = bits(30.f);
   require(p.description(4, 16) == d, "different raw clamped bias retains sampler identity");
   p.lodBias = bits(-20.f);
   require(p.description(4, 16).bias == -16, "negative bias clamp");
   p.mipFilter = 1;
   require(p.description(4, 16).minLOD == 3 && p.description(4, 16).maxLOD == std::numeric_limits<float>::max(),
      "point mip re-enables the chain with the retained MAXMIPLEVEL");
   require(p.description(0, 0).maxAnisotropy == 1 && p.description(0, 0).bias == 0, "unit anisotropy lower bound even in zero-cap fixture");
}

void texture_layout_controls() {
   for (uint32_t levels = 1; levels <= 32; ++levels) {
      require(texture_subresource_count(levels, false) == levels, "2D subresource count preserved");
      require(texture_subresource_count(levels, true) == 6 * levels, "all six face mip chains counted");
   }
   for (uint32_t invalid : {0u, 33u, UINT32_MAX})
      require(!texture_subresource_count(invalid, true), "invalid levels rejected before multiplication");
   for (uint32_t size : {1u, 2u, 3u, 4u, 7u, 16384u}) {
      uint32_t maximum = 1;
      while ((size >> maximum) && maximum < 31) ++maximum;
      for (uint32_t levels = 1; levels <= maximum; ++levels) {
         const auto count = texture_subresource_count(levels, true);
         require(texture_shape_valid(size, size, levels, count, true, 16384), "square partial/full NPOT cube chain accepted");
         require(!texture_shape_valid(size, size, levels, count - 1, true, 16384) &&
                 !texture_shape_valid(size, size, levels, count + 1, true, 16384), "incomplete/extra cube faces rejected");
         require(!texture_shape_valid(size, size, levels, count, true, size - 1), "device limit checked");
      }
      require(!texture_shape_valid(size, size, maximum + 1, 6 * (maximum + 1), true, 16384), "excess mip levels rejected");
   }
   require(!texture_shape_valid(4, 2, 2, 12, true, 16384), "nonsquare cube rejected");
   require(texture_shape_valid(4, 2, 2, 2, false, 16384), "nonsquare 2D remains valid");
   require(!texture_shape_valid(0, 4, 1, 6, true, 16384) &&
           !texture_shape_valid(4, 0, 1, 6, true, 16384), "empty dimensions rejected");
   require(!texture_shape_valid(UINT32_MAX, UINT32_MAX, 32, 192, true, UINT32_MAX), "row byte overflow rejected");
   require(!texture_shape_valid(1, UINT32_MAX, 32, 32, false, UINT32_MAX), "signed rectangle height checked");
   require(!texture_shape_valid(4, 4, UINT32_MAX, 0, true, 16384), "invalid level count cannot alias empty storage");
}

void texture_block_controls()
{
   require(texture_blocks(1, 4) == 1 && texture_blocks(4, 4) == 1 && texture_blocks(5, 4) == 2 &&
      texture_blocks(UINT32_MAX, 4) == 1073741824u, "encoded rows include mip tails without addition overflow");
   require(texture_region_valid(4, 0, 12, 8, 12, 8, 4), "aligned compressed region");
   require(texture_region_valid(0, 0, 3, 2, 3, 2, 4), "full sub-block mip tail");
   require(texture_region_valid(4, 0, 6, 4, 6, 4, 4), "right-edge partial encoded block");
   require(!texture_region_valid(1, 0, 4, 4, 8, 8, 4) && !texture_region_valid(0, 1, 4, 4, 8, 8, 4) &&
      !texture_region_valid(0, 0, 6, 4, 8, 8, 4) && !texture_region_valid(0, 0, 4, 6, 8, 8, 4), "interior partial blocks rejected");
   require(!texture_region_valid(0, 0, 0, 4, 8, 8, 4) && !texture_region_valid(0, 0, 12, 4, 8, 8, 4), "empty/out-of-range compressed region");
   uint32_t sx = 2, sy = 0, dx = 2, dy = 0, width = 4, height = 4;
   require(texture_align_copy(6, 4, 6, 4, 4, sx, sy, dx, dy, width, height) &&
      sx == 0 && dx == 0 && width == 6 && height == 4, "scaled NPOT dirty region expands to matching blocks");
   sx = dx = 1; sy = dy = 1; width = 2; height = 1;
   require(texture_align_copy(3, 2, 3, 2, 4, sx, sy, dx, dy, width, height) &&
      !sx && !sy && !dx && !dy && width == 3 && height == 2, "dirty tail covers its one physical block");
   sx = 2; sy = dx = dy = 0; width = height = 4;
   require(!texture_align_copy(8, 8, 8, 8, 4, sx, sy, dx, dy, width, height), "unaligned translated encoded texels cannot be silently relocated");
   sx = 4; dx = 8; sy = dy = 0; width = height = 4;
   require(texture_align_copy(16, 8, 16, 8, 4, sx, sy, dx, dy, width, height) &&
      sx == 4 && dx == 8 && width == 4 && height == 4, "aligned block translation preserved");
   sx = dx = UINT32_MAX - 7; sy = dy = 0; width = 7; height = 1;
   require(texture_align_copy(UINT32_MAX, 1, UINT32_MAX, 1, 4, sx, sy, dx, dy, width, height) &&
      width == 7 && sx == UINT32_MAX - 7, "large last block rounds without uint32 wrap");
   sx = 1; dx = 3; sy = dy = 0; width = 2; height = 1;
   require(texture_align_copy(5, 2, 5, 2, 1, sx, sy, dx, dy, width, height) &&
      sx == 1 && dx == 3 && width == 2, "uncompressed copy remains texel exact");
}

void texture_volume_controls() {
   require(texture_shape_valid(1, 1, 4, 4, false, 2048, 8), "depth determines legal volume mip count");
   require(texture_shape_valid(7, 3, 3, 3, false, 2048, 5), "NPOT volume chain is not a mip array of slices");
   require(!texture_shape_valid(7, 3, 4, 4, false, 2048, 5), "excess volume mips rejected");
   require(!texture_shape_valid(4, 4, 3, 18, true, 2048, 4), "cube and volume dimensions cannot mix");
   require(!texture_shape_valid(4, 4, 3, 3, false, 2048, 0) &&
           !texture_shape_valid(4, 4, 3, 3, false, 2048, 2049), "empty/out-of-limit depth rejected");
   require(!texture_shape_valid(1, 1, 32, 32, false, UINT32_MAX, UINT32_MAX), "signed box depth bounded");
   // Independent small-address arithmetic covers padded rows and slice gaps,
   // exact last texel, one-too-short pitch and modeled x86 pointer wrapping.
   for (uint32_t bytes : {4u, 8u})
      for (uint32_t rows : {1u, 2u, 3u})
         for (uint32_t slices : {1u, 2u, 3u})
            for (uint32_t rowPitch : {bytes - 1, bytes, bytes + 4}) {
               const uint32_t rowSpan = (rows - 1) * rowPitch + bytes;
               for (uint32_t slicePitch : {0u, rowSpan - 1, rowSpan, rowSpan + 8})
                  for (uint64_t address : {uint64_t(0x1000), uint64_t(UINT32_MAX) - 31}) {
                     const uint64_t last = address + uint64_t(slices - 1) * slicePitch + rowSpan - 1;
                     const bool valid = rowPitch >= bytes && (slices == 1 || slicePitch >= rowSpan) && last <= UINT32_MAX;
                     require(texture_memory_valid(bytes, rows, slices, rowPitch, slicePitch, address, UINT32_MAX) == valid,
                        "actual production span helper matches independent x86 address oracle");
                  }
            }
   require(texture_memory_valid(8, 2, 2, 16, 24, 0x1000, 0x102f), "last addressed byte, not trailing padding");
   require(!texture_memory_valid(8, 2, 2, 16, 24, 0x1000, 0x102e), "one missing byte rejected");
   require(texture_memory_valid(4, 1, 1, 4, 0, UINT64_MAX - 3, UINT64_MAX), "exact 64-bit last byte accepted");
   require(!texture_memory_valid(4, 1, 1, 4, 0, UINT64_MAX - 2, UINT64_MAX), "64-bit pointer wrap rejected");
   require(texture_memory_valid(4, 1, 2, 4, 4, UINT64_MAX - 7, UINT64_MAX), "exact 64-bit last slice accepted");
   require(!texture_memory_valid(4, 1, 2, 4, 4, UINT64_MAX - 6, UINT64_MAX), "64-bit slice wrap rejected");
   require(!texture_memory_valid(4, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 1, UINT64_MAX), "huge row/slice products cannot wrap");
   require(!texture_memory_valid(0, 1, 1, 4, 4, 1, UINT64_MAX) &&
           !texture_memory_valid(4, 0, 1, 4, 4, 1, UINT64_MAX) &&
           !texture_memory_valid(4, 1, 0, 4, 4, 1, UINT64_MAX), "empty memory extents rejected");
   require(!texture_memory_valid(4, 1, 1, 4, 0, 0, UINT64_MAX) &&
           !texture_memory_valid(4, 1, 1, 4, 0, uint64_t(UINT32_MAX) + 1, UINT32_MAX), "null/out-of-model pointer rejected");
}

void link_controls(const char *out) {
   auto vs = snapshot(fixture("vs_3_0_custom"));
   auto ps = snapshot(fixture("ps_3_0_custom"));
   auto vs2 = snapshot(fixture("vs_3_0_custom_reordered"));
   const auto ordered = snapshot(fixture("vs_3_0_input_order"))->reflection();
   require(ordered && ordered->attributeCount == 2, "vertex input semantic metadata");
   for (const auto &input : {ordered->attributes[0], ordered->attributes[1]})
      require((input.usage == 10 && input.location == 0) || (input.usage == 0 && input.location == 1),
         "vertex declaration links semantic to actual location, not v-register index");
   const auto producer = vs->reflection(); // Covers lazy metadata after a cache shortcut.
   const auto producer2 = vs2->reflection();
   require(bool(producer) && bool(producer2), "producer interfaces");
   require(vs->reflection() == producer && producer->outputIdentity == shader_link_identity(*producer->outputs),
      "stable cached full output identity avoids serialization on each draw");
   auto linked = ShaderSource::link_pixel(ps, producer->outputs);
   auto linked2 = ShaderSource::link_pixel(ps, producer2->outputs);
   require(bool(linked) && bool(linked2) && linked->code().data() == ps->code().data(), "links share immutable tokens");
   require(linked->identity() != ps->identity() && linked->identity() != linked2->identity(), "semantic source identity");
   const auto inputs = linked->reflection();
   const auto inputs2 = linked2->reflection();
   require(bool(inputs) && bool(inputs2), "linked interfaces");
   for (const char *name : {"tangent", "binormal"}) {
      const auto semantic = ir::IoSemantic{name, 0};
      const auto a = producer->outputs->getLocationForSemantic(semantic);
      const auto b = inputs->inputs->getLocationForSemantic(semantic);
      const auto c = producer2->outputs->getLocationForSemantic(semantic);
      const auto d = inputs2->inputs->getLocationForSemantic(semantic);
      require(a && b && c && d && a->getLocationIndex() == b->getLocationIndex() &&
         c->getLocationIndex() == d->getLocationIndex() && a->getLocationIndex() != c->getLocationIndex(),
         "semantic linking is independent of declaration order");
   }
   require(!snapshot(fixture("vs_1_1"))->explicit_vertex_inputs() &&
      snapshot(fixture("vs_1_1_declared"))->explicit_vertex_inputs(), "implicit VS1 register semantics are not guessed at draw time");
   require(ShaderSource::link_pixel(linked, producer2->outputs)->identity() == linked2->identity(), "relink canonicalizes the base snapshot");
   require(!ShaderSource::link_pixel(vs, producer->outputs), "pixel-only link specialization");
   auto missing = ShaderSource::link_pixel(ps, std::make_shared<const ir::IoMap>());
   require(missing && missing->reflection()->inputs->getCount() == 0, "absent producer semantics lower to zero, not undefined locations");
   Fixture a = fixture("ps_3_0_custom"), b = a, c = a;
   a.name = "ps_3_0_linked"; b.name = "ps_3_0_linked_reordered"; c.name = "ps_3_0_linked_missing";
   compile_fixture(a, out, linked);
   compile_fixture(b, out, linked2);
   compile_fixture(c, out, missing);
   const auto texProducer = snapshot(fixture("vs_2_0_texcoord"))->reflection();
   const auto texSource = snapshot(fixture("ps_2_0_texture_modulate"));
   require(texProducer && texProducer->outputs, "native textured vertex interface");
   const auto texLinked = ShaderSource::link_pixel(texSource, texProducer->outputs);
   require(bool(texLinked), "native 2D texture stage links");
   const auto texInterface = texLinked->reflection();
   require(texInterface && texInterface->inputs, "native textured pixel interface");
   const auto produced = texProducer->outputs->getLocationForSemantic({"texcoord", 0});
   const auto consumed = texInterface->inputs->getLocationForSemantic({"texcoord", 0});
   require(produced && consumed && produced->getLocationIndex() == consumed->getLocationIndex(),
      "SM2 texture coordinates remain a real linked varying");
   require(texInterface->bufferBytes[uint32_t(ShaderBuffer::Sampler)] == 16 * 7 * 4 &&
      texInterface->bufferBytes[uint32_t(ShaderBuffer::Float)] == 224 * 16,
      "texture sampler U32 state and pixel float constants use separate ABI banks");
   Fixture tex = fixture("ps_2_0_texture_modulate");
   tex.name = "ps_2_0_texture_linked_modulate";
   compile_fixture(tex, out, texLinked);
   const auto vertexSampled = snapshot(fixture("vs_3_0_sampler3"))->reflection();
   require(vertexSampled && vertexSampled->outputs, "vertex sampling producer interface");
   const auto pixelSampled = ShaderSource::link_pixel(snapshot(fixture("ps_3_0_sampler15")), vertexSampled->outputs);
   require(bool(pixelSampled), "vertex-to-pixel sampling link");
   Fixture high = fixture("ps_3_0_sampler15");
   high.name = "ps_3_0_sampler15_linked";
   compile_fixture(high, out, pixelSampled);
   const auto cubeProducer = snapshot(fixture("vs_3_0_cube_sampler3"))->reflection();
   require(cubeProducer && cubeProducer->outputs, "cube vertex sampling producer interface");
   Fixture cube = fixture("ps_3_0_cube_sampler15");
   cube.name = "ps_3_0_cube_sampler15_linked";
   auto cubeLinked = ShaderSource::link_pixel(snapshot(cube), cubeProducer->outputs);
   require(bool(cubeLinked), "cube VS to cube PS semantic link");
   compile_fixture(cube, out, cubeLinked);
   const auto volumeProducer = snapshot(fixture("vs_3_0_volume_sampler3"))->reflection();
   require(volumeProducer && volumeProducer->outputs, "volume vertex sampling producer interface");
   Fixture volume = fixture("ps_3_0_volume_sampler15");
   volume.name = "ps_3_0_volume_sampler15_linked";
   auto volumeLinked = ShaderSource::link_pixel(snapshot(volume), volumeProducer->outputs);
   require(bool(volumeLinked), "volume VS to volume PS semantic link");
   compile_fixture(volume, out, volumeLinked);
}

// What a pixel shader becomes behind a vertex shader which writes `outputs`.
std::vector<uint32_t> linked_code(const std::shared_ptr<const ShaderSource> &pixel, const std::shared_ptr<const ir::IoMap> &outputs) {
   const auto module = ShaderSource::link_pixel(pixel, outputs)->convert();
   require(bool(module), "linked module");
   ir::legalizeIr(*module, {});
   Mapping mapping;
   spirv::SpirvBuilder::Options options{};
   options.floatControls2 = false;
   spirv::SpirvBuilder builder(*module, mapping, options);
   builder.buildSpirvBinary();
   return builder.getSpirvBinary();
}

// Which pixel shaders are drawn as they were created.
void takeover_controls() {
   const auto map = [](std::initializer_list<std::pair<ir::IoLocation, ir::IoSemantic>> entries) {
      auto result = std::make_shared<ir::IoMap>();
      for (const auto &entry : entries) result->add(entry.first, entry.second);
      return result;
   };
   const auto place = [](uint32_t location, uint32_t mask) { return ir::IoLocation(ir::IoEntryType::ePerVertex, location, mask); };
   ShaderInterface pixel, vertex;
   const auto takes = [&](const std::shared_ptr<const ir::IoMap> &inputs, const std::shared_ptr<const ir::IoMap> &outputs) {
      pixel.inputs = inputs; vertex.outputs = outputs;
      return pixel_takes_over(pixel, vertex);
   };
   const ir::IoLocation position(ir::BuiltIn::ePosition, 15), face(ir::BuiltIn::eIsFrontFace, 1), planes(ir::BuiltIn::eClipDistance, 63);
   const auto inputs = map({{place(3, 7), {"texcoord", 1}}, {place(0, 15), {"color", 0}}, {position, {}}, {face, {}}});
   require(takes(inputs, map({{place(3, 7), {"texcoord", 1}}, {place(0, 15), {"color", 0}}, {position, {"position", 0}}})),
      "exactly what is read");
   require(takes(inputs, map({{place(0, 15), {"COLOR", 0}}, {place(1, 15), {"color", 1}}, {place(3, 15), {"TexCoord", 1}}, {planes, {}}})),
      "more registers, more components, position not among them");
   require(!takes(inputs, map({{place(3, 3), {"texcoord", 1}}, {place(0, 15), {"color", 0}}})), "a component is not written");
   require(!takes(inputs, map({{place(0, 15), {"color", 0}}})) && !takes(inputs, map({{place(3, 7), {"texcoord", 1}}})) &&
      !takes(inputs, map({})), "a register is not written");
   require(!takes(inputs, map({{place(3, 7), {"texcoord", 2}}, {place(0, 15), {"color", 0}}})) &&
      !takes(inputs, map({{place(3, 7), {"tangent", 1}}, {place(0, 15), {"color", 0}}})), "something else at the same place");
   require(!takes(inputs, map({{place(4, 7), {"texcoord", 1}}, {place(0, 15), {"color", 0}}})) &&
      !takes(inputs, map({{place(3, 7), {"color", 0}}, {place(0, 15), {"texcoord", 1}}})), "the same at another place");
   require(!takes(map({{place(3, 6), {"texcoord", 1}}}), map({{place(3, 15), {"texcoord", 1}}})),
      "Vulkan matches variables which begin at the same component");
   require(takes(map({{place(3, 1), {"fog", 0}}, {place(3, 6), {"texcoord", 1}}}),
      map({{place(3, 14), {"texcoord", 1}}, {place(3, 1), {"fog", 0}}})), "two of them share a register");
   require(takes(map({}), map({})) && takes(map({{face, {}}}), map({})), "nothing of the vertex shader is read");
   require(!takes(nullptr, map({})) && !takes(map({}), nullptr), "an interface is not known");

   // Linking such a shader gives what linking it to its own inputs does: all
   // of them are there and stay where they are.
   uint32_t taken = 0, others = 0;
   for (const auto &p : fixtures) {
      if (p.stage != ShaderStage::Pixel) continue;
      const auto source = snapshot(p);
      const auto created = source->reflection();
      const auto exact = linked_code(source, created->inputs);
      for (const auto &v : fixtures) {
         if (v.stage != ShaderStage::Vertex) continue;
         const auto producer = snapshot(v)->reflection();
         const auto linked = ShaderSource::link_pixel(source, producer->outputs)->reflection();
         require(pixel_takes_over(*linked, *producer), "a linked shader reads only what there is");
         if (!pixel_takes_over(*created, *producer)) { ++others; continue; }
         require(linked_code(source, producer->outputs) == exact, "linking would not change this shader");
         ++taken;
      }
   }
   require(taken > 50 && others > 50, "both kinds of pairs are among them");
}

// What the persistent cache keeps of an interface.
void reflection_controls() {
   const auto map_bytes = [](const std::shared_ptr<const ir::IoMap> &map) { return shader_link_identity(*map); };
   uint32_t places = 0, refused = 0, changed = 0;
   const auto check = [&](const std::shared_ptr<const ShaderSource> &source) {
      const auto original = source->reflection();
      const auto bytes = reflection_bytes(*original);
      const auto read = [&](const std::vector<uint8_t> &data) { return reflection_from_bytes(source->stage(), data.data(), data.size()); };
      const auto again = read(bytes);
      require(!bytes.empty() && again && again->bufferBytes == original->bufferBytes && again->usedBytes == original->usedBytes &&
         again->attributes == original->attributes && again->attributeCount == original->attributeCount &&
         again->outputIdentity == original->outputIdentity && map_bytes(again->inputs) == map_bytes(original->inputs) &&
         map_bytes(again->outputs) == map_bytes(original->outputs), "an interface comes back as it was");
      for (const auto &maps : {std::make_pair(again->inputs, original->inputs), std::make_pair(again->outputs, original->outputs)})
         for (const auto &entry : *maps.second)
            require(maps.first->getLocationForSemantic(maps.second->getSemanticForEntry(entry)) ==
               maps.second->getLocationForSemantic(maps.second->getSemanticForEntry(entry)), "its semantics lead to the same places");
      // Nothing comes back from a part of the bytes, and from others only what gives these.
      for (size_t size = 0; size < bytes.size(); ++size)
         require(!read(std::vector<uint8_t>(bytes.begin(), bytes.begin() + size)), "incomplete bytes");
      for (size_t i = 0; i < bytes.size(); ++i) for (uint32_t change : {0x01u, 0x20u, 0x80u, 0xffu}) {
         auto other = bytes;
         other[i] ^= change;
         const auto result = read(other);
         ++places;
         if (!result) { ++refused; continue; }
         ++changed;
         require(reflection_bytes(*result) == other && result->attributeCount <= result->attributes.size(), "changed bytes give what they say");
         for (uint32_t slot = 0; slot < shader_buffer_count; ++slot)
            require(result->usedBytes[slot] <= result->bufferBytes[slot] && result->bufferBytes[slot] <= 65536, "within the buffers");
         for (uint32_t a = 0; a < result->attributeCount; ++a)
            require(result->attributes[a].usage < 14 && result->attributes[a].location < 16, "within the attributes");
         for (const auto &map : {result->inputs, result->outputs})
            for (const auto &entry : *map) require(entry.getType() <= ir::IoEntryType::eBuiltIn, "a kind of entry which there is");
      }
      return original;
   };
   for (const auto &f : fixtures) check(snapshot(f));
   const auto vertex = snapshot(fixture("vs_3_0_custom"));
   const auto producer = check(vertex);
   for (bool lines : {false, true}) check(ShaderSource::link_pixel(snapshot(fixture("ps_3_0_custom")), producer->outputs, lines));
   check(ShaderSource::line_geometry(vertex));
   require(refused > places / 4 && changed > places / 16, "both kinds of changes are among them");

   // More attributes than a declaration can have.
   ShaderInterface many = *producer;
   auto inputs = std::make_shared<ir::IoMap>();
   for (uint32_t i = 0; i < 17; ++i)
      inputs->add(ir::IoLocation(ir::IoEntryType::ePerVertex, i % 16, 1u << i / 16), {"texcoord", i});
   many.inputs = inputs;
   const auto bytes = reflection_bytes(many);
   require(!bytes.empty() && !reflection_from_bytes(ShaderStage::Vertex, bytes.data(), bytes.size()) &&
      reflection_from_bytes(ShaderStage::Pixel, bytes.data(), bytes.size()), "seventeen attributes");

   // An interface which bytes cannot tell is not kept.
   ShaderInterface none, twice;
   require(reflection_bytes(none).empty(), "an interface without maps");
   require(!reflection_from_bytes(ShaderStage::Vertex, nullptr, 0), "no interface bytes");
   ShaderInterface partial = *producer;
   for (size_t size = 0; size < 12; ++size) {
      partial.outputIdentity.resize(size);
      require(reflection_bytes(partial).empty(), "incomplete output map header");
   }
   // Cacheable varyings must fit the linker's 32 four-component locations.
   const auto cacheable = [](uint32_t place, uint32_t mask) {
      ShaderInterface test;
      auto io = std::make_shared<ir::IoMap>();
      io->add(ir::IoLocation(ir::IoEntryType::ePerVertex, place, mask), {"texcoord", 0});
      test.inputs = test.outputs = io;
      test.outputIdentity = shader_link_identity(*io);
      return !reflection_bytes(test).empty();
   };
   require(cacheable(31, 8) && !cacheable(32, 1) && !cacheable(0, 0) && !cacheable(0, 16),
      "only representable varying locations and components");
   auto map = std::make_shared<ir::IoMap>();
   for (uint32_t mask : {1u, 3u}) map->add(ir::IoLocation(ir::IoEntryType::ePerVertex, 2, mask), {"texcoord", mask});
   twice.inputs = twice.outputs = map;
   twice.outputIdentity = shader_link_identity(*map);
   require(reflection_bytes(twice).empty(), "two entries at the same place");
}

void predicate_controls(const char *out) {
   for (uint32_t major : {2u,3u}) for (auto stage : {ShaderStage::Vertex, ShaderStage::Pixel}) {
      for (uint32_t opcode : {1u,0x28u,0x1au,0x60u}) {
         for (uint32_t component = 0; component < 4; ++component) {
            for (bool negate : {false, true}) {
               const std::string name = std::string(stage == ShaderStage::Vertex ? "vs" : "ps") +
                  "_" + std::to_string(major) + "_0_pred_oracle_" + std::to_string(opcode) + "_" + std::to_string(component) + (negate ? "_not" : "");
               const auto f = predicate_flow(name.c_str(), stage, opcode, component, negate, true, major);
               // SETP has the known vector (true,false,true,false). IF/CALLNZ
               // select 3 when taken; BREAKP retains 2 when taken before MOV.
               const bool taken = (!(component & 1)) != negate;
               const bool wroteThree = opcode == 0x60 ? !taken : taken;
               compile_fixture(f, out, {}, 0, wroteThree ? 0x40400000 : 0x40000000);
               const auto source = snapshot(f);
               require(source->identity().size() == 20 + f.code.size() * 4,
                  "newly accepted predicate sources use the exact bytecode identity; no older successful cache entry exists");
            }
         }
         const auto original = predicate_flow("predicate_invalid", stage, opcode, 0, false, false, major);
         const auto position = std::find(original.code.begin(), original.code.end(), 0xb0001000u);
         require(position != original.code.end(), "flow predicate operand located");
         const auto offset = size_t(position - original.code.begin());
         for (uint32_t invalid : {0xb0e41000u, 0xb0001001u, 0xb1001000u, 0xb0003000u,
                                 0xa0000000u, 0x90000000u, 0xb0005000u}) {
            if (opcode == 1 && invalid == 0xb0e41000u) continue; // Per-component MOV predication permits p0.xyzw.
            auto bad = original;
            bad.code[offset] = invalid;
            ShaderError error;
            require(!ShaderSource::snapshot(bad.code.data(), bad.code.size() * 4, stage, error) &&
               error == ShaderError::Invalid, "bad predicate swizzle/index/modifier/relative/type/reserved bits rejected");
         }
         if (opcode == 0x60) {
            auto bad = original;
            bad.code[offset] = 0xe0e40800; // b0 is legal for IF/CALLNZ, never BREAKP.
            ShaderError error;
            require(!ShaderSource::snapshot(bad.code.data(), bad.code.size() * 4, stage, error), "BREAKP requires p0");
         }
      }
   }
}

void invalid_controls() {
   QuietLog log;
   ShaderError error;
   const auto &f = fixture("vs_3_0");
   require(!ShaderSource::snapshot(nullptr, 8, f.stage, error), "null bytes");
   require(!ShaderSource::snapshot(f.code.data(), max_shader_bytes + 4, f.stage, error), "size budget before copy");
   require(!ShaderSource::snapshot(f.code.data(), f.code.size() * 4 - 1, f.stage, error), "unaligned byte length");
   require(!ShaderSource::snapshot(f.code.data(), f.code.size() * 4, ShaderStage::Pixel, error), "stage mismatch");
   for (const auto &fixture : fixtures) {
      for (size_t bytes = 0; bytes < fixture.code.size() * 4; ++bytes)
         require(!ShaderSource::snapshot(fixture.code.data(), bytes, fixture.stage, error), "all truncated prefixes rejected");
   }
   for (uint32_t mask : {0u, 2u, 4u, 5u, 8u, 9u, 13u}) {
      std::vector<uint32_t> words{0xffff0200};
      for (uint32_t i = 0; i < 4; ++i)
         if (mask & (1u << i)) words.insert(words.end(), {0x02000001, 0x800f0800 | i, 0xa0e40000});
      words.push_back(0xffff);
      require(!ShaderSource::snapshot(words.data(), words.size() * 4, ShaderStage::Pixel, error) &&
              error == ShaderError::Invalid, "SM2 requires contiguous outputs starting at oC0");
   }
   auto reject = [&](std::vector<uint32_t> code) {
      require(!ShaderSource::snapshot(code.data(), code.size() * 4, ShaderStage::Vertex, error), "malformed source rejected");
      require(error == ShaderError::Invalid, "invalid result classified");
   };
   reject({0xfffe0300, 0x7ffffffe, 0xffff}); // oversized comment
   reject({0xfffe0300, 0x0000002b, 0xffff}); // unmatched endif
   reject({0xfffe0202, 0x02000001, 0xc00f0000, 0xa0e40000, 0xffff}); // unknown minor
   reject({0xfffe0201, 0x02000001, 0xc00f0000, 0xa0e40100, 0xffff}); // c256
   reject({0xfffe0201, 0x02000001, 0xc00f0000, 0xb0e40800, 0xffff}); // software constant bank
   reject({0xfffe0200, 0x0200001b, 0xf0e40801, 0xf0e40000, 0x1d, 0xffff}); // aL1
   reject({0xfffe0200, 0x0200001b, 0xf1e40800, 0xf0e40000, 0x1d, 0xffff}); // modified aL
   reject({0xfffe0201, 0x03000001, 0xc00f0000, 0xa0e42000, 0xf0e40800, 0xffff}); // no enclosing LOOP
   reject({0xfffe0201, 0x03000001, 0xc00f0000, 0xa0e42000, 0xf0000800, 0xffff}); // same scalar aL, .xxxx
   reject({0xfffe0201, 0x01000026, 0xf0e40000, 0x03000001, 0xc00f0000, 0xa0e42000, 0xf0000800, 0x27, 0xffff}); // REP has no aL
   reject({0xfffe0201, 0x0200001f, 0x80000005, 0xe00f0000, 0xffff}); // dcl_texcoord o0
   reject({0xfffe0201, 0x0300005f, 0x800f0000, 0xa0e40000, 0xa0e40800, 0xffff}); // texldl r0, c0, s0
   reject({0xfffe0201, 0x0200001f, 0x90000000, 0xa00f0800, 0xffff}); // dcl_2d s0
   reject({0xfffe0201, 0x02000025, 0x80030000, 0xa0000000, 0xffff}); // SM3 single-source sincos
   reject({0xfffe0201, 0x02000001, 0xf00f0800, 0x80e40000, 0xffff}); // mov aL, r0
   reject({0xfffe0101, 0x1b, 0xf0e40800, 0xf0e40000, 0x1d, 0xffff}); // vs_1_1 loop
   const uint32_t ps2Loop[]{0xffff0200, 0x0200001b, 0xf0e40800, 0xf0e40000, 0x1d,
      0x02000001, 0x800f0800, 0xa0e40000, 0xffff};
   require(!ShaderSource::snapshot(ps2Loop, sizeof(ps2Loop), ShaderStage::Pixel, error) &&
           error == ShaderError::Invalid, "ps_2_0 has no LOOP instruction");
   reject({0xfffe0200, 0x0200001b, 0xf0e40800, 0xf0e40000,
      0x03000001, 0xc00f0000, 0xa0e42000, 0xf0550800, 0x1d, 0xffff}); // c[aL.y]
   reject({0xfffe0300, 0x0000002a, 0xffff}); // unmatched else
   reject({0xfffe0300, 0x0000002c, 0xffff}); // break outside loop
   reject({0xfffe0300, 0x01000019, 0xa0e41000, 0xffff}); // missing call label
   reject({0xfffe0300, 0x0100001e, 0xa0e41000, 0x01000019, 0xa0e41000, 0x1c, 0xffff}); // recursion
   reject({0xfffe0300, 0x0200001f, 0x80000000, 0x900f0000,
                       0x0200001f, 0x80000000, 0x900f0000, 0xffff});
   reject({0xfffe0300, 0x02000001, 0xe00f0000, 0xa0e40100, 0xffff}); // c256
   reject({0xfffe0200, 0x02000001, 0x800f0020, 0xa0e40000, 0x02000001, 0xc00f0000, 0x80e40020, 0xffff}); // r32
   reject({0xfffe0101, 1, 0x800f000c, 0xa0e40000, 1, 0xc00f0000, 0x80e4000c, 0xffff}); // VS1 still has 12 temps
   reject({0xfffe0300, 0x03000001, 0xe00f0000, 0xa0e40000, 0, 0xffff}); // extra operand
   reject({0xfffe0300, 0xffff}); // missing declared POSITION0 would assert in the converter
   reject({0xfffe0300, 0xffff, 0}); // trailing bytes
   reject({0xfffe0300, 0x03000042, 0x800f0000, 0xa0e40000, 0x80e4001f, 0xffff}); // sample through r31
   reject({0xfffe0300, 0x0200001b, 0xf0000800, 0xa0e40000, 0x1d, 0xffff}); // loop needs i0, not c0
   reject({0xfffe0300, 0x0301005e, 0x800f0000, 0xa0000000, 0xa0000001, 0xffff}); // setp must write p0
   reject({0xfffe0300, 0x02000001, 0x80000000, 0xa0e40000, 0xffff}); // empty destination mask
   reject({0xfffe0300, 0x02000025, 0x800f0000, 0xa0e40000, 0xffff}); // sincos mask/swizzle
   reject({0xfffe0300, 0x02000001, 0x800f0000, 0xa0e42000, 0xb0002000, 0xffff}); // nested relative address
   reject({0xfffe0300, 0x02000001, 0x800f0000, 0x90e42000, 0xb0000000, 0xffff}); // undeclared relative input
   reject({0xfffe0300, 0x02000001, 0x800f0000, 0xa0e40000,
                       0x0200001f, 0x80000000, 0x900f0000, 0xffff}); // late declaration
   reject({0xfffe0300, 0x01000060, 0xb0001000, 0xffff}); // breakp outside loop
   // Probe all opcode values with a zero-operand stream. Only structural
   // snapshots are requested; this is not a complete semantic shader verifier.
   for (uint32_t opcode = 0; opcode < 65536; ++opcode) {
      const uint32_t words[]{0xfffe0300, opcode, 0xffff};
      auto source = ShaderSource::snapshot(words, sizeof(words), ShaderStage::Vertex, error);
      require(source ? error == ShaderError::None : error == ShaderError::Invalid || error == ShaderError::Unsupported,
         "opcode scan result");
   }
   auto original = f;
   auto owned = snapshot(original);
   const auto identity = owned->identity();
   original.code[0] = 0;
   require(owned->code() == f.code && owned->identity() == identity, "owned snapshot stable");
   require(identity.size() == 20 + f.code.size() * 4 && !std::memcmp(identity.data(), "TGSM3", 5), "typed cache identity");
   auto sparse = snapshot(fixture("ps_3_0_rt3"));
   const auto sparseIdentity = sparse->identity();
   const size_t tag = 20 + sparse->code().size() * 4;
   require(sparseIdentity.size() == tag + 8 && !std::memcmp(sparseIdentity.data() + tag, "NOC0", 4),
      "absent oC0 compiler fix has a scoped cache identity");
   auto sparseLinked = ShaderSource::link_pixel(sparse, owned->reflection()->outputs);
   const auto linkedIdentity = sparseLinked->identity();
   require(linkedIdentity.size() > sparseIdentity.size() &&
      !std::memcmp(linkedIdentity.data(), sparseIdentity.data(), sparseIdentity.size()), "linked source retains no-color0 cache revision");
   auto changed = f;
   changed.code[changed.code.size() - 2] ^= 1; // different valid source constant
   require(snapshot(changed)->identity() != identity, "bytecode changes cache identity");
}
}

static void multisample_controls() {
   using namespace tgd3d::legacy9;
   struct Mode { uint32_t available, mask, levels, counts[3]; };
   const Mode modes[]{
      {0,0,0,{}}, {1,0,0,{}}, {2,3,1,{2}}, {5,9,1,{4}},
      {9,129,1,{8}}, {13,137,2,{4,8}}, {15,139,3,{2,4,8}},
      {0xfffffff0u,0,0,{}}, {0xffffffffu,139,3,{2,4,8}},
   };
   for (const auto &mode : modes) {
      require(multisample_type_mask(mode.available)==mode.mask,"D3D9 FORMATOP sample-type bits");
      require(multisample_quality_levels(mode.available,1)==mode.levels,"NONMASKABLE quality count");
      for (uint32_t quality=0;quality<mode.levels;++quality)
         require(multisample_count(mode.available,1,quality)==mode.counts[quality],"NONMASKABLE quality selects actual sample count");
      require(!multisample_count(mode.available,1,mode.levels),"quality index past available modes rejected");
      for (uint32_t type : {0u,1u,2u,4u,8u,3u,5u,16u,UINT32_MAX})
         require(!multisample_count(mode.available,type,UINT32_MAX),"oversized quality never wraps to a mode");
   }
   require(multisample_count(15,0,0)==1 && !multisample_count(15,0,1),"NONE has exactly its single-sample mode");
   require(multisample_count(15,2,0)==2 && multisample_count(15,4,0)==4 && multisample_count(15,8,0)==8,"explicit maskable sample counts");
   for (uint32_t type : {3u,5u,6u,7u,9u,16u,UINT32_MAX})
      require(!multisample_quality_levels(15,type) && !multisample_count(15,type,0),"unsupported sample counts rejected");
}

void legacy9_shader_contracts() {
   for (const auto &fixture : fixtures) compile_fixture(fixture, nullptr);
   predicate_controls(nullptr);
   vertex_input_controls(nullptr);
   link_controls(nullptr);
   takeover_controls();
   reflection_controls();
   sampler_controls();
   sampler_state_controls();
   buffer_controls();
   texture_layout_controls();
   texture_volume_controls();
   texture_block_controls();
   multisample_controls();
   register_range_controls();
   constant_controls();
   fixed_key_controls();
   invalid_controls();
   std::printf("legacy9 shader: %zu CPU assertions passed; no Windows/GPU execution\n", checks);
}

#ifdef TGD3D_LEGACY9_SHADER_STANDALONE
int main(int argc, char **argv) {
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   const char *out = argc == 2 ? argv[1] : nullptr;
   for (const auto &fixture : fixtures) compile_fixture(fixture, out);
   predicate_controls(out);
   vertex_input_controls(out);
   link_controls(out);
   takeover_controls();
   reflection_controls();
   sampler_controls();
   sampler_state_controls();
   buffer_controls();
   texture_layout_controls();
   texture_volume_controls();
   texture_block_controls();
   multisample_controls();
   register_range_controls();
   constant_controls();
   fixed_key_controls();
   invalid_controls();
   std::printf("legacy9 shader: %zu CPU assertions passed; no Windows/GPU execution\n", checks);
}
#endif
