/* SPDX-License-Identifier: MIT */
/* What the generated code computes, against what Direct3D asks for.
 *
 * Random programs of the accepted subset are compiled as usual. Two
 * interpreters evaluate them for the same inputs. One follows
 * the operations of the token program. The other executes the
 * Maxwell program, with the interpolation and the maps of its header. Both
 * have to arrive at the same outputs. A program that fails is made smaller
 * before it is shown.
 *
 * The comparison excludes the following cases.
 *  - what depends on rounding,
 *  - the bits of a NaN and the sign of a zero, where an integer operation or
 *    a division shows them,
 *  - infinities, NaN and numbers near them or near zero, if the program allows
 *    to refactor.
 *
 * The generated programs have no texture samples or branches.
 * Neither scheduling nor the hardware is tested.
 *
 *    test_semantics                      as build.py runs it
 *    test_semantics <programs> [<seed>]  so many of each stage from that seed
 */
#include "tgd3d_gm20b_shader.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

uint32_t bits(float value) { uint32_t b; memcpy(&b, &value, 4); return b; }
float number(uint32_t b) { float value; memcpy(&value, &b, 4); return value; }
bool is_nan(uint32_t b) { return (b & 0x7fffffff) > 0x7f800000; }
bool is_zero(uint32_t b) { return !(b & 0x7fffffff); }
bool is_special(uint32_t b) { return (b & 0x7f800000) == 0x7f800000; }
bool is_denormal(uint32_t b) { return !(b & 0x7f800000) && !is_zero(b); }
// So large or small that the order of a few products can matter.
bool is_extreme(uint32_t b) { return !is_zero(b) && ((b >> 23 & 255) < 127 - 40 || (b >> 23 & 255) > 127 + 40); }
uint32_t flush(uint32_t b) { return is_denormal(b) ? b & 0x80000000 : b; }
uint32_t saturate(uint32_t b)
{
   if (is_nan(b) || !(number(b) > 0)) return 0;
   return number(b) > 1 ? bits(1) : b;
}

struct Random {
   uint64_t state;
   uint32_t next()
   {
      state = state * 6364136223846793005ull + 1442695040888963407ull;
      uint64_t x = state ^ state >> 33;
      x *= 0xff51afd7ed558ccdull;
      return uint32_t((x ^ x >> 33) >> 16);
   }
   uint32_t below(uint32_t limit) { return next() % limit; }
   bool chance(uint32_t percent) { return below(100) < percent; }
};

// Sums and products of a few of these are exact.
uint32_t any_value(Random &random, bool special)
{
   static const uint32_t values[] = {
      0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x3f000000, 0x40000000, 0x40400000, 0xc0000000,
      0x3e800000, 0xbe800000, 0x41000000, 0xc0400000, 0x3fc00000, 0x7f800000, 0xff800000, 0x7fc00000,
   };
   return values[random.below(special ? 16 : 13)];
}

/* What a shader reads. */
struct Inputs {
   uint32_t root[512], buffer[14][8][4], attribute[16][4];
   uint32_t length[14]; // Vectors of each buffer that are bound.
   uint32_t position[4]; // Of the pixel. The last one is also the w of all attributes.
   uint32_t vertex, base; // The number of the vertex as Direct3D counts, and what the hardware adds.

   // `raw` are the attributes which may have integers.
   Inputs(Random &random, bool special, unsigned raw)
   {
      const auto value = [&] { return any_value(random, special && random.chance(30)); };
      static const float w[] = {1, 2, 4, 0.5f, 0.25f};
      for (uint32_t &word : root) word = random.next();
      for (unsigned i = 0; i < 14; ++i)
         root[(TGD3D_GM20B_ROOT_HANDLES / 4) + TGD3D_GM20B_VS_LENGTHS + i] = length[i] = random.chance(70) ? 8 : random.below(9);
      for (auto &one : buffer) for (auto &vector : one) for (uint32_t &word : vector) word = value();
      for (unsigned i = 0; i < 16; ++i) for (uint32_t &word : attribute[i])
         word = !(raw >> i & 1) || random.chance(75) ? value() : random.chance(50) ? random.below(256) : random.next();
      position[0] = bits(0.5f + float(random.below(64)));
      position[1] = bits(0.5f + float(random.below(64)));
      position[2] = bits(float(random.below(9)) / 8);
      position[3] = bits(w[random.below(5)]);
      root[0] = base = random.below(5);
      vertex = random.below(9);
   }
};

/* The token program. */
enum Opcode : uint32_t {
   ADD = 0, AND = 1, DIV = 14, DP2 = 15, DP3 = 16, DP4 = 17, GE = 29, IADD = 30, ISHL = 41,
   ITOF = 43, MAD = 50, FMIN = 51, FMAX = 52, MOV = 54, MUL = 56, NE = 57, SQRT = 75, UTOF = 86, BFI = 140,
};
const char *name_of(Opcode op)
{
   switch (op) {
   case ADD: return "add";
   case AND: return "and";
   case DIV: return "div";
   case DP2: return "dp2";
   case DP3: return "dp3";
   case DP4: return "dp4";
   case GE: return "ge";
   case IADD: return "iadd";
   case ISHL: return "ishl";
   case ITOF: return "itof";
   case MAD: return "mad";
   case MOV: return "mov";
   case MUL: return "mul";
   case NE: return "ne";
   case FMIN: return "min";
   case FMAX: return "max";
   case SQRT: return "sqrt";
   case UTOF: return "utof";
   case BFI: return "bfi";
   }
   return "?";
}
unsigned source_count(Opcode op) { return op == MOV || op == UTOF || op == ITOF || op == SQRT ? 1 : op == MAD ? 3 : op == BFI ? 4 : 2; }
unsigned dot_lanes(Opcode op) { return op >= DP2 && op <= DP4 ? op - DP2 + 2 : 0; }
bool reads_integers(Opcode op) { return op == AND || op == IADD || op == ISHL || op == UTOF || op == ITOF || op == BFI; }
bool is_arithmetic(Opcode op) { return !reads_integers(op) && op != MOV && op != GE && op != NE; }

struct Source {
   enum File { Temp, Input, Constant, Scalar, Vector } file = Temp; // The last two are immediates.
   unsigned index = 0, buffer = 0;
   unsigned swizzle = 0xe4; // Two bits for each lane.
   bool single = false; // The same lane for all of them.
   bool negate = false, absolute = false;
   // For a constant whose index is computed: `index` is added to this lane.
   bool relative = false, fromInput = false;
   unsigned address = 0, addressLane = 0;
   uint32_t value[4] = {};

   bool immediate() const { return file == Scalar || file == Vector; }
   unsigned lane(unsigned c) const { return single ? swizzle & 3 : swizzle >> 2 * c & 3; }
};
struct Operation {
   Opcode op;
   bool saturate = false, output = false; // An output register instead of a temporary one.
   unsigned index = 0, mask = 15;
   Source source[4];

   explicit Operation(Opcode opcode) : op(opcode) {}
};
struct Shader {
   bool vertex = false;
   uint32_t version = 0x50;
   int flags = -1; // None if negative.
   unsigned temps = 1;
   int position = -1; // The input of a pixel shader, or the output of a vertex shader.
   int vertexId = -1;
   unsigned input[16] = {}, output[16] = {}, buffer[14] = {}; // Lanes, and vectors.
   unsigned linear = 0, flat = 0; // Inputs without perspective correction, or interpolation.
   unsigned dynamic = 0; // Buffers which are read at a computed index.
   std::vector<unsigned> declared; // Inputs in this order.
   std::vector<Operation> operations;
   bool minimum = false; // Some operands ask for no more than minimum precision.
   Random notes{0};

