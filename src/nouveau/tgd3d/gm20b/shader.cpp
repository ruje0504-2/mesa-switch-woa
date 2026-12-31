/* SPDX-License-Identifier: MIT
 *
 * Direct3D token frontend for devkitPro UAM. Built outside the driver
 * to keep private Mesa headers and structure packing out of the Windows DDI.
 * Only fixed-width data crosses that boundary.
 */
#include "tgd3d_gm20b_shader.h"
#include <cstdlib>
#include <cstring>
#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "tgsi/tgsi_build.h"
#include "codegen/nv50_ir_driver.h"
#include "util/u_debug.h"
/* The driver always needs the Maxwell instruction scheduler. */
extern "C" boolean tgd3d_uam_bool_option(const char *, boolean fallback) {return fallback;}

namespace {

/* Values from the Direct3D tokenized program format. Keep this frontend
 * independent of the Windows SDK, including in the host contract tests. */
enum {
   ADD = 0, BIT_AND = 1, DIV = 14, DP2 = 15, DP3 = 16, DP4 = 17, GE = 29, IADD = 30, ISHL = 41, ITOF = 43,
   MAD = 50, FMIN = 51, FMAX = 52, MOV = 54, MUL = 56, NE = 57, RET = 62, UTOF = 86, BFI = 140,
   SAMPLE = 69, SQRT = 75, DCL_RESOURCE = 88, DCL_CBUFFER = 89, DCL_SAMPLER = 90,
   DCL_INPUT = 95, DCL_INPUT_SGV = 96, DCL_INPUT_PS = 98, DCL_INPUT_PS_SIV = 100, DCL_OUTPUT = 101,
   DCL_OUTPUT_SIV = 103, DCL_TEMPS = 104, DCL_GLOBAL_FLAGS = 106,
   MAX_REG = 16, MAX_TEMPS = 16, MAX_WORDS = 256,
};

struct Source {
   uint8_t file, swizzle, modifier, binding;
   uint16_t index;
   uint8_t address_file = TGSI_FILE_NULL, address_index = 0, address_lane = 0;
};

struct Instruction {
   uint8_t opcode, nsrc, file, index, mask;
   bool saturate;
   Source src[4];
};

struct Frontend {
   bool vertex;
   uint32_t inputs = 0, outputs = 0, screen_linear = 0, flat_inputs = 0;
   int position = -1, vertex_id = -1;
   bool sm5;
   uint16_t cb_vectors[14] = {};
   uint16_t indexed = 0;
   bool indirect = false;
   uint16_t images = 0, samplers = 0;
   uint16_t used_images = 0, used_samplers = 0;
   unsigned temps = 0;
   uint8_t input_mask[MAX_REG] = {}, output_mask[MAX_REG] = {};
   unsigned temp[MAX_TEMPS] = {}, out[MAX_REG] = {};
   const uint32_t *cur = nullptr, *end = nullptr;
   Instruction ops[48] = {};
   unsigned count = 0, imm_count = 0;
   uint32_t imm[32][4] = {};
   bool refactor = false, flags_seen = false, minimum = false;

   /* D3D11.1 minimum float precision is a lower bound. Compute at fp32
    * throughout. Accept exactly one known operand extension, with the
    * original neg/abs modifier only on a source. No integer precision,
    * non-uniform indexing, reserved bits or chained extensions. */
   bool decode_register(uint32_t &token, uint8_t *modifier = nullptr)
   {
      if (!(token & (1u << 31))) return true;
      if (cur == end) return false;
      const uint32_t ext = *cur++;
      const uint32_t mod = (ext >> 6) & 3;
      if (mod && !modifier) return false;
      switch (ext & ~0xc0u) {
      case 1:
         if (!mod) return false;
         break;
      case 0x4001: // min16float
      case 0x8001: // min10float
         if (!minimum) return false;
         break;
      default:
         return false;
      }
      if (modifier) *modifier = uint8_t(mod);
      token &= ~(1u << 31);
      return true;
   }