   bool refactor() const { return flags >= 0 && flags & 0x800; }
   unsigned raw() const { return vertex ? 0xffff : flat; }
   std::vector<uint32_t> tokens() const;
   void print(const Inputs &in) const;
};

std::vector<uint32_t> Shader::tokens() const
{
   Random random = notes;
   std::vector<uint32_t> t{(vertex ? 0x10000u : 0) | version, 0};
   const auto precision = [&]() -> uint32_t { return !minimum || random.chance(40) ? 0 : random.chance(50) ? 0x4000 : 0x8000; };
   const auto declare = [&](uint32_t op, uint32_t operand, unsigned index, uint32_t small) {
      t.push_back(op + (small ? 1u << 24 : 0));
      t.push_back(operand | (small ? 1u << 31 : 0));
      if (small) t.push_back(small | 1);
      t.push_back(index);
   };
   if (flags >= 0) t.push_back(0x0100006a | uint32_t(flags));
   for (unsigned i = 0; i < 14; ++i)
      if (buffer[i]) t.insert(t.end(), {0x04000059 | (dynamic >> i & 1) << 11, 0x00208e46, i, buffer[i]});
   for (const unsigned i : declared) {
      const uint32_t lanes = 0x00101002 | input[i] << 4;
      if (int(i) == vertexId) t.insert(t.end(), {0x04000060, 0x00101012, i, 6});
      else if (vertex) declare(0x0300005f, lanes, i, precision());
      else if (int(i) == position) t.insert(t.end(), {0x04002064, lanes, i, 1});
      else declare(flat >> i & 1 ? 0x03000862 : linear >> i & 1 ? 0x03002062 : 0x03001062, lanes, i, precision());
   }
   for (unsigned i = 0; i < 16; ++i) {
      if (!output[i]) continue;
      if (vertex && int(i) == position) t.insert(t.end(), {0x04000067, 0x001020f2, i, 1});
      else declare(0x03000065, 0x00102002 | output[i] << 4, i, precision());
   }
   t.insert(t.end(), {0x02000068, temps});
   for (const Operation &o : operations) {
      const size_t at = t.size();
      t.push_back(0);
      const auto operand = [&](uint32_t token, uint32_t extension) {
         t.push_back(token | (extension ? 1u << 31 : 0));
         if (extension) t.push_back(extension | 1);
      };
      operand((o.output ? 0x00102002 : 0x00100002) | o.mask << 4, precision());
      t.push_back(o.index);
      for (unsigned i = 0; i < source_count(o.op); ++i) {
         const Source &s = o.source[i];
         const uint32_t small = precision();
         if (s.immediate()) {
            t.push_back(s.file == Source::Scalar ? 0x4001 : 0x4002);
            t.insert(t.end(), s.value, s.value + (s.file == Source::Scalar ? 1 : 4));
            continue;
         }
         operand((s.file == Source::Constant ? 0x00208000 : s.file == Source::Input ? 0x00101000 : 0x00100000) |
                 (s.single ? 0xa | (s.swizzle & 3) << 4 : 6 | s.swizzle << 4) | (!s.relative ? 0u : s.index ? 3u : 2u) << 25,
                 small | uint32_t(s.negate) << 6 | uint32_t(s.absolute) << 7);
         if (s.file == Source::Constant) t.push_back(s.buffer);
         if (!s.relative || s.index) t.push_back(s.index);
         if (s.relative) t.insert(t.end(), {(s.fromInput ? 0x0010100au : 0x0010000au) | s.addressLane << 4, s.address});
      }
      t[at] = o.op | (o.saturate ? 1u << 13 : 0) | uint32_t(t.size() - at) << 24;
   }
   t.push_back(0x0100003e);
   t[1] = uint32_t(t.size());
   return t;
}

void Shader::print(const Inputs &in) const
{
   const char *const lanes = "xyzw";
   printf("%s_%x_%x, flags %05x, position %d, linear %04x, flat %04x\n", vertex ? "vs" : "ps", version >> 4, version & 15,
          flags < 0 ? 0 : unsigned(flags), position, linear, flat);
   for (const Operation &o : operations) {
      printf("   %s%s %c%u.", name_of(o.op), o.saturate ? "_sat" : "", o.output ? 'o' : 'r', o.index);
      for (unsigned c = 0; c < 4; ++c) if (o.mask >> c & 1) putchar(lanes[c]);
      for (unsigned i = 0; i < source_count(o.op); ++i) {
         const Source &s = o.source[i];
         printf(", %s%s", s.negate ? "-" : "", s.absolute ? "|" : "");
         if (s.file == Source::Scalar) printf("l(%08x)", s.value[0]);
         else if (s.file == Source::Vector) printf("l(%08x,%08x,%08x,%08x)", s.value[0], s.value[1], s.value[2], s.value[3]);
         else {
            if (s.relative) printf("cb%u[%c%u.%c + %d].", s.buffer, s.fromInput ? 'v' : 'r', s.address, lanes[s.addressLane], int(s.index));
            else if (s.file == Source::Constant) printf("cb%u[%u].", s.buffer, s.index);
            else printf("%c%u.", s.file == Source::Temp ? 'r' : 'v', s.index);
            for (unsigned c = 0; c < (s.single ? 1 : 4); ++c) putchar(lanes[s.lane(c)]);
         }
         if (s.absolute) putchar('|');
      }
      putchar('\n');
   }
   for (unsigned i = 0; i < 14; ++i)
      if (dynamic >> i & 1) printf("   cb%u has %u vectors, %u of them bound\n", i, buffer[i], in.length[i]);
   for (const unsigned i : declared) {
      const uint32_t *const value = !vertex && int(i) == position ? in.position : in.attribute[i];
      if (int(i) == vertexId) printf("   v%u is vertex %u\n", i, in.vertex);
      else printf("   v%u is %08x %08x %08x %08x\n", i, value[0], value[1], value[2], value[3]);
   }
}

/* By the rules of Direct3D. Each lane remembers whether what went into it
 * leaves another result possible. */
struct Lane {
   uint32_t value;
   bool loose = false; // The bits of this NaN, or the sign of this zero.
   bool open = false; // Something else would be right as well.
   bool special = false; // Infinities or NaN are part of it.
};
struct Expected {
   Lane output[16][4] = {};

   Expected(const Shader &shader, const Inputs &in);

private:
   Lane temp[16][4] = {};

   static uint32_t input(const Shader &shader, const Inputs &in, unsigned index, unsigned lane)
   {
      if (int(index) == shader.vertexId) return in.vertex;
      return !shader.vertex && int(index) == shader.position ? in.position[lane] : in.attribute[index][lane];
   }
   Lane read(const Shader &shader, const Inputs &in, const Source &s, unsigned c) const;
};

Lane Expected::read(const Shader &shader, const Inputs &in, const Source &s, unsigned c) const
{
   const unsigned lane = s.lane(c);
   Lane from{0};
   switch (s.file) {
   case Source::Temp: from = temp[s.index][lane]; break;
   case Source::Constant: {
      uint32_t index = s.index;
      if (s.relative) {
         const Lane at = !s.fromInput ? temp[s.address][s.addressLane] : Lane{input(shader, in, s.address, s.addressLane)};
         from.open = at.open || at.loose;
         from.special = at.special;
         index += at.value;
         if (index >= std::min(in.length[s.buffer], shader.buffer[s.buffer])) break; // Reads zero.
      }
      from.value = in.buffer[s.buffer][index][lane];
      break;
   }
   case Source::Scalar: from.value = s.value[0]; break;
   case Source::Vector: from.value = s.value[c]; break;
   case Source::Input: from.value = input(shader, in, s.index, lane); break;
   }
   if (s.absolute) from.value &= 0x7fffffff;
   if (s.negate) from.value ^= 0x80000000;
   if (s.negate || s.absolute) { // That makes a number of it, also for a MOV.
      from.loose |= is_nan(from.value);
      from.open |= is_denormal(from.value);
   }
   return from;
}

/* One lane of the result. The sources are those of that lane, or of all lanes
 * that a dot product takes. */
Lane evaluate(Opcode op, const Lane (&from)[4][4], unsigned c, bool refactor)
{
   Lane to{0};
   bool extreme = false;
   const auto operand = [&](uint32_t value) -> double {
      to.special |= is_special(value);
      return number(flush(value));
   };
   const auto result = [&](double exact) {
      const float rounded = float(exact);
      to.open |= std::isfinite(exact) && double(rounded) != exact;
      to.special |= is_special(bits(rounded));
      extreme |= is_extreme(bits(rounded));
      return flush(bits(rounded));
   };
   // For a sum, before which it may be rounded and flushed, or not.
   const auto product = [&](uint32_t x, uint32_t y) {
      const double exact = operand(x) * operand(y);
      result(exact);
      to.open |= is_denormal(bits(float(exact)));
      return exact;
   };
   const unsigned dot = dot_lanes(op);
   for (unsigned i = 0; i < source_count(op); ++i) for (unsigned k = dot ? 0 : c; k < (dot ? dot : c + 1); ++k) {
      const Lane &lane = from[i][k];
      to.special |= lane.special;
      to.open |= lane.open || (lane.loose && (reads_integers(op) || (op == DIV && i == 1)));
      extreme |= is_extreme(lane.value);
   }
   const uint32_t a = from[0][c].value, b = from[1][c].value, d = from[2][c].value, e = from[3][c].value;
   switch (op) {
   case MOV: to.value = a; break;
   case ADD: to.value = result(operand(a) + operand(b)); break;
   case MUL: to.value = result(operand(a) * operand(b)); break;
   case MAD: to.value = result(product(a, b) + operand(d)); break;
   case DIV: {
      // The generated code multiplies by an approximation, which is exact for
      // a power of two if it is not so large that nothing is left.
      const uint32_t divisor = flush(b), inverse = bits(1 / number(divisor));
      to.open |= (!is_special(divisor) && divisor & 0x7fffff) || is_denormal(inverse);
      to.value = result(operand(a) * operand(inverse));
      break;
   }
   case DP2: case DP3: case DP4:
      for (unsigned k = 0; k < dot; ++k) {
         const double next = product(from[0][k].value, from[1][k].value);
         to.value = result(k ? number(to.value) + next : next);
      }
      break;
   case FMIN: case FMAX: {
      // The one that is a number if there is just one. It may be flushed.
      const bool less = operand(a) < operand(b);
      to.value = is_nan(a) || (!is_nan(b) && less == (op == FMAX)) ? b : a;
      to.open |= is_denormal(a) || is_denormal(b);
      break;
   }
   case SQRT: to.value = result(std::sqrt(operand(a))); break;
   case GE: to.value = operand(a) >= operand(b) ? ~0u : 0; break;
   case NE: to.value = operand(a) == operand(b) ? 0 : ~0u; break;
   case AND: to.value = a & b; break;
   case IADD: to.value = a + b; break;
   case ISHL: to.value = a << (b & 31); break;
   case UTOF: to.value = result(a); break;
   case ITOF: to.value = result(int32_t(a)); break;
   case BFI: {
      const uint32_t field = ((1u << (a & 31)) - 1) << (b & 31);
      to.value = (d << (b & 31) & field) | (e & ~field);
      break;
   }
   }
   // There may be nothing left of an operation such as x + 0, and another
   // order of others.
   if (is_arithmetic(op)) to.open |= extreme && refactor;
   to.loose = op == MOV ? from[0][c].loose : is_arithmetic(op) && (is_nan(to.value) || is_zero(to.value));
   return to;
}

Expected::Expected(const Shader &shader, const Inputs &in)
{
   for (const Operation &o : shader.operations) {
      const unsigned dot = dot_lanes(o.op), lanes = dot ? (1u << dot) - 1 : o.mask;
      Lane from[4][4] = {};
      for (unsigned i = 0; i < source_count(o.op); ++i)
         for (unsigned c = 0; c < 4; ++c) if (lanes >> c & 1) from[i][c] = read(shader, in, o.source[i], c);
      for (unsigned c = 0; c < 4; ++c) {
         if (!(o.mask >> c & 1)) continue;
         Lane to = evaluate(o.op, from, dot ? 0 : c, shader.refactor());
         if (o.saturate) {
            to.special |= is_nan(to.value);
            to.open |= is_denormal(to.value); // Only MOV leaves one.
            to.value = saturate(to.value);
            to.loose |= is_zero(to.value);
         }
         (o.output ? output : temp)[o.index][c] = to;
      }
   }
}

/* The generated code. */
class Maxwell {
public:
   uint32_t output[64][4] = {}; // Of a vertex shader, by address.
   std::string error;

   Maxwell(const tgd3d_gm20b_program &compiled, const Shader &source, const Inputs &inputs)
      : program(compiled), shader(source), in(inputs)
   {
      for (uint32_t &one : r) one = 0x7fc0dead; // A register without a value must not matter.
      p[7] = true;
      const unsigned count = program.code_bytes / 8;
      // Every fourth word has the scheduling of the next three.
      for (unsigned i = 0; error.empty(); ++i) {
         if (i >= count) {
            fail("runs past its end");
            break;
         }
         if (!(i & 3)) continue;
         word = program.code[i];
         top = unsigned(word >> 48);
         if (p[field(16, 3)] == bit(19)) continue;
         if (top >> 4 == 0xe30) break; // EXIT
         step();
      }
   }
   uint32_t get(unsigned reg) const { return reg == 255 ? 0 : r[reg]; }

private:
   const tgd3d_gm20b_program &program;
   const Shader &shader;
   const Inputs &in;
   uint32_t r[256] = {};
   bool p[8] = {};
   uint64_t word = 0;
   unsigned top = 0; // Its upper 16 bits.

   __attribute__((format(printf, 2, 3))) void fail(const char *text, ...)
   {
      char message[160] = {};
      va_list args;
      va_start(args, text);
      const int used = vsnprintf(message, sizeof(message), text, args);
      va_end(args);
      if (used >= 0 && size_t(used) < sizeof(message))
         snprintf(message + used, sizeof(message) - size_t(used), " at %016llx", static_cast<unsigned long long>(word));
      if (error.empty()) error = used < 0 ? "invalid instruction" : message;
   }
   uint32_t field(unsigned at, unsigned size) const { return uint32_t(word >> at & ((uint64_t(1) << size) - 1)); }
   bool bit(unsigned at) const { return word >> at & 1; }
   void put(unsigned reg, uint32_t value) { if (reg != 255) r[reg] = value; }