   bool declare(unsigned op, uint32_t flags)
   {
      const unsigned n = end - cur;
      if (op == DCL_CBUFFER) {
         if ((flags && (!vertex || flags != (1u << 11))) || n != 3 ||
             cur[0] != 0x00208e46 || cur[1] >= 14 ||
             cb_vectors[cur[1]] || !cur[2] || cur[2] > 4096)
            return false;
         cb_vectors[cur[1]] = uint16_t(cur[2]);
         if (flags) indexed |= 1u << cur[1];
         cur = end;
         return true;
      }
      if (op == DCL_GLOBAL_FLAGS) {
         constexpr uint32_t allow_refactor = 1u << 11, allow_minimum = 1u << 16;
         if (n || flags_seen || (flags & ~(allow_refactor | allow_minimum)))
            return false;
         flags_seen = true;
         refactor = (flags & allow_refactor) != 0;
         minimum = (flags & allow_minimum) != 0;
         return true;
      }
      if (op == DCL_TEMPS) {
         if (n != 1 || flags || temps || !*cur || *cur > MAX_TEMPS)
            return false;
         temps = *cur++;
         return true;
      }
      if (op == DCL_INPUT || op == DCL_INPUT_PS || op == DCL_OUTPUT) {
         if (n < 2) return false;
         uint32_t decl = *cur++;
         if (!decode_register(decl) || end - cur != 1 || *cur >= MAX_REG) return false;
         const unsigned r = *cur++;
         const uint32_t bit = 1u << r;
         const uint8_t mask = uint8_t((decl >> 4) & 15);
         if (!mask) return false;
         if (op == DCL_OUTPUT) {
            if (flags || (decl & ~0xf0u) != 0x00102002 || (outputs & bit) ||
                (!vertex && (r != 0 || mask != 15)))
               return false;
            output_mask[r] = mask;
            outputs |= bit;
            return true;
         }
         /* One interpolation mode per input register, at pixel center. */
         if ((decl & ~0xf0u) != 0x00101002 || vertex_id == int(r) || (inputs & bit) ||
             (vertex ? op != DCL_INPUT || flags :
                       op != DCL_INPUT_PS || (flags != (1u << 11) &&
                          flags != (2u << 11) && flags != (4u << 11))))
            return false;
         if (flags == (1u << 11)) flat_inputs |= bit;
         if (flags == (4u << 11)) screen_linear |= bit;
         input_mask[r] = mask;
         inputs |= bit;
         return true;
      }
      if (n < 2 || cur[1] >= MAX_REG)
         return false;
      const unsigned r = cur[1];
      const uint32_t bit = 1u << r;
      if (op == DCL_RESOURCE) {
         /* One ordinary, float-returning Texture2D. No array, multisample,
          * typed integer return, UAV, relative indexing or nonzero space. */
         if (vertex || n != 3 || flags != (3u << 11) || cur[0] != 0x00107000 ||
             cur[2] != 0x5555 || (images & bit))
            return false;
         images |= bit;
         cur = end;
         return true;
      }
      if (op == DCL_SAMPLER) {
         if (vertex || n != 2 || flags || cur[0] != 0x00106000 || (samplers & bit))
            return false;
         samplers |= bit;
         cur = end;
         return true;
      }
      if (op == DCL_INPUT_PS_SIV) {
         /* SV_Position, noperspective at the pixel center. Keep the
          * precise set of lanes read by the shader for signature checks. */
         const unsigned components = n == 3 ? (cur[0] >> 4) & 15 : 0;
         if (vertex || position >= 0 || flags != (4u << 11) || n != 3 ||
             !components || (cur[0] & ~0xf0u) != 0x00101002 ||
             cur[2] != 1 || (inputs & bit))
            return false;
         position = int(r);
         input_mask[r] = uint8_t(components);
         inputs |= bit;
         cur = end;
         return true;
      }
      if (op == DCL_INPUT_SGV) {
         if (!vertex || vertex_id >= 0 || flags || n != 3 || cur[0] != 0x00101012 ||
             cur[2] != 6 /* SV_VertexID */ || (inputs & bit))
            return false;
         vertex_id = int(r);
         cur = end;
         return true;
      }
      if (op != DCL_OUTPUT_SIV || !vertex || flags || n != 3 || position >= 0 ||
          cur[0] != 0x001020f2 || (outputs & bit) || cur[2] != 1 /* SV_Position */)
         return false;
      position = int(r);
      output_mask[r] = 15;
      outputs |= bit;
      cur = end;
      return true;
   }


   bool source(Source &src, unsigned lanes)
   {
      if (cur == end)
         return false;
      uint32_t tok = *cur++;
      if (tok == 0x4002 || tok == 0x4001) {
         const unsigned size = tok == 0x4002 ? 4 : 1;
         if (end - cur < size || imm_count == 32)
            return false;
         src = {TGSI_FILE_IMMEDIATE, 0xe4, 0, 0, uint16_t(imm_count)};
         for (unsigned i = 0; i < 4; ++i)
            imm[imm_count][i] = cur[size == 4 ? i : 0];
         ++imm_count;
         cur += size;
         return true;
      }

      if (!decode_register(tok, &src.modifier) || cur == end)
         return false;
      const unsigned r = *cur++;
      // b# is always immediate. Its vector can be immediate, relative or
      // immediate plus relative. The address itself is a single component.
      const unsigned repr = (tok >> 25) & 7u;
      const uint32_t cb = tok & ~(7u << 25);
      if ((cb & ~0xff0u) == 0x00208006u || (cb & ~0x30u) == 0x0020800au) {
         if (r >= 14 || !cb_vectors[r] || cur == end)
            return false;
         src.file = TGSI_FILE_CONSTANT;
         src.binding = uint8_t(r + 1);
         src.swizzle = (tok & 8) ? uint8_t(((tok >> 4) & 3) * 0x55) : uint8_t(tok >> 4);
         if (!repr) {
            if (*cur >= cb_vectors[r])
               return false;
            src.index = uint16_t(*cur++);
            return true;
         }
         if (!(indexed & (1u << r)) || (repr != 2 && repr != 3) || imm_count == 32)
            return false;
         const unsigned offset = repr == 3 ? *cur++ : 0;
         if (end - cur < 2 || (*cur & ~0x1030u) != 0x0010000au)
            return false;
         const bool input = (*cur & 0x1000u) != 0;
         const unsigned lane = (*cur++ >> 4) & 3;
         const unsigned reg = *cur++;
         if (input && reg < MAX_REG && int(reg) == vertex_id) {
            if (lane) return false;
            src.address_file = TGSI_FILE_SYSTEM_VALUE;
         } else if (input && reg < MAX_REG && (input_mask[reg] & (1u << lane))) {
            src.address_file = TGSI_FILE_INPUT;
         } else if (!input && reg < temps && (temp[reg] & (1u << lane))) {
            src.address_file = TGSI_FILE_TEMPORARY;
         } else {
            return false;
         }
         src.address_index = uint8_t(reg);
         src.address_lane = uint8_t(lane);
         src.index = uint16_t(imm_count++);
         imm[src.index][0] = offset;
         imm[src.index][1] = cb_vectors[r];
         indirect = true;
         return true;
      }
      if ((tok & ~0x1ff0u) == 0x00100006u)
         src.swizzle = uint8_t(tok >> 4);
      else if ((tok & ~0x1030u) == 0x0010000au)
         src.swizzle = uint8_t(((tok >> 4) & 3) * 0x55);
      else
         return false;

      if (tok & 0x1000) {
         if (r < MAX_REG && vertex_id == int(r)) {
            for (unsigned c = 0; c < 4; ++c)
               if ((lanes & (1u << c)) && ((src.swizzle >> (2 * c)) & 3))
                  return false;
            src.file = TGSI_FILE_SYSTEM_VALUE;
            src.index = 0;
            src.swizzle = 0;
            return true;
         }
         if (r >= MAX_REG || !(inputs & (1u << r)))
            return false;
         for (unsigned c = 0; c < 4; ++c)
            if ((lanes & (1u << c)) && !(input_mask[r] & (1u << ((src.swizzle >> (2*c)) & 3))))
               return false;
         src.file = TGSI_FILE_INPUT;
      } else {
         if (r >= temps)
            return false;
         for (unsigned c = 0; c < 4; ++c)
            if ((lanes & (1u << c)) && !(temp[r] & (1u << ((src.swizzle >> (2*c)) & 3))))
               return false;
         src.file = TGSI_FILE_TEMPORARY;
      }
      src.index = r;
      return true;
   }

   bool execute(unsigned op, unsigned flags)
   {
      if (op == SAMPLE && flags == 0x80000000u) {
         /* SM5 extended tokens: dimension Texture2D and float4 return.
          * Reject sample offsets and any other extensions. */
         if (!sm5 || end - cur < 2 || cur[0] != 0x800000c2 || cur[1] != 0x00155543)
            return false;
         cur += 2;
         flags = 0;
      }
      if (end - cur < 2 || count == 48)
         return false;
      uint32_t dst = *cur++;
      if (!decode_register(dst) || cur == end)
         return false;
      const uint32_t r = *cur++;
      Instruction &ins = ops[count++];
      ins.mask = (dst >> 4) & 15;
      if (!ins.mask)
         return false;
      if ((dst & ~0xf0u) == 0x00100002u && r < temps)
         ins.file = TGSI_FILE_TEMPORARY;
      else if ((dst & ~0xf0u) == 0x00102002u && r < MAX_REG && (outputs & (1u << r)))
         ins.file = TGSI_FILE_OUTPUT;
      else
         return false;
      if (ins.file == TGSI_FILE_OUTPUT && (ins.mask & ~output_mask[r]))
         return false;
      ins.index = r;
      if (op == SAMPLE) {
         if (vertex || flags || ins.mask != 15 || !source(ins.src[0], 3) ||
             end - cur != 4 || cur[0] != 0x00107e46 || cur[2] != 0x00106000)
            return false;
         const unsigned image = cur[1], sampler = cur[3];
         if (image >= 16 || sampler >= 16 || !(images & (1u << image)) ||
             !(samplers & (1u << sampler)))
            return false;
         used_images |= 1u << image;
         used_samplers |= 1u << sampler;
         /* UAM lowers separate resource and sampler slots to a combined
          * Maxwell texture handle. Samplers run in reverse before images. */
         ins.opcode = TGSI_OPCODE_SAMPLE;
         ins.nsrc = 3;
         ins.src[1] = {TGSI_FILE_SAMPLER, 0xe4, 0, 0, uint16_t(TGD3D_GM20B_SAMPLERS + image)};
         ins.src[2] = {TGSI_FILE_SAMPLER, 0xe4, 0, 0, uint16_t(TGD3D_GM20B_SAMPLERS - 1 - sampler)};
         (ins.file == TGSI_FILE_TEMPORARY ? temp[r] : out[r]) |= ins.mask;
         cur = end;
         return true;
      }
      const bool fp = op != UTOF && op != ITOF && op != IADD && op != ISHL && op != BFI && op != BIT_AND;
      /* GE and NE consume floats but return all-ones or zero bitmasks. */
      const bool comparison = op == GE || op == NE;
      if ((flags && (!fp || comparison || flags != (1u << 13))) || (op == BFI && !sm5))
         return false;
      ins.saturate = flags != 0;
      switch (op) {
      case BIT_AND: ins.opcode = TGSI_OPCODE_AND; break;
      case ISHL: ins.opcode = TGSI_OPCODE_SHL; break;
      case UTOF: ins.opcode = TGSI_OPCODE_U2F; break;
      case ITOF: ins.opcode = TGSI_OPCODE_I2F; break;
      case IADD: ins.opcode = TGSI_OPCODE_UADD; break;
      case BFI: ins.opcode = TGSI_OPCODE_BFI; break;
      case MOV: ins.opcode = TGSI_OPCODE_MOV; break;
      case ADD: ins.opcode = TGSI_OPCODE_ADD; break;
      case MUL: ins.opcode = TGSI_OPCODE_MUL; break;
      case DIV: ins.opcode = TGSI_OPCODE_DIV; break;
      case FMIN: ins.opcode = TGSI_OPCODE_MIN; break;
      case FMAX: ins.opcode = TGSI_OPCODE_MAX; break;
      case SQRT: ins.opcode = TGSI_OPCODE_SQRT; break;
      case GE: ins.opcode = TGSI_OPCODE_FSGE; break;
      case NE: ins.opcode = TGSI_OPCODE_FSNE; break;
      case MAD: ins.opcode = TGSI_OPCODE_MAD; break;
      case DP2: ins.opcode = TGSI_OPCODE_DP2; break;
      case DP3: ins.opcode = TGSI_OPCODE_DP3; break;
      case DP4: ins.opcode = TGSI_OPCODE_DP4; break;
      default: return false;
      }
      const unsigned width = op >= DP2 && op <= DP4 ? op - DP2 + 2 : 0;
      const unsigned lanes = width ? (1u << width) - 1 : ins.mask;
      ins.nsrc = (op == MOV || op == UTOF || op == ITOF || op == SQRT) ? 1 :
                 op == MAD ? 3 : op == BFI ? 4 : 2;
      for (unsigned i = 0; i < ins.nsrc; ++i) {
         if (!source(ins.src[i], lanes) || (!fp && ins.src[i].modifier))
            return false;
      }
      if (op == ISHL || op == BFI) {
         // Restrict bit offsets and widths to bounded scalar immediates.
         auto scalar = [&](const Source &s, unsigned &v) {
            if (s.file != TGSI_FILE_IMMEDIATE) return false;
            const uint32_t *a = imm[s.index];
            v = a[0];
            return a[1] == v && a[2] == v && a[3] == v && v < 32;
         };
         unsigned offset, bits;
         if (!scalar(ins.src[1], offset)) return false;
         if (op == BFI) {
            if (!scalar(ins.src[0], bits) || !bits || bits + offset > 32)
               return false;
            // DXBC takes width, offset, value, base. TGSI takes the reverse.
            const Source width_src = ins.src[0], offset_src = ins.src[1];
            ins.src[0] = ins.src[3];
            ins.src[1] = ins.src[2];
            ins.src[2] = offset_src;
            ins.src[3] = width_src;
         }
      }
      (ins.file == TGSI_FILE_TEMPORARY ? temp[r] : out[r]) |= ins.mask;
      return cur == end;
   }