   /* Operands. The second one is a register, a word of a constant buffer, or
    * an immediate of 20 bits. */
   uint32_t constant(unsigned index, unsigned at)
   {
      if (!index) return at < 512 ? in.root[at] : (fail("reads word %u of the root table", at), 0);
      if (index < 2 || index > 15 || at / 4 >= program.cb_vectors[index - 2] || at / 4 >= 8)
         return fail("reads word %u of buffer %u", at, index), 0;
      return in.buffer[index - 2][at / 4][at % 4];
   }
   uint32_t constant() { return constant(field(34, 5), field(20, 14)); }
   uint32_t immediate(bool real) const
   {
      const uint32_t value = field(20, 19) | field(56, 1) << 19;
      return real ? value << 12 : value & 0x80000 ? value | 0xfff00000 : value;
   }
   uint32_t second(bool real)
   {
      return top >> 12 == 5 ? get(field(20, 8)) : top >> 12 == 4 ? constant() : immediate(real);
   }
   // Whether it is that instruction, given by its form with registers alone.
   bool is(unsigned form) const
   {
      return (top & 0xfff8) == form || (top & 0xfff8) == form - 0x1000 || (top & 0xfef8) == form - 0x2400;
   }
   static uint32_t modified(uint32_t value, bool absolute, bool negate)
   {
      return (absolute ? value & 0x7fffffff : value) ^ (negate ? 0x80000000 : 0);
   }
   static float real(uint32_t value, bool ftz) { return number(ftz ? flush(value) : value); }
   // A result, with what is done to it at last.
   void put(float value, bool ftz, bool sat)
   {
      const uint32_t b = ftz ? flush(bits(value)) : bits(value);
      put(field(0, 8), sat ? saturate(b) : b);
   }
   // Bits 0 to 2 of `condition` are less, equal and greater, 3 is unordered.
   static bool holds(unsigned condition, float a, float b)
   {
      return condition >> (std::isnan(a) || std::isnan(b) ? 3 : a < b ? 0 : a == b ? 1 : 2) & 1;
   }
   static bool combine(unsigned how, bool a, bool b) { return how == 0 ? a && b : how == 1 ? a || b : a != b; }

   void step()
   {
      const unsigned d = field(0, 8), a = field(8, 8);
      const bool setp = (top & 0xfff0) == 0x5bb0 || (top & 0xfff0) == 0x4bb0 || (top & 0xfef0) == 0x36b0;
      if (top >= 0x3000 && top < 0x6000 && !setp && bit(47)) return fail("writes condition codes");

      if ((top & 0xfff8) == 0x50b0) { // NOP
      } else if ((top & 0xfff0) == 0x0100) { // MOV32I
         put(d, field(20, 32));
         if (field(12, 4) != 15) fail("moves some bytes");
      } else if (is(0x5c98) && top >> 12 != 3) { // MOV
         put(d, second(false));
         if (field(39, 4) != 15) fail("moves some bytes");
      } else if (is(0x5c58)) { // FADD
         const bool ftz = bit(44);
         put(real(modified(get(a), bit(46), bit(48)), ftz) + real(modified(second(true), bit(49), bit(45)), ftz), ftz, bit(50));
      } else if ((top & 0xfc00) == 0x0800) { // FADD32I
         const bool ftz = bit(55);
         put(real(modified(get(a), bit(54), bit(56)), ftz) + real(modified(field(20, 32), bit(57), bit(53)), ftz), ftz, false);
      } else if (is(0x5c68)) { // FMUL
         const unsigned scale = field(41, 3);
         const float factor = scale < 4 ? 1.0f / float(1 << scale) : float(1 << (7 - scale));
         if (field(44, 2) > 1 || field(39, 2)) return fail("multiplies in another mode");
         put(real(get(a), bit(44)) * factor * real(modified(second(true), false, bit(48)), bit(44)), bit(44), bit(50));
      } else if ((top & 0xff00) == 0x1e00) { // FMUL32I
         if (bit(54)) return fail("multiplies in another mode");
         put(real(get(a), bit(53)) * real(field(20, 32), bit(53)), bit(53), bit(55));
      } else if ((top & 0xff80) == 0x5980 || (top & 0xff80) == 0x5180 || (top & 0xff80) == 0x4980 || (top & 0xfe80) == 0x3280) { // FFMA
         const bool ftz = bit(53), swapped = (top & 0xff80) == 0x5180; // The constant is the last operand.
         const uint32_t b = swapped ? get(field(39, 8)) : second(true), c = swapped ? constant() : get(field(39, 8));
         if (bit(54) || field(51, 2)) return fail("multiplies in another mode");
         put(std::fma(real(get(a), ftz), real(modified(b, false, bit(48)), ftz), real(modified(c, false, bit(49)), ftz)), ftz, bit(50));
      } else if ((top & 0xfc00) == 0x0c00) { // FFMA32I
         const bool ftz = bit(53);
         if (bit(54)) return fail("multiplies in another mode");
         put(std::fma(real(get(a), ftz), real(modified(field(20, 32), false, bit(56)), ftz), real(modified(get(d), false, bit(57)), ftz)), ftz, bit(55));
      } else if ((top & 0xfff8) == 0x5080) { // MUFU
         const float x = real(modified(get(a), bit(46), bit(48)), true);
         const unsigned what = field(20, 4);
         if (what != 4 && what != 5 && what != 8) return fail("has function %u", what);
         put(what == 4 ? 1 / x : what == 5 ? 1 / std::sqrt(x) : std::sqrt(x), true, bit(50));
      } else if (is(0x5c60)) { // FMNMX
         const uint32_t x = modified(get(a), bit(46), bit(48)), y = modified(second(true), bit(49), bit(45));
         const bool least = p[field(39, 3)] != bit(42), less = real(x, bit(44)) < real(y, bit(44));
         put(number(is_nan(x) || (!is_nan(y) && less != least) ? y : x), bit(44), false);
      } else if (is(0x5ca8)) { // F2F
         if (field(8, 4) != 10 || field(39, 4)) return fail("rounds or converts");
         put(number(modified(second(true), bit(49), bit(45))), bit(44), bit(50));
      } else if (is(0x5cb8)) { // I2F
         const uint32_t value = second(false);
         if (field(8, 4) != 10 || field(39, 2) || field(41, 2) || bit(49) || bit(45)) return fail("converts something else");
         put(bit(13) ? float(int32_t(value)) : float(value), false, false);
      } else if ((top & 0xff00) == 0x5800 || (top & 0xff00) == 0x4800 || (top & 0xfe00) == 0x3000) { // FSET
         const bool ftz = bit(55);
         const float x = real(modified(get(a), bit(54), bit(43)), ftz), y = real(modified(second(true), bit(44), bit(53)), ftz);
         const bool set = combine(field(45, 2), holds(field(48, 4), x, y), p[field(39, 3)] != bit(42));
         put(d, !set ? 0 : bit(52) ? bits(1) : ~0u);
      } else if (setp) { // FSETP
         const bool ftz = bit(47);
         const float x = real(modified(get(a), bit(7), bit(43)), ftz), y = real(modified(second(true), bit(44), bit(6)), ftz);
         const bool set = combine(field(45, 2), holds(field(48, 4), x, y), p[field(39, 3)] != bit(42));
         if (field(0, 3) != 7) return fail("sets two predicates");
         if (field(3, 3) != 7) p[field(3, 3)] = set;
      } else if (is(0x5c40) || (top & 0xfc00) == 0x0400) { // LOP, LOP32I
         const bool wide = (top & 0xfc00) == 0x0400;
         const uint32_t x = get(a) ^ (bit(wide ? 55 : 39) ? ~0u : 0), y = (wide ? field(20, 32) : second(false)) ^ (bit(wide ? 56 : 40) ? ~0u : 0);
         const unsigned how = field(wide ? 53 : 41, 2);
         if (!wide && field(48, 3) != 7) return fail("sets a predicate");
         put(d, how == 0 ? x & y : how == 1 ? x | y : how == 2 ? x ^ y : y);
      } else if ((top & 0xfff0) == 0x5b50 || (top & 0xfff0) == 0x4b50 || (top & 0xfef0) == 0x3650 ||
                 (top & 0xfff0) == 0x5b60 || (top & 0xfff0) == 0x4b60 || (top & 0xfef0) == 0x3660) { // ISET, ISETP
         const uint32_t x = get(a), y = second(false), sign = bit(48) ? 0x80000000 : 0;
         const bool less = (x ^ sign) < (y ^ sign);
         const bool set = combine(field(45, 2), field(49, 3) >> (less ? 0 : x == y ? 1 : 2) & 1, p[field(39, 3)] != bit(42));
         if (bit(43)) return fail("compares in another mode");
         if ((top & 0x70) == 0x50) {
            put(d, !set ? 0 : bit(44) ? bits(1) : ~0u);
         } else {
            if (field(0, 3) != 7) return fail("sets two predicates");
            if (field(3, 3) != 7) p[field(3, 3)] = set;
         }
      } else if (is(0x5c20)) { // IMNMX
         const uint32_t x = get(a), y = second(false), sign = bit(48) ? 0x80000000 : 0;
         if (field(43, 2)) return fail("compares in another mode");
         put(d, ((x ^ sign) < (y ^ sign)) == (p[field(39, 3)] != bit(42)) ? x : y);
      } else if (is(0x5c18)) { // ISCADD
         const uint32_t x = get(a) << field(39, 5), y = second(false);
         put(d, (bit(49) ? 0 - x : x) + (bit(48) ? 0 - y : y));
      } else if (is(0x5c10)) { // IADD
         const uint32_t x = get(a), y = second(false);
         if (bit(50) || bit(43)) return fail("adds in another mode");
         put(d, (bit(49) ? 0 - x : x) + (bit(48) ? 0 - y : y));
      } else if ((top & 0xfe00) == 0x1c00) { // IADD32I
         put(d, (bit(56) ? 0 - get(a) : get(a)) + field(20, 32));
      } else if (is(0x5c48) || is(0x5c28)) { // SHL, SHR
         const bool left = is(0x5c48);
         uint32_t by = second(false);
         if (!left && bit(48)) return fail("shifts signed values");
         if (bit(39)) by &= 31;
         put(d, by > 31 ? 0 : left ? get(a) << by : get(a) >> by);
      } else if (is(0x5c00)) { // BFE
         const uint32_t what = second(false), from = what & 255, size = what >> 8 & 255;
         if (bit(48) || bit(40)) return fail("extracts signed values");
         const uint32_t value = from > 31 ? 0 : get(a) >> from;
         put(d, size > 31 ? value : value & ((1u << size) - 1));
      } else if ((top & 0xfff8) == 0x5bf0 || (top & 0xfff8) == 0x53f0 || (top & 0xfff8) == 0x4bf0 || (top & 0xfef8) == 0x36f0) { // BFI
         const bool swapped = (top & 0xfff8) == 0x53f0;
         const uint32_t what = swapped ? get(field(39, 8)) : second(false), base = swapped ? constant() : get(field(39, 8));
         const uint32_t to = what & 255, size = what >> 8 & 255;
         const uint32_t mask = to > 31 ? 0 : (size > 31 ? ~0u : (1u << size) - 1) << to;
         put(d, to > 31 ? base : (get(a) << to & mask) | (base & ~mask));
      } else if ((top & 0xff00) == 0xe000) {
         interpolate(d, a);
      } else if ((top & 0xfff8) == 0xefd8) { // ALD
         const unsigned address = field(20, 10), count = field(47, 2) + 1;
         if (count > 1 && d + count > 255) return fail("attribute vector overlaps RZ");
         if (a != 255) return fail("reads an attribute by index");
         for (unsigned i = 0; i < count; ++i) put(d + i, attribute(address + 4 * i));
      } else if ((top & 0xfff8) == 0xeff0) { // AST
         const unsigned address = field(20, 10), count = field(47, 2) + 1;
         if (count > 1 && d + count > 255) return fail("attribute vector overlaps RZ");
         if (a != 255) return fail("writes an output by index");
         for (unsigned i = 0; i < count; ++i) {
            const unsigned at = address + 4 * i, lane = (at - 0x40) / 4;
            if (at < 0x70 || at >= 0x180 || !(program.sph[13 + lane / 32] >> lane % 32 & 1)) return fail("writes %x, which its header lacks", at);
            output[at / 16][at / 4 % 4] = get(d + i);
         }
      } else if ((top & 0xffc0) == 0xef80) { // LDC
         const uint32_t at = get(a) + field(20, 16), size = field(48, 3), count = size < 4 || size > 6 ? 0 : 1 << (size - 4);
         if (count > 1 && d + count > 255) return fail("constant load overlaps RZ");
         if (!count || at % (4 * count) || field(44, 2)) return fail("loads %u words from %x", count, at);
         for (unsigned i = 0; i < count; ++i) put(d + i, constant(field(36, 5), at / 4 + i));
      } else {
         fail("has an instruction which is not known here");
      }
   }
   // IPA
   void interpolate(unsigned d, unsigned a)
   {
      const unsigned address = field(28, 10), mode = field(54, 2);
      uint32_t value;
      if (shader.vertex || a != 255 || field(52, 2) || field(47, 3) != 7) return fail("interpolates in another mode");
      if (address >= 0x70 && address < 0x80) {
         const unsigned lane = (address - 0x70) / 4;
         if (mode) return fail("interpolates the position with perspective");
         if (!(program.sph[5] >> (28 + lane) & 1)) return fail("reads lane %u of the position, which its header lacks", lane);
         value = lane == 3 ? bits(1 / number(in.position[3])) : in.position[lane];
      } else if (address >= 0x80 && address < 0x180) {
         const unsigned index = (address - 0x80) / 16, lane = address / 4 % 4;
         const bool flat = shader.flat >> index & 1, linear = shader.linear >> index & 1;
         if (mode != (flat ? 2 : linear ? 0 : 1) ||
             (program.sph[6 + index / 4] >> (8 * (index % 4) + 2 * lane) & 3) != (flat ? 1 : linear ? 3 : 2))
            return fail("interpolates input %u in another way than declared", index);
         value = in.attribute[index][lane];
         if (flat || linear) {
            if (field(20, 8) != 255) return fail("multiplies an input by the position");
         } else { // What the hardware has is divided by w.
            value = bits((is_special(value) ? number(value) : number(value) / number(in.position[3])) * number(get(field(20, 8))));
         }
      } else {
         return fail("interpolates %x", address);
      }
      put(d, bit(51) ? saturate(value) : value);
   }
   uint32_t attribute(unsigned address)
   {
      if (address == 0x2fc && program.sph[10] >> 31) return in.vertex + in.base;
      const unsigned index = (address - 0x80) / 16, lane = address / 4 % 4;
      if (address < 0x80 || address >= 0x180 || !(program.sph[6 + index / 8] >> (4 * (index % 8) + lane) & 1))
         return fail("reads %x, which its header lacks", address), 0;
      return in.attribute[index][lane];
   }
};

/* Random programs in which every lane that is read has been written. */
class Generator {
public:
   Generator(Random &source, bool vertexShader) : random(source)
   {
      static const int flags[] = {-1, 0, 0x800, 0x10000, 0x10800};
      shader.vertex = vertexShader;
      shader.version = random.chance(70) ? 0x50 : random.chance(50) ? 0x41 : 0x40;
      shader.flags = flags[random.below(5)];
      shader.temps = 1 + random.below(6);
      shader.minimum = shader.flags >= 0 && shader.flags & 0x10000 && random.chance(50);
      declare();
      for (unsigned i = 2 + random.below(14); i--; ) random.chance(12) ? chain() : operation();
      finish();
      shader.notes = {random.next()};
   }
   Shader shader;

private:
   Random &random;
   unsigned written[16] = {}, stored[16] = {}; // Lanes of temporary and output registers.
   unsigned small[16] = {}; // Those which may well be an index.
   unsigned last = 0, lastMask = 0; // The latest result. Chains are what the compiler looks for.