   bool finish()
   {
      if ((vertex && position < 0) || (!vertex && outputs != 1))
         return false;
      for (unsigned r = 0; r < MAX_REG; ++r)
         if ((outputs & (1u << r)) && out[r] != output_mask[r])
            return false;
      return true;
   }

   bool parse(const uint32_t *p, unsigned count)
   {
      bool body = false;
      cur = p + 2;
      const uint32_t *limit = p + count;
      while (cur < limit) {
         const uint32_t word = *cur++;
         const unsigned op = word & 0x7ff;
         const unsigned length = (word >> 24) & 127;
         const unsigned flags = word & 0x80fff800u;
         if (!length || length - 1 > unsigned(limit - cur))
            return false;
         end = cur + (length - 1);
         if (op == RET)
            return !flags && length == 1 && cur == limit && finish();
         if ((op >= DCL_RESOURCE && op <= DCL_SAMPLER) ||
             (op >= DCL_INPUT && op <= DCL_GLOBAL_FLAGS)) {
            if (body || !declare(op, flags))
               return false;
         } else {
            body = true;
            if (!execute(op, flags))
               return false;
         }
         if (cur != end)
            return false;
      }
      return false;
   }
};


struct Tokens {
   static constexpr unsigned capacity = 1024;
   tgsi_token data[capacity] = {};
   tgsi_header header = tgsi_build_header();
   unsigned used = 2;

   template <typename T, typename E>
   bool add(const T &packet, E emit)
   {
      unsigned written = emit(&packet, data + used, &header, capacity - used);
      if (!written || written > capacity - used)
         return false;
      used += written;
      return true;
   }