   void declare()
   {
      for (unsigned count = 1 + random.below(3); count--; ) {
         unsigned i;
         do i = random.below(16); while (shader.input[i] || int(i) == shader.vertexId);
         shader.declared.push_back(i);
         if (shader.vertex && shader.vertexId < 0 && random.chance(30)) {
            shader.vertexId = int(i);
            continue;
         }
         shader.input[i] = 1 + random.below(15);
         if (shader.vertex) continue;
         if (shader.position < 0 && random.chance(40)) shader.position = int(i);
         else if (random.chance(50)) (random.chance(50) ? shader.flat : shader.linear) |= 1u << i;
      }
      for (unsigned count = random.below(4); count--; ) {
         const unsigned i = random.below(14);
         shader.buffer[i] = 1 + random.below(8);
         if (shader.vertex && random.chance(60)) shader.dynamic |= 1u << i;
      }
      if (shader.vertex) {
         for (unsigned count = random.below(3); count--; ) shader.output[random.below(16)] = 1 + random.below(15);
         shader.position = int(random.below(16));
      }
      shader.output[shader.vertex ? shader.position : 0] = 15;
   }

   // One of the lanes in that mask.
   unsigned lane_of(unsigned mask)
   {
      for (;;) if (const unsigned c = random.below(4); mask >> c & 1) return c;
   }
   Source immediate(bool scalar)
   {
      Source s;
      s.file = scalar ? Source::Scalar : Source::Vector;
      for (uint32_t &value : s.value)
         value = random.chance(35) ? 0 : random.chance(40) ? bits(1) : random.chance(10) ? ~0u :
                 random.chance(10) ? random.next() & 0x807fffff : any_value(random, random.chance(20));
      return s;
   }
   Source immediate(uint32_t value)
   {
      Source s = immediate(random.chance(50));
      for (uint32_t &one : s.value) one = value;
      return s;
   }
   // The compiler has several ways to merge factors like these.
   Source factor()
   {
      static const float factors[] = {0.125f, 0.25f, 0.5f, 2, 4, 8, -0.5f, -2};
      return immediate(bits(factors[random.below(8)]));
   }
   void modify(Source &s)
   {
      if (!random.chance(30)) return;
      s.negate = random.chance(60);
      s.absolute = !s.negate || random.chance(50);
   }
   // An index out of a register, which had better be a small number.
   bool find_index(Source &s)
   {
      for (unsigned tries = 0; tries < 8; ++tries) {
         const bool input = random.chance(40);
         const unsigned from = input ? shader.declared[random.below(uint32_t(shader.declared.size()))] : random.below(shader.temps);
         const unsigned have = !input ? small[from] : int(from) == shader.vertexId ? 1 : random.chance(10) ? shader.input[from] : 0;
         if (!have) continue;
         s = Source();
         s.file = input ? Source::Input : Source::Temp;
         s.index = from;
         s.single = true;
         s.swizzle = lane_of(have);
         return true;
      }
      return false;
   }
   void relative(Source &s)
   {
      Source at;
      if (!find_index(at)) return;
      s.relative = true;
      s.fromInput = at.file == Source::Input;
      s.address = at.index;
      s.addressLane = at.swizzle;
      s.index = random.chance(40) ? 0 : random.below(8) - 3;
   }
   // For these lanes of an operation.
   Source source(unsigned lanes, bool real)
   {
      for (unsigned tries = 0; tries < 40; ++tries) {
         const unsigned kind = random.below(10);
         Source s;
         unsigned have;
         if (kind < 5) {
            s.index = lastMask && random.chance(40) ? last : random.below(shader.temps);
            have = written[s.index];
         } else if (kind < 7) {
            s.file = Source::Input;
            s.index = shader.declared[random.below(uint32_t(shader.declared.size()))];
            have = shader.input[s.index];
            if (int(s.index) == shader.vertexId) {
               if (real) continue;
               s.swizzle = 0;
               s.single = random.chance(50);
               return s;
            }
         } else if (kind < (shader.dynamic ? 9u : 8u)) {
            s.file = Source::Constant;
            s.buffer = random.below(14);
            have = shader.buffer[s.buffer] ? 15 : 0;
            if (have) s.index = random.below(shader.buffer[s.buffer]);
            if (shader.dynamic >> s.buffer & 1 && random.chance(75)) relative(s);
         } else {
            return immediate(random.chance(50));
         }
         if (!have) continue;
         s.single = random.chance(25);
         if (s.single) {
            s.swizzle = lane_of(have);
         } else if ((lanes & ~have) || random.chance(75)) {
            s.swizzle = 0;
            for (unsigned c = 0; c < 4; ++c) s.swizzle |= (lanes >> c & 1 || random.chance(50) ? lane_of(have) : random.below(4)) << 2 * c;
         }
         if (real) modify(s);
         return s;
      }
      return immediate(false);
   }
   void operation()
   {
      static const Opcode kinds[] = {
         MOV, MOV, MOV, ADD, ADD, MUL, MUL, MUL, MAD, MAD, MAD, DIV, DIV, DP2, DP3, DP4,
         GE, GE, GE, NE, NE, NE, AND, AND, AND, BFI, IADD, ISHL, ISHL, ITOF, UTOF, FMIN, FMIN, FMAX, FMAX, SQRT, SQRT,
      };
      Operation o(kinds[random.below(sizeof(kinds) / sizeof(*kinds))]);
      if (o.op == BFI && shader.version != 0x50) return;
      o.saturate = (is_arithmetic(o.op) || o.op == MOV) && random.chance(12);
      o.index = random.below(shader.temps);
      o.mask = random.chance(30) ? 15 : lastMask && random.chance(50) ? lastMask : 1 + random.below(15);
      if (shader.vertex && random.chance(15)) {
         const unsigned i = random.below(16);
         if (o.mask & shader.output[i]) {
            o.output = true;
            o.index = i;
            o.mask &= shader.output[i];
         }
      }
      const unsigned dot = dot_lanes(o.op), lanes = dot ? (1u << dot) - 1 : o.mask;
      for (unsigned i = 0; i < source_count(o.op); ++i) o.source[i] = source(lanes, !reads_integers(o.op));
      const bool index = !o.output && random.chance(shader.dynamic ? 60 : 20) && (o.op == AND || (o.op == IADD && find_index(o.source[0])));
      if (index) o.source[1] = immediate(o.op == AND ? random.below(8) : random.below(4) - 1);
      if (o.op == MUL && random.chance(40)) o.source[random.below(2)] = factor();
      if ((o.op == FMIN || o.op == FMAX || o.op == ADD) && random.chance(20)) { // Or operands which are alike.
         o.source[1] = o.source[0];
         if (!o.source[1].immediate() && random.chance(50)) o.source[1].negate ^= true;
      }
      if (o.op == ISHL) o.source[1] = immediate(random.below(32));
      if (o.op == BFI) {
         const uint32_t at = random.below(32);
         o.source[0] = immediate(1 + random.below(at ? 32 - at : 31));
         o.source[1] = immediate(at);
      }
      append(o, index);
   }
   void append(const Operation &o, bool index)
   {
      if (!o.output) {
         small[o.index] = index ? small[o.index] | o.mask : small[o.index] & ~o.mask;
         last = o.index;
         lastMask = o.mask;
      }
      (o.output ? stored : written)[o.index] |= o.mask;
      shader.operations.push_back(o);
   }
   // One lane of a temporary register gets the result.
   Source append(Opcode op, const Source &a, const Source &b)
   {
      Operation o(op);
      Source result;
      result.single = true;
      result.swizzle = random.below(4);
      result.index = o.index = random.below(shader.temps);
      o.mask = 1u << result.swizzle;
      o.source[0] = a;
      o.source[1] = b;
      append(o, false);
      return result;
   }
   // What the compiler makes one instruction of: products of scaled values and
   // of constants which it learns late, and sums of shifted values.
   void chain()
   {
      Source part[2];
      if (random.chance(30)) {
         part[0] = source(15, false);
         for (unsigned i = 0; i < 2; ++i) part[0] = append(ISHL, part[0], immediate(random.below(32)));
         part[1] = source(15, false);
         const unsigned first = random.below(2);
         append(IADD, part[first], part[1 - first]);
         return;
      }
      for (Source &one : part) {
         const bool constant = random.chance(30);
         one = constant ? immediate(true) : source(15, true);
         one = append(constant ? MOV : MUL, one, factor());
         modify(one);
      }
      part[0] = append(MUL, part[0], part[1]);
      if (random.chance(50)) append(MUL, part[0], factor());
   }
   // What the outputs still lack comes from as many written lanes as possible.
   void finish()
   {
      for (unsigned i = 0; i < 16; ++i) {
         for (unsigned rest = shader.output[i] & ~stored[i]; rest; ) {
            Operation o(MOV);
            o.output = true;
            o.index = i;
            o.mask = random.chance(40) ? rest & (0 - rest) : rest;
            Source &s = o.source[0];
            s = immediate(false);
            for (unsigned tries = 0; tries < 12; ++tries) {
               const unsigned from = random.below(shader.temps);
               if (!written[from]) continue;
               s = Source();
               s.index = from;
               s.swizzle = 0;
               for (unsigned c = 0; c < 4; ++c) s.swizzle |= lane_of(written[from]) << 2 * c;
               break;
            }
            shader.operations.push_back(o);
            rest &= ~o.mask;
         }
      }
   }
};