   /* A Maxwell cbuf is rounded to 256 bytes. Use the actual length in
    * vectors from the root table, and the DXBC declaration. Select a
    * safe element before the load and zero all lanes of a missed read.
    * Perform the 32-bit vector addition before scaling to a byte offset.
    * Defer the original swizzle and modifiers to the consuming operation.
    */
   bool read_constant(const Source &src, unsigned vertex_id, unsigned tmp, unsigned value)
   {
      auto scalar = [](unsigned file, unsigned index, unsigned lane) {
         auto s = tgsi_default_full_instruction().Src[0];
         auto &r = s.Register;
         r.File = file;
         r.Index = index;
         r.SwizzleX = r.SwizzleY = r.SwizzleZ = r.SwizzleW = lane;
         return s;
      };
      auto emit = [&](unsigned opcode, unsigned dest, unsigned mask,
                      const tgsi_full_src_register &a, const tgsi_full_src_register &b) {
         auto t = tgsi_default_full_instruction();
         t.Instruction.Opcode = opcode;
         t.Instruction.NumDstRegs = 1;
         t.Instruction.NumSrcRegs = 2;
         t.Dst[0].Register.File = TGSI_FILE_TEMPORARY;
         t.Dst[0].Register.Index = dest;
         t.Dst[0].Register.WriteMask = mask;
         t.Src[0] = a;
         t.Src[1] = b;
         return add(t, tgsi_build_full_instruction);
      };
      const unsigned word = TGD3D_GM20B_VS_LENGTHS + src.binding - 1;
      auto bound = scalar(TGSI_FILE_CONSTANT, TGD3D_GM20B_ROOT_HANDLES / 16 + word / 4, word % 4);
      bound.Register.Dimension = 1;
      bound.Dimension.Index = 17;
      auto addr = src.address_file == TGSI_FILE_SYSTEM_VALUE ?
         scalar(TGSI_FILE_TEMPORARY, vertex_id, 0) :
         scalar(src.address_file, src.address_index, src.address_lane);
      const auto x = scalar(TGSI_FILE_TEMPORARY, tmp, 0);
      const auto y = scalar(TGSI_FILE_TEMPORARY, tmp, 1);
      if (!emit(TGSI_OPCODE_UADD, tmp, 1, addr, scalar(TGSI_FILE_IMMEDIATE, src.index, 0)) ||
          !emit(TGSI_OPCODE_UMIN, tmp, 2, bound, scalar(TGSI_FILE_IMMEDIATE, src.index, 1)) ||
          !emit(TGSI_OPCODE_USLT, tmp, 2, x, y) ||
          !emit(TGSI_OPCODE_AND, tmp, 1, x, y))
         return false;
      auto load = tgsi_default_full_instruction().Src[0];
      load.Register.File = TGSI_FILE_CONSTANT;
      load.Register.Dimension = 1;
      load.Dimension.Index = src.binding;
      load.Register.Indirect = 1;
      load.Indirect.File = TGSI_FILE_TEMPORARY;
      load.Indirect.Index = tmp;
      load.Indirect.Swizzle = 0;
      return emit(TGSI_OPCODE_AND, value, 15, load, y);
   }