/* The first output which is wrong, and how many were looked at. */
struct Verdict {
   enum { Right, Wrong, Refused, Broken } what = Right;
   unsigned index = 0, lane = 0;
   uint32_t want = 0, got = 0;
   bool special = false;
   unsigned compared = 0, open = 0;
   std::string error;
};
Verdict compare(const Shader &shader, const tgd3d_gm20b_program &program, const Inputs &in)
{
   Verdict verdict;
   const Expected expected(shader, in);
   const Maxwell maxwell(program, shader, in);
   if (!maxwell.error.empty()) {
      verdict.what = Verdict::Broken;
      verdict.error = maxwell.error;
      return verdict;
   }
   for (unsigned i = 0; i < 16; ++i) for (unsigned c = 0; c < 4; ++c) {
      if (!(shader.output[i] >> c & 1)) continue;
      const Lane &lane = expected.output[i][c];
      if (lane.open || (lane.special && shader.refactor())) {
         ++verdict.open;
         continue;
      }
      ++verdict.compared;
      const uint32_t got = !shader.vertex ? maxwell.get(c) : maxwell.output[int(i) == shader.position ? 7 : 8 + i][c];
      if (lane.value == got || (is_nan(lane.value) && is_nan(got)) || (is_zero(lane.value) && is_zero(got))) continue;
      verdict.what = Verdict::Wrong;
      verdict.index = i;
      verdict.lane = c;
      verdict.want = lane.value;
      verdict.got = got;
      verdict.special = lane.special;
      return verdict;
   }
   return verdict;
}
bool compile(const Shader &shader, tgd3d_gm20b_program &program)
{
   const std::vector<uint32_t> tokens = shader.tokens();
   return tgd3d_gm20b_compile_dxbc(tokens.data(), uint32_t(tokens.size()), shader.vertex, &program);
}
Verdict compare(const Shader &shader, const Inputs &in)
{
   tgd3d_gm20b_program program{};
   if (compile(shader, program)) return compare(shader, program, in);
   Verdict verdict;
   verdict.what = Verdict::Refused;
   return verdict;
}

/* Exercise the lowering and folding regressions independently of random
 * coverage. Check the named result in both models, including strict INF. */
bool fixed_programs()
{
   auto lane = [](Source::File file, unsigned index, unsigned channel) {
      Source s;
      s.file = file;
      s.index = index;
      s.single = true;
      s.swizzle = channel;
      return s;
   };
   auto literal = [](uint32_t word) {
      Source s;
      s.file = Source::Scalar;
      s.value[0] = word;
      return s;
   };
   const Source x = lane(Source::Input, 1, 0), y = lane(Source::Input, 1, 1);
   const Source a = lane(Source::Temp, 0, 0), b = lane(Source::Temp, 0, 1);
   const Source c = lane(Source::Temp, 0, 2), result = lane(Source::Temp, 1, 0);
   auto op = [](Opcode code, Source destination, Source lhs, Source rhs = {}, bool sat = false) {
      Operation o(code);
      o.index = destination.index;
      o.mask = 1u << destination.swizzle;
      o.saturate = sat;
      o.source[0] = lhs;
      o.source[1] = rhs;
      return o;
   };
   unsigned passed = 0;
   auto check = [&](const char *name, bool refactor, std::vector<Operation> body,
                    float left, float right, uint32_t want) {
      Shader shader;
      shader.version = 0x40;
      shader.flags = refactor ? 0x800 : 0;
      shader.temps = 2;
      shader.input[1] = 3;
      shader.declared = {1};
      shader.output[0] = 15;
      Operation out(MOV);
      out.output = true;
      out.source[0] = result;
      body.push_back(out);
      shader.operations.swap(body);
      Random random{1};
      Inputs in(random, false, 0);
      in.attribute[1][0] = bits(left);
      in.attribute[1][1] = bits(right);
      tgd3d_gm20b_program program{};
      if (!compile(shader, program)) {
         printf("%s refused\n", name);
         return;
      }
      const Expected expected(shader, in);
      const Maxwell actual(program, shader, in);
      for (unsigned k = 0; k < 4; ++k) {
         if (!actual.error.empty() || actual.get(k) != want || expected.output[0][k].value != want) {
            printf("%s channel %u expected %08x, DXBC %08x, Maxwell %08x %s\n",
                   name, k, want, expected.output[0][k].value, actual.get(k), actual.error.c_str());
            return;
         }
      }
      ++passed;
   };
   const Source zero = literal(0), three = literal(3), two = literal(bits(2));
   check("uint then saturate", false, {op(GE, a, x, zero), op(AND, b, a, three), op(UTOF, c, b),
         op(MOV, result, c, {}, true)}, 1, 1, bits(1));
   check("integer add then saturate", false, {op(IADD, a, x, literal(0x00800000)),
         op(MOV, result, a, {}, true)}, 1, 1, bits(1));
   check("minimum after int", false, {op(GE, a, x, zero), op(AND, b, a, three), op(ITOF, c, b),
         op(FMIN, result, c, c, true)}, 1, 1, bits(1));
   check("maximum after uint", false, {op(GE, a, x, zero), op(AND, b, a, three), op(UTOF, c, b),
         op(FMAX, result, c, c, true)}, 1, 1, bits(1));
   check("strict reciprocal", false, {op(DIV, result, literal(bits(1)), literal(0x00400000))},
         1, 1, 0x7f800000);
   check("two scaled products", true, {op(MUL, a, x, two), op(MUL, b, y, two),
         op(MUL, result, a, b)}, 3, 5, bits(60));
   check("rescale product", true, {op(MUL, a, x, two), op(MUL, b, a, y),
         op(MUL, result, b, literal(bits(4)))}, 3, 5, bits(120));
   Source abs = a;
   abs.absolute = true;
   check("modified first source", true, {op(MOV, a, literal(bits(-1.5f))), op(MUL, b, x, two),
         op(MUL, result, abs, b)}, 5, 7, bits(15));
   abs.negate = true;
   check("modified second source", true, {op(MOV, a, literal(bits(1.5f))), op(MUL, b, x, two),
         op(MUL, result, b, abs)}, 5, 7, bits(-15));
   check("combined shift exceeds width", false, {op(ISHL, a, x, literal(20)),
         op(ISHL, b, a, literal(20)), op(IADD, result, b, y)}, number(0x40400001), 5, bits(5));
   printf("%u of 10 exact arithmetic cases passed\n", passed);
   return passed == 10;
}