   bool build(const Frontend &f)
   {
      const auto stage = f.vertex ? PIPE_SHADER_VERTEX : PIPE_SHADER_FRAGMENT;
      const auto proc = tgsi_build_processor(stage, &header);
      memcpy(&data[1], &proc, sizeof(proc));

      if (f.vertex) {
         auto prop = tgsi_default_full_property();
         prop.Property.PropertyName = TGSI_PROPERTY_NEXT_SHADER;
         prop.Property.NrTokens = 2;
         prop.u[0].Data = PIPE_SHADER_FRAGMENT;
         if (!add(prop, tgsi_build_full_property))
            return false;
      }
      for (unsigned side = 0; side < 2; ++side) {
         const bool input = !side;
         for (unsigned reg = 0; reg < MAX_REG; ++reg) {
            if (!((input ? f.inputs : f.outputs) & (1u << reg)))
               continue;
            auto d = tgsi_default_full_declaration();
            d.Declaration.File = input ? TGSI_FILE_INPUT : TGSI_FILE_OUTPUT;
            d.Declaration.UsageMask = input ? f.input_mask[reg] : f.output_mask[reg];
            d.Range.First = d.Range.Last = reg;
            if (!input || !f.vertex) {
               d.Declaration.Semantic = 1;
               if (input && int(reg) == f.position) {
                  d.Semantic.Name = TGSI_SEMANTIC_POSITION;
               } else if (input || (f.vertex && int(reg) != f.position)) {
                  d.Semantic.Name = TGSI_SEMANTIC_GENERIC;
                  d.Semantic.Index = reg;
               } else {
                  d.Semantic.Name = f.vertex ? TGSI_SEMANTIC_POSITION : TGSI_SEMANTIC_COLOR;
               }
            }
            if (input && !f.vertex) {
               d.Declaration.Interpolate = 1;
               const bool linear = int(reg) == f.position || (f.screen_linear & (1u << reg));
               d.Interp.Interpolate = (f.flat_inputs & (1u << reg)) ? TGSI_INTERPOLATE_CONSTANT :
                  linear ? TGSI_INTERPOLATE_LINEAR : TGSI_INTERPOLATE_PERSPECTIVE;
            }
            if (!add(d, tgsi_build_full_declaration))
               return false;
         }
      }
      /* For SAMPLE the two sampler-file operands are the indices of
       * the corresponding hardware descriptors, not D3D slot numbers. */
      for (unsigned i = 0; i < 16; ++i) {
         const unsigned bit = 1u << i;
         auto declare_handle = [&](unsigned index) {
            auto d = tgsi_default_full_declaration();
            d.Declaration.File = TGSI_FILE_SAMPLER;
            d.Range.First = d.Range.Last = index;
            return add(d, tgsi_build_full_declaration);
         };
         if ((f.used_images & bit) && !declare_handle(TGD3D_GM20B_SAMPLERS + i))
            return false;
         if ((f.used_samplers & bit) && !declare_handle(TGD3D_GM20B_SAMPLERS - 1 - i))
            return false;
      }
      const bool vertex_id = f.vertex_id >= 0;
      const bool position_w = !f.vertex && f.position >= 0 && (f.input_mask[f.position] & 8);
      const unsigned scratch = f.temps + (vertex_id || position_w);
      const unsigned temps = scratch + (f.indirect ? 5 : 0);
      for (unsigned i = 0; vertex_id && i < 2; ++i) {
         auto d = tgsi_default_full_declaration();
         d.Declaration.File = TGSI_FILE_SYSTEM_VALUE;
         d.Declaration.Semantic = 1;
         d.Range.First = d.Range.Last = i;
         d.Semantic.Name = i ? TGSI_SEMANTIC_BASEVERTEX : TGSI_SEMANTIC_VERTEXID;
         if (!add(d, tgsi_build_full_declaration))
            return false;
      }
      for (unsigned i = 0; i < 14; ++i) {
         if (!f.cb_vectors[i]) continue;
         auto d = tgsi_default_full_declaration();
         d.Declaration.File = TGSI_FILE_CONSTANT;
         d.Declaration.Dimension = 1;
         d.Dim.Index2D = i + 1;
         d.Range.Last = f.cb_vectors[i] - 1;
         if (!add(d, tgsi_build_full_declaration))
            return false;
      }
      if (f.indirect) {
         auto d = tgsi_default_full_declaration();
         d.Declaration.File = TGSI_FILE_CONSTANT;
         d.Declaration.Dimension = 1;
         d.Dim.Index2D = 17; // UAM c[0], the root descriptor table
         d.Range.First = TGD3D_GM20B_ROOT_HANDLES / 16 + TGD3D_GM20B_VS_LENGTHS / 4;
         d.Range.Last = d.Range.First + 3;
         if (!add(d, tgsi_build_full_declaration))
            return false;
      }
      if (temps) {
         auto d = tgsi_default_full_declaration();
         d.Declaration.File = TGSI_FILE_TEMPORARY;
         d.Range.Last = temps - 1;
         if (!add(d, tgsi_build_full_declaration))
            return false;
      }
      for (unsigned i = 0; i < f.imm_count; ++i) {
         auto imm = tgsi_default_full_immediate();
         imm.Immediate.NrTokens = 5;
         imm.Immediate.DataType = TGSI_IMM_FLOAT32;
         for (unsigned j = 0; j < 4; ++j)
            imm.u[j].Uint = f.imm[i][j];
         if (!add(imm, tgsi_build_full_immediate))
            return false;
      }
      if (vertex_id) {
         /* The hardware counts from the first vertex of a draw and adds the
          * base vertex to indices, as Vulkan does. SV_VertexID starts at zero
          * and is the index itself. */
         auto t = tgsi_default_full_instruction();
         t.Instruction.Opcode = TGSI_OPCODE_UADD;
         t.Instruction.NumDstRegs = 1;
         t.Instruction.NumSrcRegs = 2;
         t.Dst[0].Register.File = TGSI_FILE_TEMPORARY;
         t.Dst[0].Register.Index = f.temps;
         t.Dst[0].Register.WriteMask = 1;
         for (unsigned j = 0; j < 2; ++j) {
            auto &r = t.Src[j].Register;
            r.File = TGSI_FILE_SYSTEM_VALUE;
            r.Index = j;
            r.Negate = j;
            r.SwizzleX = r.SwizzleY = r.SwizzleZ = r.SwizzleW = 0;
         }
         if (!add(t, tgsi_build_full_instruction))
            return false;
      }
      if (position_w) {
         /* D3D11.3, pixel shader inputs. Maxwell interpolates 1/w linearly.
          * D3D expects its reciprocal. Preserve xyz in the same temporary
          * so mixed swizzles and modifiers apply after the conversion. */
         auto position = [&](unsigned mask, bool reciprocal) {
            auto t = tgsi_default_full_instruction();
            t.Instruction.Opcode = reciprocal ? TGSI_OPCODE_RCP : TGSI_OPCODE_MOV;
            t.Instruction.NumDstRegs = t.Instruction.NumSrcRegs = 1;
            t.Instruction.Precise = 1;
            t.Dst[0].Register.File = TGSI_FILE_TEMPORARY;
            t.Dst[0].Register.Index = f.temps;
            t.Dst[0].Register.WriteMask = mask;
            auto &r = t.Src[0].Register;
            r.File = TGSI_FILE_INPUT;
            r.Index = f.position;
            if (reciprocal)
               r.SwizzleX = r.SwizzleY = r.SwizzleZ = r.SwizzleW = 3;
            return add(t, tgsi_build_full_instruction);
         };
         const unsigned xyz = f.input_mask[f.position] & 7;
         if ((xyz && !position(xyz, false)) || !position(8, true))
            return false;
      }
      for (unsigned i = 0; i < f.count; ++i) {
         const auto &op = f.ops[i];
         auto t = tgsi_default_full_instruction();
         t.Instruction.Opcode = op.opcode;
         if (op.opcode == TGSI_OPCODE_SAMPLE) {
            t.Instruction.Texture = 1;
            t.Texture.Texture = TGSI_TEXTURE_2D;
         }
         t.Instruction.NumDstRegs = 1;
         t.Instruction.NumSrcRegs = op.nsrc;
         t.Instruction.Precise = !f.refactor;
         t.Instruction.Saturate = op.saturate;
         t.Dst[0].Register.File = op.file;
         t.Dst[0].Register.Index = op.index;
         t.Dst[0].Register.WriteMask = op.mask;
         for (unsigned j = 0; j < op.nsrc; ++j) {
            auto &r = t.Src[j].Register;
            const auto &s = op.src[j];
            const bool converted = s.file == TGSI_FILE_SYSTEM_VALUE ||
               (position_w && s.file == TGSI_FILE_INPUT && s.index == f.position);
            r.File = converted ? unsigned(TGSI_FILE_TEMPORARY) : s.file;
            r.Negate = (s.modifier & 1) != 0;
            r.Absolute = (s.modifier & 2) != 0;
            r.Index = converted ? f.temps : s.index;
            if (s.address_file != TGSI_FILE_NULL) {
               if (!read_constant(s, f.temps, scratch, scratch + 1 + j))
                  return false;
               r.File = TGSI_FILE_TEMPORARY;
               r.Index = scratch + 1 + j;
            } else if (s.file == TGSI_FILE_CONSTANT) {
               r.Dimension = 1;
               t.Src[j].Dimension.Index = s.binding;
            }
            r.SwizzleX = s.swizzle & 3;
            r.SwizzleY = (s.swizzle >> 2) & 3;
            r.SwizzleZ = (s.swizzle >> 4) & 3;
            r.SwizzleW = s.swizzle >> 6;
         }
         if (!add(t, tgsi_build_full_instruction))
            return false;
      }
      auto stop = tgsi_default_full_instruction();
      stop.Instruction.Opcode = TGSI_OPCODE_END;
      stop.Instruction.NumDstRegs = stop.Instruction.NumSrcRegs = 0;
      if (!add(stop, tgsi_build_full_instruction))
         return false;
      memcpy(&data[0], &header, sizeof(header));
      return header.BodySize + header.HeaderSize == used;
   }
};


static int assign_slots(nv50_ir_prog_info *info)
{
   if (info->numInputs > MAX_REG || info->numOutputs > MAX_REG ||
       (info->numSysVals && (info->type != PIPE_SHADER_VERTEX || info->numSysVals != 2 ||
                              info->sv[0].sn != TGSI_SEMANTIC_VERTEXID ||
                              info->sv[1].sn != TGSI_SEMANTIC_BASEVERTEX)))
      return -1;
   const bool vertex = info->type == PIPE_SHADER_VERTEX;
   /* Input registers and interstage locations follow the DDI number,
    * including gaps. Hardware attribute addresses are in dwords. */
   for (unsigned i = 0; i < info->numInputs; ++i) {
      auto &v = info->in[i];
      const bool position = !vertex && v.sn == TGSI_SEMANTIC_POSITION;
      if (v.mask && !vertex && ((v.flat && v.linear) || v.centroid ||
          (position ? (v.si || !v.linear) :
                      (v.sn != TGSI_SEMANTIC_GENERIC || v.si != i))))
         return -1;
      for (unsigned k = 0; k < 4; ++k)
         v.slot[k] = (position ? 28 : 32 + 4 * i) + k;
   }
   for (unsigned i = 0; i < info->numOutputs; ++i) {
      auto &v = info->out[i];
      if (!v.mask)
         continue;
      unsigned base = 0;
      if (vertex && v.sn == TGSI_SEMANTIC_POSITION)
         base = 28;
      else if (vertex && v.sn == TGSI_SEMANTIC_GENERIC && v.si == i)
         base = 32 + 4 * i;
      else if (vertex || i || v.sn != TGSI_SEMANTIC_COLOR || v.si)
         return -1;
      for (unsigned k = 0; k < 4; ++k)
         v.slot[k] = base + k;
   }
   return 0;
}

static bool assemble(const Frontend &f, const nv50_ir_prog_info &info,
                     tgd3d_gm20b_program *out)
{
   const auto &bin = info.bin;
   if (!bin.code || bin.codeSize == 0 || (bin.codeSize & 7) ||
       bin.codeSize >= sizeof(out->code) || bin.maxGPR < 0 || bin.maxGPR > 254 ||
       bin.tlsSpace || bin.smemSize || bin.relocData || info.io.globalAccess ||
       info.numInputs > MAX_REG || info.numOutputs > MAX_REG)
      return false;

   /* UAM Maxwell instructions are in three-issue bundles with a leading
    * 64-bit control word. Always leave one whole slot for a terminal
    * self-branch and end on a 64-byte fetch boundary. */
   const unsigned end = bin.codeSize / 8;
   const unsigned padded = (end / 8 + 1) * 8;
   if ((end & 3) == 1 || padded > sizeof(out->code) / sizeof(out->code[0]))
      return false;
   /* Check the generated inputs before touching the caller's result. */
   if (!f.vertex) {
      for (unsigned i = 0; i < info.numInputs; ++i) {
         const auto &v = info.in[i];
         const bool linear = int(i) == f.position || (f.screen_linear & (1u << i));
         const bool flat = f.flat_inputs & (1u << i);
         if (v.mask && (bool(v.linear) != linear || bool(v.flat) != flat))
            return false;
      }
   }
   memset(out, 0, sizeof(*out));
   out->vertex = f.vertex;
   out->gprs = bin.maxGPR >= 3 ? bin.maxGPR + 1 : 4;
   out->code_bytes = 8 * padded;
   out->instructions = end - (end + 3) / 4;
   out->vertex_id = uint32_t(f.vertex_id + 1);
   out->position = uint32_t(f.position + 1);
   memcpy(out->input_mask, f.input_mask, sizeof(f.input_mask));
   memcpy(out->output_mask, f.output_mask, sizeof(f.output_mask));
   out->inputs = f.inputs;
   out->outputs = f.outputs;
   out->images = f.used_images;
   out->samplers = f.used_samplers;
   memcpy(out->cb_vectors, f.cb_vectors, sizeof(f.cb_vectors));

   /* SPH version 3, Maxwell ISA. No local memory or culling. */
   out->sph[0] = f.vertex ? 0x00060461 : 0x00065462;
   out->sph[4] = 0x000ff000;
   if (!f.vertex) {
      out->sph[5] = 1u << 31; /* Position W for perspective interpolation */
      out->sph[18] = 15; /* RGBA target 0 */
   }
   for (unsigned i = 0; i < info.numInputs; ++i) {
      const auto &v = info.in[i];
      if (f.vertex) {
         out->sph[6 + i / 8] |= unsigned(v.mask) << ((i % 8) * 4);
      } else if (int(i) == f.position) {
         out->sph[5] |= unsigned(v.mask) << 28;
      } else {
         /* Maxwell IMAP 1 is constant, 2 perspective, 3 screen-linear. */
         const unsigned mode = v.flat ? 1u : v.linear ? 3u : 2u;
         for (unsigned k = 0; k < 4; ++k)
            if (v.mask & (1u << k))
               out->sph[6 + i / 4] |= mode << (8 * (i % 4) + 2 * k);
      }
   }
   if (f.vertex) {
      if (info.numSysVals)
         out->sph[10] = 1u << 31; /* Vertex ID */
      for (unsigned i = 0; i < info.numOutputs; ++i) {
         if (!info.out[i].mask)
            continue;
         const unsigned bit = int(i) == f.position ? 12 : 16 + 4 * i;
         out->sph[13 + bit / 32] |= unsigned(info.out[i].mask) << (bit % 32);
      }
   }
   memcpy(out->code, bin.code, bin.codeSize);
   bool branch = true;
   for (unsigned i = end; i < padded; ++i) {
      const unsigned slot = i % 4;
      if (!slot)
         continue;
      const unsigned shift = 21 * (slot - 1);
      const uint64_t ctrl = branch ? 0x7ff : 0x7e0;
      uint64_t &sched = out->code[i - slot];
      sched = (sched & ~(UINT64_C(0x1fffff) << shift)) | (ctrl << shift);
      if (branch) {
         out->code[i] = slot == 1 ? UINT64_C(0xe2400fffff07000f)
                                 : UINT64_C(0xe2400fffff87000f);
         branch = false;
      } else {
         out->code[i] = UINT64_C(0x50b0000000070f00);
      }
   }
   return true;
}

struct Program {
   nv50_ir_prog_info state = {};
   ~Program()
   {
      free(state.bin.code);
      free(state.bin.syms);
      free(state.bin.relocData);
      free(state.bin.fixupData);
   }
};

} /* namespace */

extern "C" bool
tgd3d_gm20b_compile_dxbc(const uint32_t *tokens, uint32_t count, bool vertex,
                         tgd3d_gm20b_program *output)
{
   if (!tokens || !output || count < 3 || count > MAX_WORDS || tokens[1] != count ||
       (tokens[0] >> 16) != unsigned(vertex))
      return false;
   const uint32_t version = tokens[0] & 0xffff;
   if (version != 0x40 && version != 0x41 && version != 0x50)
      return false;
   Frontend f{};
   f.vertex = vertex;
   f.sm5 = version == 0x50;
   if (!f.parse(tokens, count))
      return false;
   Tokens tgsi;
   if (!tgsi.build(f))
      return false;
   Program p;
   auto &info = p.state;
   info.type = vertex ? PIPE_SHADER_VERTEX : PIPE_SHADER_FRAGMENT;
   info.target = 0x12b;
   info.optLevel = 3;
   info.bin.sourceRep = PIPE_SHADER_IR_TGSI;
   info.bin.source = tgsi.data;
   info.io.auxCBSlot = 17; /* c[0], see UAM's numbering of constant buffers */
   info.io.drawInfoBase = TGD3D_GM20B_ROOT_BASE_VERTEX;
   info.io.texBindBase = TGD3D_GM20B_ROOT_HANDLES + 4 * TGD3D_GM20B_PS_HANDLE;
   info.assignSlots = assign_slots;
   if (nv50_ir_generate_code(&info) < 0)
      return false;
   /* No sample shading, forced flat color override or alpha test. */
   if (info.bin.fixupData && info.bin.code)
      nv50_ir_apply_fixups(info.bin.fixupData, info.bin.code, false, false, 0);
   return assemble(f, info, output);
}