/* A reduced test must still write the declared output and define every
 * temporary it uses, including a relative buffer index. */
bool defined_lanes(const Shader &shader)
{
   unsigned written[16] = {}, stored[16] = {};
   for (const auto &o : shader.operations) {
      const unsigned dot = dot_lanes(o.op);
      const unsigned lanes = dot ? (1u << dot) - 1 : o.mask;
      for (unsigned i = 0; i < source_count(o.op); ++i) {
         const Source &s = o.source[i];
         if (s.relative && !s.fromInput && !(written[s.address] >> s.addressLane & 1))
            return false;
         if (s.file != Source::Temp) continue;
         for (unsigned c = 0; c < 4; ++c)
            if ((lanes >> c & 1) && !(written[s.index] >> s.lane(c) & 1))
               return false;
      }
      (o.output ? stored : written)[o.index] |= o.mask;
   }
   for (unsigned i = 0; i < 16; ++i)
      if (stored[i] != shader.output[i]) return false;
   return true;
}

/* Takes away whatever is not needed for the difference. */
void reduce(Shader &shader, const Inputs &in)
{
   const Verdict first = compare(shader, in);
   bool changed;
   const auto attempt = [&](auto &&change) {
      Shader smaller = shader;
      change(smaller);
      if (!defined_lanes(smaller)) return;
      const Verdict verdict = compare(smaller, in);
      if (verdict.what != first.what || verdict.special != first.special ||
          verdict.index != first.index || verdict.lane != first.lane || verdict.error != first.error) return;
      shader = smaller;
      changed = true;
   };
   do {
      changed = false;
      for (size_t i = shader.operations.size(); i--; ) attempt([&](Shader &s) { s.operations.erase(s.operations.begin() + long(i)); });
      for (size_t i = 0; i < shader.operations.size(); ++i) {
         for (unsigned c = 0; c < 4; ++c) {
            const unsigned mask = shader.operations[i].mask;
            if (mask >> c & 1 && mask != 1u << c) attempt([&](Shader &s) { s.operations[i].mask &= ~(1u << c); });
         }
         if (shader.operations[i].saturate) attempt([&](Shader &s) { s.operations[i].saturate = false; });
         for (unsigned k = 0; k < source_count(shader.operations[i].op); ++k) {
            if (shader.operations[i].source[k].negate) attempt([&](Shader &s) { s.operations[i].source[k].negate = false; });
            if (shader.operations[i].source[k].absolute) attempt([&](Shader &s) { s.operations[i].source[k].absolute = false; });
            for (const uint32_t value : {0u, bits(1), ~0u}) {
               if (shader.operations[i].source[k].file == Source::Scalar) break;
               attempt([&](Shader &s) {
                  Source &source = s.operations[i].source[k];
                  source = Source();
                  source.file = Source::Scalar;
                  for (uint32_t &one : source.value) one = value;
               });
            }
         }
      }
   } while (changed);
}

/* False after a program which does something else than Direct3D asks for. */
bool random_programs(unsigned programs, unsigned first, bool vertex)
{
   unsigned executed = 0;
   unsigned long long compared = 0, open = 0;
   for (unsigned sample = 0; sample < programs; ++sample) {
      const unsigned seed = first + sample;
      Random random{seed * uint64_t(7919) + (vertex ? 5 : 13)};
      const Shader shader = Generator(random, vertex).shader;
      // Longer ones than the compiler takes are left out.
      if (shader.operations.size() > 48 || shader.tokens().size() > 256) continue;
      if (!defined_lanes(shader)) {
         printf("seed %u uses an undefined lane\n", seed);
         return false;
      }
      ++executed;
      tgd3d_gm20b_program program{};
      if (!compile(shader, program)) {
         const Inputs in(random, false, 0);
         printf("seed %u: refused\n", seed);
         shader.print(in);
         return false;
      }
      for (unsigned i = 0; i < 12; ++i) {
         const Inputs in(random, i >= 4, shader.raw());
         Verdict verdict = compare(shader, program, in);
         compared += verdict.compared;
         open += verdict.open;
         if (verdict.what == Verdict::Right) continue;
         Shader smaller = shader;
         reduce(smaller, in);
         verdict = compare(smaller, in);
         printf("seed %u: ", seed);
         if (verdict.what == Verdict::Broken) printf("the program %s\n", verdict.error.c_str());
         else printf("o%u.%c is %08x instead of %08x\n", verdict.index, "xyzw"[verdict.lane], verdict.got, verdict.want);
         smaller.print(in);
         return false;
      }
   }
   printf("%u/%u programs for %s, %llu results compared, %llu left open\n",
          executed, programs, vertex ? "vertices" : "pixels", compared, open);
   return compared > open; // Else this would not test much.
}

/* Valid programs with a few changed words. The sanitizers watch what the
 * compiler reads; a refused program leaves the result as it was. */
bool damaged_programs(unsigned programs)
{
   unsigned accepted = 0, refused = 0;
   for (unsigned seed = 1; seed <= programs; ++seed) {
      Random random{seed * uint64_t(104729) + 7};
      const std::vector<uint32_t> valid = Generator(random, random.chance(30)).shader.tokens();
      for (unsigned variant = 0; variant < 8; ++variant) {
         std::vector<uint32_t> tokens = valid;
         for (unsigned changes = 1 + random.below(3); changes--; ) {
            uint32_t &word = tokens[random.below(uint32_t(tokens.size()))];
            switch (random.below(5)) {
            case 0: word ^= 1u << random.below(32); break;
            case 1: word = random.next(); break;
            case 2: word = tokens[random.below(uint32_t(tokens.size()))]; break;
            case 3: word = random.below(20); break;
            case 4: word = 1 | random.below(4) << 14 | random.below(4) << 6; break;
            }
         }
         if (random.chance(20)) tokens.resize(1 + random.below(uint32_t(tokens.size())));
         if (tokens.size() > 1 && random.chance(90)) tokens[1] = uint32_t(tokens.size());
         tokens.shrink_to_fit();
         tgd3d_gm20b_program program, before;
         memset(&program, 0x5a, sizeof(program));
         memcpy(&before, &program, sizeof(program));
         if (tgd3d_gm20b_compile_dxbc(tokens.data(), uint32_t(tokens.size()), tokens[0] >> 16, &program)) {
            ++accepted;
         } else if (++refused; memcmp(&program, &before, sizeof(program))) {
            printf("damaged program %u: refused with a result\n", seed);
            return false;
         }
      }
   }
   printf("%u damaged programs refused, %u still valid\n", refused, accepted);
   return true;
}

} // namespace

int main(int argc, char **argv)
{
   const unsigned programs = argc > 1 ? unsigned(strtoul(argv[1], nullptr, 0)) : 10000;
   const unsigned first = argc > 2 ? unsigned(strtoul(argv[2], nullptr, 0)) : 1;
   return fixed_programs() && random_programs(programs, first, false) &&
          random_programs(programs, first, true) && damaged_programs(300) ? 0 : 1;
}
