/* SPDX-License-Identifier: MIT
 *
 * Render passes which tgd3d records itself for GM20B, see gm20b/native.h, with
 * a model of what NVK provides for them: memory for commands, shaders, views.
 * As in the driver both sides write to the same place, or NVK takes over words
 * which are in memory of tgd3d's own. So it shows here when one of them writes
 * over words of the other, behind the end of the memory, or while it is not its
 * turn, and when words get lost on the way or come at the wrong time. Nearly
 * all of this is done twice, once for each of the two places.
 *
 * That all registers end up as they do with NVK is not checked here, but by the
 * stream checks in tests/host, which run the real one.
 */
#include "gm20b/copies.h"
#include "gm20b/native.h"
#include "gm20b/tgd3d_gm20b_shader.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

int program_fail_new_after(int count); /* contracts.cpp */
void shader_cache_fail_next_new();
long program_live_allocations();

namespace tgd3d {
/* What is in memory of tgd3d's own. */
struct CommandMemoryCheck {
   struct Words {
      const uint32_t *begin, *end;
      bool have(const uint32_t *p) const { return uintptr_t(p) >= uintptr_t(begin) && uintptr_t(p) <= uintptr_t(end); }
   };
   /* What NVK does not have yet, with the pass which is open. */
   static std::vector<Words> pending(const Device &dev)
   {
      const CommandMemory &m = dev.commands;
      std::vector<Words> all;
      for (const CommandMemory::Piece *p = m.next ? m.handed : nullptr; p; p = p == m.piece ? nullptr : p->following)
         all.push_back({p->words + p->from, p != m.piece ? p->words + p->to : dev.native.next ? dev.native.next : m.next});
      return all;
   }
   /* The piece which is in use, starting with 0, and how many there are. */
   static size_t piece(const CommandMemory &m)
   {
      size_t n = 0;
      for (const CommandMemory::Piece *p = m.first; p != m.piece; p = p->following) ++n;
      return n;
   }
   static uint32_t pieces(const CommandMemory &m) { return m.pieces; }
   static bool is_start(const CommandMemory &m, const uint32_t *words)
   {
      const CommandMemory::Piece *p = m.first;
      while (p && p->words != words) p = p->following;
      return p;
   }
};
}

using namespace tgd3d;
using namespace tgd3d::gm20b;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

namespace {
template<typename H, typename T> H handle(T n) { return (H)(uintptr_t)n; }

/* Do the words go to memory of tgd3d's own? */
bool own_memory;
/* It then does some of these itself, and one step here is all words of it. */
const std::string BEGIN = "own begin", BARRIER = "own barrier", FIRST_USE = "own first use", END = "own end", COPIED = "own copies done";
std::string barrier() { return own_memory ? BARRIER : "CmdPipelineBarrier2"; }
constexpr uint32_t NOTHING = immediate(NVB197_NO_OPERATION, 0); /* fills up memory, and is no step */

/* ---- What happens on the GPU, in this order ---- */

/* Text, so that a failure can be read: a register gets a value, a macro is
 * called, words go to the root table, or a command which NVK has recorded. */
using Steps = std::vector<std::string>;

std::string words(const char *what, uint32_t n, const std::vector<uint32_t> &values)
{
   char text[40];
   std::snprintf(text, sizeof(text), "%s %x:", what, n);
   std::string out = text;
   for (uint32_t value : values) {
      std::snprintf(text, sizeof(text), " %x", value);
      out += text;
   }
   return out;
}
std::string write(uint32_t method, uint32_t value) { return words("write", method, {value}); }
std::string call(uint32_t macro, const std::vector<uint32_t> &values) { return words("call", macro, values); }
std::string root(uint32_t offset, const std::vector<uint32_t> &values) { return words("root", offset, values); }
std::string draw(uint32_t count, uint32_t instances = 1, uint32_t start = 0, uint32_t first = 0)
{
   return call(NVK_MME_DRAW, {0, count, instances, start, first});
}
std::string draw_indexed(uint32_t count, uint32_t instances = 1, uint32_t start = 0, int base = 0, uint32_t first = 0)
{
   return call(NVK_MME_DRAW_INDEXED, {0, count, instances, start, uint32_t(base), first});
}

/* Draws of one word each in a packet, and those which come to it later. */
std::string packed(uint32_t method, const std::vector<uint32_t> &draws) { return words("packed", method, draws); }
std::string joined(uint32_t method, const std::vector<uint32_t> &draws) { return words("joined", method, draws); }

/* A launch of the copy engine, between rows in memory or blocks of an image:
 * so many bytes or elements in so many lines. */
std::string rows(uint64_t address, uint32_t pitch)
{
   char text[60];
   std::snprintf(text, sizeof(text), "%llx by %x", (unsigned long long)address, pitch);
   return text;
}
std::string blocks(uint64_t address, uint32_t size, const VkExtent3D &all, const VkOffset3D &at)
{
   char text[120];
   std::snprintf(text, sizeof(text), "%llx of %x in %ux%ux%u from %d,%d,%d", (unsigned long long)address, size, all.width, all.height,
                 all.depth, at.x, at.y, at.z);
   return text;
}
std::string copy(const std::string &to, const std::string &from, uint32_t width, uint32_t lines, uint32_t element = 0, bool waits = false)
{
   char text[80];
   std::snprintf(text, sizeof(text), "%s %ux%u", waits ? "copy in order" : "copy", width, lines);
   std::string out = std::string(text) + " to " + to + ", from " + from;
   if (element) {
      std::snprintf(text, sizeof(text), ", elements of %u", element);
      out += text;
   }
   return out;
}
std::string launched(const std::map<uint32_t, uint32_t> &registers, uint32_t launch)
{
   const auto reg = [&](uint32_t method) { CHECK(registers.count(method)); return registers.at(method); };
   const auto address = [&](uint32_t method) { return uint64_t(reg(method)) << 32 | reg(method + 4); };
   const auto level = [&](uint32_t method, uint64_t at) {
      const uint32_t origin = reg(method + 20);
      return blocks(at, reg(method), {reg(method + 4), reg(method + 8), reg(method + 12)},
                    {int32_t(origin & 0xffff), int32_t(origin >> 16), int32_t(reg(method + 16))});
   };
   const bool waits = (launch & 3) == COPY_IN_ORDER, elements = launch & COPY_ELEMENTS, fills = registers.count(NVB0B5_SET_REMAP_CONST_A);
   const bool from_rows = launch & COPY_FROM_ROWS, to_rows = launch & COPY_TO_ROWS;
   CHECK(launch == ((waits ? COPY_IN_ORDER : COPY_ANYTIME) | COPY_FLUSH | COPY_LINES | (elements ? COPY_ELEMENTS : 0) |
                    (from_rows ? COPY_FROM_ROWS : 0) | (to_rows ? COPY_TO_ROWS : 0)));
   /* Everything which this one needs, and nothing else. */
   CHECK(registers.size() == (fills ? 8u : 8u + elements + 6u * !from_rows + 6u * !to_rows));
   uint32_t element = 0;
   if (elements) {
      const uint32_t parts = reg(NVB0B5_SET_REMAP_COMPONENTS);
      const uint32_t size = NVVAL_GET(parts, NVB0B5, SET_REMAP_COMPONENTS, COMPONENT_SIZE) + 1;
      element = size * (NVVAL_GET(parts, NVB0B5, SET_REMAP_COMPONENTS, NUM_DST_COMPONENTS) + 1);
      CHECK(element == size * (NVVAL_GET(parts, NVB0B5, SET_REMAP_COMPONENTS, NUM_SRC_COMPONENTS) + 1));
   }
   const std::string to = to_rows ? rows(address(NVB0B5_OFFSET_OUT_UPPER), reg(NVB0B5_PITCH_OUT)) :
                                    level(NVB0B5_SET_DST_BLOCK_SIZE, address(NVB0B5_OFFSET_OUT_UPPER));
   const std::string from = fills ? words("words", 1, {reg(NVB0B5_SET_REMAP_CONST_A)}) :
                            from_rows ? rows(address(NVB0B5_OFFSET_IN_UPPER), reg(NVB0B5_PITCH_IN)) :
                                        level(NVB0B5_SET_SRC_BLOCK_SIZE, address(NVB0B5_OFFSET_IN_UPPER));
   return copy(to, from, reg(NVB0B5_LINE_LENGTH_IN), reg(NVB0B5_LINE_COUNT), element, waits);
}

bool is_command(const std::string &step) { return !step.compare(0, 3, "Cmd") || !step.compare(0, 4, "set_"); }

Steps operator+(Steps steps, const Steps &more)
{
   steps.insert(steps.end(), more.begin(), more.end());
   return steps;
}

/* Every difference is in a line of its own. */
bool same(const Steps &got, const Steps &want)
{
   for (size_t i = 0; got != want && i < std::max(got.size(), want.size()); ++i) {
      const char *g = i < got.size() ? got[i].c_str() : "-", *w = i < want.size() ? want[i].c_str() : "-";
      if (std::strcmp(g, w))
         std::fprintf(stderr, "step %zu: %s, expected %s\n", i, g, w);
   }
   return got == want;
}

/* ---- What NVK provides ---- */

constexpr uint32_t VERTICES = NVB197_DRAW_VERTEX_ARRAY_BEGIN_END_INSTANCE_FIRST;
constexpr uint32_t INDICES16 = NVB197_DRAW_INDEX_BUFFER16_BEGIN_END_INSTANCE_FIRST;
constexpr uint32_t INDICES32 = NVB197_DRAW_INDEX_BUFFER32_BEGIN_END_INSTANCE_FIRST;
constexpr uint32_t UNUSED = 0xdeadc0de; /* in memory which nobody has written */
constexpr uint32_t COMMAND = 7u << 29;  /* no packet begins like this */

struct Piece {
   std::unique_ptr<uint32_t[]> memory;
   uint32_t *end; /* behind the last word in use, once there is a next piece */
};

struct ConstantBuffer {
   uint64_t address;
   uint32_t size;
   bool operator==(const ConstantBuffer &o) const { return address == o.address && size == o.size; }
};

struct Program {
   nvk_tgd3d_native_shader native = {};
   uint32_t words[7];
   bool fits = true;
   /* Number `n`. `setup` is what it has in common with others of its stage. */
   void fill(Stage stage, unsigned n, uint64_t setup);
};
struct Target {
   uint32_t words[NVK_TGD3D_NATIVE_TARGET_WORDS];
   bool fits = true;
};

/* A buffer as NVK's commands and descriptors name it, or nothing at all: then
 * there is no place in it either. */
struct Named {
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize offset = 0, size = VK_WHOLE_SIZE;
   Named() = default;
   Named(VkBuffer b, VkDeviceSize at, VkDeviceSize bytes) : buffer(b), offset(at), size(bytes) { CHECK(b || !at); }
   bool operator==(const Named &o) const { return buffer == o.buffer && offset == o.offset && size == o.size; }
};

uint32_t next_room = 4096;
struct Driver {
   Device *dev = nullptr;
   using Own = CommandMemoryCheck;

   /* The command buffer, as nvk_tgd3d_gm20b_writer shows it. */
   std::vector<Piece> pieces;
   uint32_t *cursor, *bound, *limit, *last;
   uint32_t dynamic[NVK_TGD3D_GM20B_DYNAMIC_WORDS] = {1}, descriptors = 0; /* always something left to do */
   VkShaderStageFlags shaders = 0;
   VkResult result = VK_SUCCESS;
   uint32_t room = next_room;  /* of a new piece */
   uint32_t most = 0;          /* the most words which were asked for at a time */
   bool same_memory = false;   /* the next command buffer gets the first piece of this one */
   bool taken = false;         /* by tgd3d, since NVK last used the 3D engine */
   bool rendering = false;     /* a pass of NVK's is open */
   std::vector<std::string> names; /* of the commands in the memory */
   std::vector<uint32_t> appended; /* flags of what the command buffer has taken over */
   uint32_t appended_words = 0;
   Steps ended;                    /* what the last command buffer had behind the last look at it */

   /* How far the GPU is, and what it has. */
   size_t piece = 0;
   const uint32_t *position = nullptr;
   const uint32_t *packet = nullptr; /* the header behind which that is, if it has draws */
   uint32_t draws = 0;               /* which it had then */
   const uint32_t *ahead = nullptr;  /* the same in words which NVK does not have yet, if some of them have been executed */
   std::map<uint32_t, uint32_t> registers;
   std::map<uint32_t, uint32_t> copy_registers;     /* since the last launch: the KMD forgets the others */
   std::map<uint32_t, std::vector<uint32_t>> calls; /* the last arguments of each macro */
   std::vector<uint32_t> table = std::vector<uint32_t>(1024, UNUSED);
   ConstantBuffer buffers[GROUP_COUNT][18];

   /* Images which others than NVK can copy, with their first level, and how
    * often somebody has asked for one. */
   std::map<VkImage, nvk_tgd3d_native_level> levels;
   uint32_t asked = 0;

   /* What blits are made of, as long as it is there, and what cannot be made.
    * The shaders begin with the number 8. */
   struct Picture {
      std::unique_ptr<Program> program = std::make_unique<Program>();
      uint32_t rotation = 0;
      std::vector<uint32_t> bindings;
   };
   std::map<VkShaderEXT, Picture> pictures;
   std::map<VkImageView, VkImageViewCreateInfo> views;
   std::map<VkSampler, VkFilter> samplers;
   uint32_t made = 0; /* ever */
   bool no_shader = false, unfit_shader = false, no_view = false, no_sampler = false, no_target = false;
   static uint32_t target_word(VkImage image, VkFormat format, uint32_t level, uint32_t layer, uint32_t word)
   {
      return uint32_t(uintptr_t(image)) << 24 | uint32_t(format) << 16 | level << 12 | layer << 8 | word << 4;
   }
   VkResult make_shader(const VkShaderCreateInfoEXT &info, VkShaderEXT *out);

   /* What the last commands of these kinds have. */
   VkRenderingInfo info;
   VkRenderingAttachmentInfo color[8];
   VkClearAttachment clear;
   VkShaderEXT bound_shaders[6] = {};
   std::map<uint32_t, uint32_t> handles;
   std::map<uint32_t, ConstantBuffer> constants;
   std::map<uint32_t, Named> streams, uniforms, counters; /* by slot, and by binding */
   Named indices;
   uint32_t updates = 0; /* of descriptor sets */

   Driver() { more(room); position = cursor; }

   void more(uint32_t words, uint32_t *memory = nullptr)
   {
      if (!pieces.empty()) {
         check_end();
         pieces.back().end = cursor;
      }
      constexpr uint32_t guard = 16;
      if (!memory)
         memory = new uint32_t[words + guard];
      std::fill_n(memory, words + guard, UNUSED);
      pieces.push_back({std::unique_ptr<uint32_t[]>(memory), nullptr});
      cursor = limit = memory;
      bound = memory + words;
      last = nullptr;
   }
   void check_end() const
   {
      CHECK(cursor <= bound && limit == cursor);
      for (uint32_t i = 0; i < 16; ++i)
         CHECK(bound[i] == UNUSED);
   }
   void begin()
   {
      uint32_t *const memory = same_memory ? pieces.front().memory.release() : nullptr;
      pieces.clear();
      names.clear();
      appended.clear();
      appended_words = 0;
      cursor = nullptr;
      more(room, memory);
      position = cursor;
      packet = nullptr;
      piece = 0;
      taken = rendering = false;
      result = VK_SUCCESS;
   }
   /* NVK adds a command. tgd3d may not have anything of its own open then. */
   void command(const char *name)
   {
      CHECK(!dev->native.next);
      for (const Own::Words &words : Own::pending(*dev))
         CHECK(words.begin == words.end);
      CHECK(appended.empty() || !(appended[0] & NVK_TGD3D_NATIVE_ALONE));
      check_end();
      if (cursor == bound)
         more(room);
      last = cursor;
      *cursor++ = COMMAND | uint32_t(names.size());
      limit = cursor;
      names.push_back(name);
   }

   /* It takes over what tgd3d has in memory of its own. Some of this may have
    * been executed there already. In a pass of NVK's it is only for queries. */
   void append(uint32_t *words, uint32_t count, uint32_t flags)
   {
      CHECK(own_memory && !dev->native.next && count && count <= CommandMemory::length);
      CHECK(!rendering || only_queries(words, count));
      if (flags & NVK_TGD3D_NATIVE_ALONE)
         CHECK(names.empty() && appended.empty());
      CHECK(!(flags & ~(NVK_TGD3D_NATIVE_ALONE | NVK_TGD3D_NATIVE_HEADER)));
      CHECK(!!(flags & NVK_TGD3D_NATIVE_HEADER) == Own::is_start(dev->commands, words));
      if (flags & NVK_TGD3D_NATIVE_HEADER)
         std::fill_n(words - 8, 8, UNUSED);
      appended.push_back(flags);
      appended_words += count;
      check_end();
      if (bound - cursor < ptrdiff_t(count))
         more(std::max(count, room));
      std::copy_n(words, count, cursor);
      if (ahead) {
         const Own::Words these{words, words + count};
         if (const uint32_t done = these.have(ahead) ? uint32_t(ahead - words) : count) {
            CHECK(piece + 2 >= pieces.size() && position == (piece == pieces.size() - 1 ? cursor : pieces[piece].end));
            piece = pieces.size() - 1;
            position = cursor + done;
            if (packet)
               packet = these.have(packet) ? cursor + (packet - words) : nullptr;
         }
         if (these.have(ahead))
            ahead = nullptr;
      }
      limit = cursor += count;
      last = nullptr;
   }

   static bool only_queries(const uint32_t *p, uint32_t count)
   {
      for (const uint32_t *const end = p + count; p < end;) {
         const uint32_t method = (*p & 0x1fff) << 2;
         if (method != NVB197_CLEAR_REPORT_VALUE && method != NVB197_SET_ZPASS_PIXEL_COUNT &&
             method != NVB197_SET_REPORT_SEMAPHORE_A && method != NVB197_FLUSH_PENDING_WRITES)
            return false;
         p += *p >> 29 == 4 ? 1 : 1 + (*p >> 16 & 0x1fff);
      }
      return true;
   }

   void run_packet(const uint32_t *&p, const uint32_t *end, Steps &steps);
   void run_words(const uint32_t *&p, const uint32_t *end, Steps &steps);
   Steps run();
   uint32_t reg(uint32_t method) const { return registers.count(method) ? registers.at(method) : UNUSED; }
};
Driver *driver;

void Driver::run_packet(const uint32_t *&p, const uint32_t *end, Steps &steps)
{
   constexpr uint32_t macros = NVB197_CALL_MME_MACRO(0), constants = NVB197_LOAD_CONSTANT_BUFFER(0);
   static const struct {
      const std::string &name;
      std::vector<uint32_t> words;
   } own[] = {
      {BEGIN, {DROP_HEADERS[0], DROP_HEADERS[1], DROP_HEADERS[2], DROP_CONSTANTS}},
      {BARRIER, {WAIT_FOR_WRITES, DROP_TEXELS, DROP_BUFFERS, WAIT_FOR_ENGINES}},
      {FIRST_USE, {DROP_TEXELS, DROP_BUFFERS, WAIT_FOR_ENGINES}},
      {END, {WAIT_FOR_WRITES, WAIT_FOR_ENGINES}},
      {COPIED, {COPIES_DONE[0], COPIES_DONE[1], COPIES_DONE[2], COPIES_DONE[3]}},
   };
   for (const auto &o : own) {
      if (!own_memory || end - p < ptrdiff_t(o.words.size()) || !std::equal(o.words.begin(), o.words.end(), p))
         continue;
      p += o.words.size();
      packet = nullptr;
      steps.push_back(o.name);
      return;
   }
   const uint32_t header = *p++;
   const uint32_t type = header >> 29, count = header >> 16 & 0x1fff, subchannel = header >> 13 & 7;
   uint32_t method = (header & 0x1fff) << 2;
   packet = nullptr;
   if (type == COMMAND >> 29) {
      steps.push_back(names.at(header & ~COMMAND));
      return;
   }
   if (subchannel == COPY_ENGINE >> 13) {
      CHECK(own_memory && type == (method == NVB0B5_LAUNCH_DMA ? 4 : 1) && (type == 4 || count <= end - p));
      if (type == 4) {
         steps.push_back(launched(copy_registers, count));
         copy_registers.clear();
         return;
      }
      for (uint32_t i = 0; i < count; ++i)
         CHECK(copy_registers.insert({method + 4 * i, *p++}).second);
      return;
   }
   CHECK(!subchannel && (type == 1 || type == 3 || type == 4 || type == 5));
   if (header == NOTHING)
      return;
   if (type == 4) {
      if (method >= NVB197_BIND_GROUP_CONSTANT_BUFFER(0) && method <= NVB197_BIND_GROUP_CONSTANT_BUFFER(GROUP_COUNT - 1)) {
         const uint32_t group = (method - NVB197_BIND_GROUP_CONSTANT_BUFFER(0)) / 32, slot = count >> 4;
         CHECK(slot < 18);
         if (count & 1) {
            buffers[group][slot] = {uint64_t(reg(NVB197_SET_CONSTANT_BUFFER_SELECTOR_B)) << 32 |
                                       reg(NVB197_SET_CONSTANT_BUFFER_SELECTOR_C),
                                    reg(NVB197_SET_CONSTANT_BUFFER_SELECTOR_A)};
            /* The KMD wants the root table selected again right behind. */
            CHECK(end - p >= 2 && p[0] == macro(NVK_MME_SELECT_CB0, 1) && !p[1]);
         } else {
            buffers[group][slot] = {0, 0};
         }
      } else {
         registers[method] = count;
      }
      steps.push_back(write(method, count));
      return;
   }
   CHECK(count && count <= end - p);
   const std::vector<uint32_t> values(p, p + count);
   p += count;
   if (type == 3) {
      CHECK((method == VERTICES || method == INDICES16 || method == INDICES32) && count <= 1024);
      packet = p - count - 1;
      draws = count;
      steps.push_back(packed(method, values));
   } else if (method >= macros) {
      const uint32_t n = (method - macros) / 8;
      CHECK(type == 5 && !(method & 4) && n < NVK_MME_COUNT);
      calls[n] = values;
      steps.push_back(call(n, values));
   } else if (method == NVB197_LOAD_CONSTANT_BUFFER_OFFSET) {
      CHECK(type == 5 && count > 1 && !(values[0] & 3) && values[0] / 4 + count - 1 <= table.size());
      std::copy(values.begin() + 1, values.end(), table.begin() + values[0] / 4);
      steps.push_back(root(values[0], {values.begin() + 1, values.end()}));
   } else {
      CHECK(type == 1 && method != constants);
      for (uint32_t value : values) {
         registers[method] = value;
         steps.push_back(write(method, value));
         method += 4;
      }
   }
}

void Driver::run_words(const uint32_t *&p, const uint32_t *end, Steps &steps)
{
   if (packet && p == packet + 1 + draws && (*packet >> 16 & 0x1fff) > draws) {
      const uint32_t more = (*packet >> 16 & 0x1fff) - draws;
      CHECK(more <= end - p && draws + more <= 1024);
      steps.push_back(joined((*packet & 0x1fff) << 2, {p, p + more}));
      p += more;
      draws += more;
   }
   CHECK(!packet || p < packet || p >= packet + 1 + (*packet >> 16 & 0x1fff));
   while (p < end)
      run_packet(p, end, steps);
   CHECK(p == end);
}

/* Everything recorded since the last time. */
Steps Driver::run()
{
   Steps steps;
   const NativeState &open = dev->native;
   const bool own = dev->commands.next;
   if (open.next && own) /* The words of a pass come behind the others there. */
      CHECK(dev->commands.next <= open.next && open.next <= open.end && open.end == dev->commands.end);
   else if (open.next) /* The words so far are not NVK's yet. */
      CHECK(cursor == open.base && cursor <= open.next && open.next <= open.end && open.end == bound);
   for (;;) {
      const bool present = piece == pieces.size() - 1;
      run_words(position, !present ? pieces[piece].end : open.next && !own ? open.next : cursor, steps);
      if (present)
         break;
      position = pieces[++piece].memory.get();
   }
   const std::vector<Own::Words> pending = Own::pending(*dev);
   if (pending.empty())
      return steps;
   size_t i = 0;
   if (ahead)
      for (; !pending[i].have(ahead); ++i)
         CHECK(i + 1 < pending.size());
   else
      ahead = pending[0].begin;
   for (;;) {
      run_words(ahead, pending[i].end, steps);
      if (++i == pending.size())
         return steps;
      ahead = pending[i].begin;
   }
}

template<typename F, typename Name> struct Recorded;
template<typename R, typename... A, typename Name> struct Recorded<R(VKAPI_PTR *)(A...), Name> {
   static R VKAPI_CALL call(A...) { driver->command(Name::name); if constexpr (!std::is_void_v<R>) return R{}; }
};
template<typename F> struct Stub;
template<typename R, typename... A> struct Stub<R(VKAPI_PTR *)(A...)> {
   static R VKAPI_CALL call(A...) { if constexpr (!std::is_void_v<R>) return R{}; }
};
#define X(n) struct name_##n { static constexpr const char *name = #n; };
TGD3D_VK_DEVICE_FUNCS(X)
TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X

void Program::fill(Stage stage, unsigned n, uint64_t setup)
{
   const uint32_t g = native_group[stage];
   words[0] = immediate(NVB197_SET_PIPELINE_SHADER(g + 1), 1 | (g + 1) << 4);
   words[1] = increasing(NVB197_SET_PIPELINE_PROGRAM(g + 1), 1);
   words[2] = 0x10000 * (n + 1);
   words[3] = immediate(NVB197_SET_PIPELINE_REGISTER_COUNT(g + 1), 4 + n);
   words[4] = immediate(NVB197_SET_PIPELINE_BINDING(g + 1), g);
   words[5] = immediate(NVB197_SET_ATTRIBUTE_POINT_SIZE, n);
   native.words = words;
   native.setup = setup;
   native.last_setup = stage == STAGE_PS ? 0 : 0x22;
   native.program = words[2];
   native.count = 5;
   native.last_count = stage == STAGE_PS ? 5 : 6;
   native.registers = 4 + n;
}

constexpr uint32_t HANDLES = 0x400, SAMPLE_LOCATIONS = 0x20;
constexpr uint64_t ZERO_PAGE = 0x12345000, REPORTS = UINT64_C(0x5'0000'0000);

VkResult Driver::make_shader(const VkShaderCreateInfoEXT &info, VkShaderEXT *out)
{
   if (no_shader)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   Picture picture;
   const Stage stage = info.stage == VK_SHADER_STAGE_VERTEX_BIT ? STAGE_VS : STAGE_PS;
   if (info.pSpecializationInfo)
      memcpy(&picture.rotation, info.pSpecializationInfo->pData, sizeof(uint32_t));
   const uint32_t *const code = static_cast<const uint32_t *>(info.pCode);
   for (size_t i = 5; i < info.codeSize / 4; i += code[i] >> 16)
      if (code[i] == (4u << 16 | 71) && code[i + 2] == 33) /* OpDecorate, Binding */
         picture.bindings.push_back(code[i + 3]);
   Program &program = *picture.program;
   program.fill(stage, 8 + pictures.size(), stage == STAGE_VS ? 0x11 : 0x77);
   program.native.last_setup = stage == STAGE_PS ? 0 : 0x44;
   program.fits = !unfit_shader;
   *out = handle<VkShaderEXT>(&program);
   pictures.emplace(*out, std::move(picture));
   ++made;
   return VK_SUCCESS;
}

void provide(Device &dev)
{
#define X(n) dev.vk.n = Stub<PFN_vk##n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
#define X(n) if (!std::strncmp(#n, "Cmd", 3)) dev.vk.n = Recorded<PFN_vk##n, name_##n>::call;
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   /* These have packets of their own, which are the matter of others. */
   dev.vk.SetRasterState = nullptr;
   dev.vk.SetDepthStencilState = dev.vk.SetSingleBlendState = nullptr;
   dev.vk.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *out) VKAPI_CALL {
      *out = handle<VkCommandBuffer>(0x100); return VK_SUCCESS;
   };
   dev.vk.BeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo *) VKAPI_CALL {
      driver->begin(); return VK_SUCCESS;
   };
   dev.vk.EndCommandBuffer = [](VkCommandBuffer) VKAPI_CALL {
      CHECK(!driver->rendering && !driver->dev->native.next);
      driver->check_end();
      for (const CommandMemoryCheck::Words &words : CommandMemoryCheck::pending(*driver->dev))
         CHECK(words.begin == words.end);
      driver->ahead = nullptr;
      driver->ended = driver->run();
      driver->ahead = driver->packet = nullptr;
      return driver->result;
   };
   dev.vk.CreateDescriptorPool = [](VkDevice, const VkDescriptorPoolCreateInfo *, const VkAllocationCallbacks *, VkDescriptorPool *out) VKAPI_CALL {
      *out = handle<VkDescriptorPool>(8); return VK_SUCCESS;
   };
   dev.vk.AllocateDescriptorSets = [](VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *out) VKAPI_CALL {
      *out = handle<VkDescriptorSet>(9); return VK_SUCCESS;
   };
   dev.vk.CreateQueryPool = [](VkDevice, const VkQueryPoolCreateInfo *, const VkAllocationCallbacks *, VkQueryPool *out) VKAPI_CALL {
      *out = handle<VkQueryPool>(7); return VK_SUCCESS;
   };
   dev.vk.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT *info, const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
      CHECK(count == 1);
      return driver->make_shader(*info, out);
   };
   dev.vk.DestroyShaderEXT = [](VkDevice, VkShaderEXT shader, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(driver->pictures.erase(shader)); };
   dev.vk.CreateImageView = [](VkDevice, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *, VkImageView *out) VKAPI_CALL {
      if (driver->no_view)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      *out = handle<VkImageView>(0x900 + ++driver->made);
      driver->views[*out] = *info;
      return VK_SUCCESS;
   };
   dev.vk.DestroyImageView = [](VkDevice, VkImageView view, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(driver->views.erase(view)); };
   dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *info, const VkAllocationCallbacks *, VkSampler *out) VKAPI_CALL {
      if (driver->no_sampler)
         return VK_ERROR_OUT_OF_HOST_MEMORY;
      *out = handle<VkSampler>(++driver->made);
      driver->samplers[*out] = info->magFilter;
      return VK_SUCCESS;
   };
   dev.vk.DestroySampler = [](VkDevice, VkSampler sampler, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(driver->samplers.erase(sampler)); };
   dev.vk.CmdBeginRendering = [](VkCommandBuffer, const VkRenderingInfo *info) VKAPI_CALL {
      CHECK(!driver->rendering);
      driver->command("CmdBeginRendering");
      driver->rendering = true;
      driver->taken = false;
      driver->info = *info;
      std::copy_n(info->pColorAttachments, info->colorAttachmentCount, driver->color);
   };
   dev.vk.CmdEndRendering = [](VkCommandBuffer) VKAPI_CALL {
      CHECK(driver->rendering);
      driver->command("CmdEndRendering");
      driver->rendering = false;
   };
   dev.vk.CmdDraw = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t) VKAPI_CALL {
      CHECK(driver->rendering); driver->command("CmdDraw");
   };
   dev.vk.CmdDrawIndexed = [](VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t) VKAPI_CALL {
      CHECK(driver->rendering); driver->command("CmdDrawIndexed");
   };
   dev.vk.CmdDrawIndirect = [](VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t) VKAPI_CALL {
      CHECK(driver->rendering); driver->command("CmdDrawIndirect");
   };
   dev.vk.CmdBindVertexBuffers2 = [](VkCommandBuffer, uint32_t first, uint32_t count, const VkBuffer *buffers, const VkDeviceSize *offsets,
                                    const VkDeviceSize *sizes, const VkDeviceSize *) VKAPI_CALL {
      driver->command("CmdBindVertexBuffers2");
      for (uint32_t i = 0; i < count; ++i) driver->streams[first + i] = {buffers[i], offsets[i], sizes[i]};
   };
   dev.vk.CmdBindIndexBuffer = [](VkCommandBuffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType) VKAPI_CALL {
      CHECK(buffer); /* There are no draws with indices without any. */
      driver->command("CmdBindIndexBuffer");
      driver->indices = {buffer, offset, VK_WHOLE_SIZE};
   };
   dev.vk.UpdateDescriptorSets = [](VkDevice, uint32_t count, const VkWriteDescriptorSet *write, uint32_t, const VkCopyDescriptorSet *) VKAPI_CALL {
      for (++driver->updates; count; --count, ++write) {
         const bool uniform = write->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
         if (!uniform && write->descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)
            continue;
         const Named named = {write->pBufferInfo->buffer, write->pBufferInfo->offset, write->pBufferInfo->range};
         CHECK(named.buffer ? named.size != 0 : named == Named());
         (uniform ? driver->uniforms : driver->counters)[write->dstBinding] = named;
      }
   };
   dev.vk.CmdDrawIndirectByteCountEXT = [](VkCommandBuffer, uint32_t, uint32_t, VkBuffer, VkDeviceSize, uint32_t, uint32_t) VKAPI_CALL {
      CHECK(driver->rendering); driver->command("CmdDrawIndirectByteCountEXT");
   };
   dev.vk.CmdClearAttachments = [](VkCommandBuffer, uint32_t count, const VkClearAttachment *clear, uint32_t, const VkClearRect *) VKAPI_CALL {
      CHECK(driver->rendering && count == 1);
      driver->command("CmdClearAttachments");
      driver->clear = *clear;
   };
   dev.vk.CmdBindShadersEXT = [](VkCommandBuffer, uint32_t count, const VkShaderStageFlagBits *stages, const VkShaderEXT *shaders) VKAPI_CALL {
      driver->command("CmdBindShadersEXT");
      for (uint32_t i = 0; i < count; ++i) driver->bound_shaders[__builtin_ctz(stages[i])] = shaders[i];
   };

   auto &binding = dev.vk.Binding;
   binding.owner = dev.vkdev;
   binding.set_handles = [](VkCommandBuffer, uint32_t first, uint32_t count, const uint32_t *values) VKAPI_CALL {
      driver->command("set_handles");
      for (uint32_t i = 0; i < count; ++i) driver->handles[first + i] = values[i];
   };
   binding.set_constant_buffers = [](VkCommandBuffer, uint32_t, uint32_t count, const nvk_tgd3d_constant_buffer *buffers) VKAPI_CALL {
      driver->command("set_constant_buffers");
      for (uint32_t i = 0; i < count; ++i) driver->constants[buffers[i].slot] = {buffers[i].address, uint32_t(buffers[i].size)};
   };
   binding.get_sampler_handle = [](VkSampler sampler) VKAPI_CALL {
      return 1u << 20 | (driver->samplers.count(sampler) ? uint32_t(uintptr_t(sampler)) << 21 : 0);
   };
   binding.get_image_handle = [](VkImageView v) VKAPI_CALL { return uint32_t(uintptr_t(v)); };
   binding.get_texel_buffer_handle = [](VkBufferView) VKAPI_CALL { return 2u; };

   auto &direct = dev.vk.Gm20bDraw;
   direct.owner = dev.vkdev;
   direct.draw = macro(NVK_MME_DRAW, 5);
   direct.draw_indexed = macro(NVK_MME_DRAW_INDEXED, 6);
   direct.bind = [](VkDevice, VkCommandBuffer, nvk_tgd3d_gm20b_writer *writer) VKAPI_CALL {
      *writer = {&driver->cursor, &driver->bound, driver->dynamic, &driver->shaders, &driver->descriptors, &driver->result,
                 &driver->limit, &driver->last};
   };
   direct.prepare = [](VkCommandBuffer) VKAPI_CALL { CHECK(!driver->dev->native.next); };

   auto &native = dev.vk.Native;
   native.owner = dev.vkdev;
   native.handles = HANDLES;
   native.sample_locations = SAMPLE_LOCATIONS;
   native.zero_page = ZERO_PAGE;
   native.get_shader = [](VkShaderEXT shader) VKAPI_CALL -> const nvk_tgd3d_native_shader * {
      const auto *program = (const Program *)(uintptr_t)shader;
      return program->fits ? &program->native : nullptr;
   };
   native.get_target = [](VkImageView view) VKAPI_CALL -> const uint32_t * {
      const auto *target = (const Target *)(uintptr_t)view;
      return target->fits ? target->words : nullptr;
   };
   native.get_image_target = [](VkImage image, VkFormat format, uint32_t level, uint32_t layer, uint32_t *words) VKAPI_CALL -> VkBool32 {
      for (uint32_t w = 0; !driver->no_target && w < NVK_TGD3D_NATIVE_TARGET_WORDS; ++w)
         words[w] = Driver::target_word(image, format, level, layer, w);
      return !driver->no_target;
   };
   native.get_vertex_format = [](VkDevice, VkFormat format) VKAPI_CALL -> uint32_t {
      return format == VK_FORMAT_UNDEFINED ? 0 : uint32_t(format) << 21;
   };
   native.take = [](VkCommandBuffer) VKAPI_CALL -> VkBool32 {
      CHECK(!driver->rendering);
      const bool before = driver->taken;
      driver->taken = true;
      return before;
   };
   native.reserve = [](VkCommandBuffer, uint32_t words) VKAPI_CALL {
      CHECK(words && words <= 512);
      driver->most = std::max(driver->most, words);
      driver->check_end();
      if (driver->bound - driver->cursor < ptrdiff_t(words)) driver->more(std::max(words, driver->room));
   };
   native.append = [](VkCommandBuffer, uint32_t *words, uint32_t count, uint32_t flags) VKAPI_CALL { driver->append(words, count, flags); };
   native.get_level = [](VkImage image, uint32_t level, nvk_tgd3d_native_level *info) VKAPI_CALL -> VkBool32 {
      const auto found = driver->levels.find(image);
      ++driver->asked;
      if (found == driver->levels.end())
         return false;
      *info = found->second;
      info->address += level * UINT64_C(0x1000000);
      return true;
   };
   dev.vk.NativeCommands = own_memory;
   dev.vk.NativeCopies = true; /* which needs the other one */
   dev.vk.NativeBlits = true;
}

/* ---- A device with something to draw ---- */

struct Fixture {
   Driver nvk;
   Adapter adapter;
   Device dev;
   D3D10DDI_DEVICEFUNCS table = {};
   const D3D10DDI_HDEVICE h = {&dev};

   Shader vs, ps[3];
   Program programs[4];
   Resource images[4];     /* two colors, depth, a texture */
   View views[4];
   Target targets[4];
   Chunk chunk, reports, uploads;
   alignas(16) uint64_t results[1024] = {}; /* in `reports` */
   alignas(16) uint8_t uploaded[1 << 16];   /* in `uploads` */
   Resource buffers[3];
   RasterizerState raster{};
   ElementLayout layout{};
   HRESULT errors = S_OK;

   /* As the device is made. `spoil` changes what NVK provides before that. */
   explicit Fixture(void (*spoil)(Device &) = [](Device &) {})
   {
      driver = &nvk;
      nvk.dev = &dev;
      dev.adapter = &adapter;
      auto &caps = adapter.vk.caps;
      caps.cbSlots = D3D_CB_SLOTS;
      caps.geometryShader = caps.drawIndirectFirstInstance = true;
      caps.maxViewports = 16;
      caps.maxFramebufferWidth = caps.maxFramebufferHeight = 1024;
      caps.pipelineStatistics = true;
      caps.timestampValidBits = 64;
      caps.timestampPeriod = 1;
      dev.caps = &caps;
      dev.vkdev = handle<VkDevice>(1);
      dev.queue = handle<VkQueue>(2);
      dev.fence = handle<VkSemaphore>(3);
#ifndef TGD3D_CPU_SYNC_CONTROL
      dev.ingress = handle<VkSemaphore>(4);
      dev.runtimeFence = 0x20;
      dev.runtimeIngress = 0x21;
#endif
      dev.hContext = handle<HANDLE>(0x3000);
      dev.hRTDevice.handle = handle<HANDLE>(0x4000);
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY { };
      dev.kt.pfnSignalSynchronizationObjectFromGpuCb = [](HANDLE, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT {
         return S_OK;
      };
      dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT {
         return S_OK;
      };
      provide(dev);
      spoil(dev);
      CHECK(device_layouts_create(&dev) == S_OK);
      draw_fill_table(&table);
      state_fill_table(&table);
      shader_fill_table(&table);
      query_fill_table(&table);
      select_gm_draws(&dev, &table);

      program(vs, STAGE_VS, 0, 0x11);
      for (unsigned i = 0; i < 3; ++i)
         program(ps[i], STAGE_PS, 1 + i, 0x55);
      vs.cbMask = 1 << 0 | 1 << 13;
      ps[0].cbMask = ps[1].cbMask = 1 << 3;
      ps[1].srvMask[0] = 1 << 2;
      ps[1].srvKind[2] = 5; /* Texture2D */
      for (Shader *s : {&vs, &ps[0], &ps[1], &ps[2]})
         s->srvs_known();

      for (unsigned i = 0; i < 4; ++i) {
         Resource &r = images[i];
         View &v = views[i];
         r.dev = &dev; r.kind = ResKind::Image; r.samples = VK_SAMPLE_COUNT_1_BIT;
         r.storage.image = handle<VkImage>(0x70 + i); r.storage.layoutReady = true;
         v.dev = &dev; v.res = &r; v.type = i < 2 ? ViewType::RTV : i == 2 ? ViewType::DSV : ViewType::SRV;
         v.width = 32; v.height = 16; v.layers = 1;
         v.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
         v.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
         v.cache[0] = {r.storage.image, handle<VkImageView>(&targets[i]), false, i == 3 ? uint32_t(uintptr_t(&targets[i])) : 0};
         for (uint32_t w = 0; w < NVK_TGD3D_NATIVE_TARGET_WORDS; ++w)
            targets[i].words[w] = (i + 1) << 8 | w << 4;
      }
      views[2].info.format = VK_FORMAT_D24_UNORM_S8_UINT;
      views[2].formatFlags = FMT_DEPTH | FMT_STENCIL;

      chunk.buffer = handle<VkBuffer>(500);
      chunk.address = UINT64_C(0x3'0000'0000);
      chunk.size = 1 << 20;
      reports.buffer = handle<VkBuffer>(501);
      reports.address = REPORTS;
      reports.size = sizeof(results);
      reports.cpu = reinterpret_cast<uint8_t *>(results);
      dev.currentStaticChunk = &reports;
      uploads.buffer = handle<VkBuffer>(502);
      uploads.address = UINT64_C(0x4'0000'0000);
      uploads.size = sizeof(uploaded);
      uploads.cpu = uploaded;
      for (unsigned i = 0; i < 3; ++i) {
         buffers[i].dev = &dev; buffers[i].kind = ResKind::Buffer; buffers[i].size = 0x1000;
         buffers[i].slice = {&chunk, 0x1000 * (i + 1), 0x1000};
         buffers[i].bind = D3D10_DDI_BIND_CONSTANT_BUFFER | D3D10_DDI_BIND_INDEX_BUFFER | D3D10_DDI_BIND_VERTEX_BUFFER;
      }

      layout.count = 1;
      layout.elements[0].Format = DXGI_FORMAT_R32G32B32_FLOAT;
      layout.elements[0].InputSlot = 2;

      target(&views[0]);
      const D3D10_DDI_VIEWPORT viewport{0, 0, 32, 16, 0, 1};
      table.pfnSetViewports(h, 1, 15, &viewport);
      table.pfnIaSetTopology(h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      table.pfnVsSetShader(h, {&vs});
      pixel_shader(&ps[0]);
   }
   ~Fixture()
   {
      queries_destroy(&dev);
      cmd_destroy(&dev);
      CHECK(!dev.native.next && !dev.native.end && !dev.gmWriter.cursor && !dev.commands.next); /* That memory is gone. */
      driver = nullptr;
   }
   Fixture(const Fixture &) = delete;

   /* NVK uses the 3D engine for something of its own. */
   void blit()
   {
      CHECK(cmd_nvk(&dev));
      nvk.command("CmdBlitImage");
      nvk.taken = false;
      const Steps steps = nvk.run();
      CHECK(!steps.empty() && steps.back() == "CmdBlitImage");
   }

   /* The memory where the words of the passes go: which piece it is, how much
    * of that is in use, and how much is to be left of it. */
   size_t piece() const { return own_memory ? CommandMemoryCheck::piece(dev.commands) : nvk.pieces.size() - 1; }
   const uint32_t *piece_start() const
   {
      return own_memory ? dev.commands.end + CommandMemory::LAST_WORDS - CommandMemory::length : nvk.pieces.back().memory.get();
   }
   ptrdiff_t place() const { return (dev.native.next ? dev.native.next : own_memory ? dev.commands.next : nvk.cursor) - piece_start(); }
   void leave(uint32_t words)
   {
      if (!own_memory)
         return nvk.more(words);
      if (dev.commands.end - dev.commands.next < ptrdiff_t(words))
         native_grow(&dev);
      while (dev.commands.end - dev.commands.next > ptrdiff_t(words))
         native_words(&dev, NOTHING);
   }

   /* `setup` is what it has in common with others of its stage. */
   void program(Shader &s, Stage stage, unsigned n, uint64_t setup)
   {
      s.dev = &dev;
      s.stage = stage;
      programs[n].fill(stage, n, setup);
      s.variants.push_back({0, handle<VkShaderEXT>(&programs[n])});
   }

   void target(View *color, View *depth = nullptr)
   {
      const D3D10DDI_HRENDERTARGETVIEW v{color};
      table.pfnSetRenderTargets(h, &v, 1, 7, {depth});
   }
   void pixel_shader(Shader *s) { table.pfnPsSetShader(h, {s}); }
   void constants(Stage stage, UINT slot, Resource *b)
   {
      const D3D10DDI_HRESOURCE r{b};
      (stage == STAGE_VS ? table.pfnVsSetConstantBuffers : table.pfnPsSetConstantBuffers)(h, slot, 1, &r);
   }
   void stream(UINT slot, Resource *b, UINT stride, UINT offset)
   {
      const D3D10DDI_HRESOURCE r{b};
      table.pfnIaSetVertexBuffers(h, slot, 1, &r, &stride, &offset);
   }
   Steps draws(UINT count = 3, int line = __builtin_LINE())
   {
      if (!same(nvk.run(), {})) { /* Whatever is recorded between draws a test has to look at. */
         std::fprintf(stderr, "%s:%d: something is recorded before this draw\n", __FILE__, line);
         std::exit(1);
      }
      table.pfnDraw(h, count, 0);
      return nvk.run();
   }
   Steps ends() { end_rendering(&dev); return nvk.run(); }
   bool native() const { return dev.native.next && dev.rendering && !nvk.rendering; }
   bool ordinary() const { return !dev.native.next && dev.rendering && nvk.rendering; }
};

bool contains(const Steps &steps, const std::string &step) { return std::count(steps.begin(), steps.end(), step) == 1; }
bool unexpected(const Steps &steps, const char *what)
{
   std::fprintf(stderr, "%s among %zu steps up to %s\n", what, steps.size(), steps.empty() ? "none" : steps.back().c_str());
   return false;
}
/* A pass from here has no commands but barriers in it, and ends with a draw.
 * So does a recording which begins with one. */
bool begins(const Steps &steps, const std::string &last)
{
   for (const std::string &step : steps)
      if (is_command(step) && step != "CmdPipelineBarrier2")
         return unexpected(steps, step.c_str());
   return (steps.size() > 60 && steps.back() == last) || unexpected(steps, "too little");
}
/* And one of NVK's nothing else, unless something from here came before. */
bool begins_ordinary(const Steps &steps)
{
   for (const std::string &step : steps)
      if (!is_command(step) && (step != BARRIER || step != steps.front()))
         return unexpected(steps, step.c_str());
   return (steps.size() > 20 && contains(steps, "CmdBeginRendering") && steps.back() == "CmdDraw") || unexpected(steps, "too little");
}

/* ---- Contracts ---- */

/* It takes the interfaces for bindings, draws and passes, all for this device. */
void availability()
{
   {
      Fixture f;
      CHECK(f.dev.native.enabled && begins(f.draws(), draw(3)) && f.native());
   }
   void (*const spoils[])(Device &) = {
      [](Device &dev) { dev.vk.Native = {}; },
      [](Device &dev) { dev.vk.Native.owner = handle<VkDevice>(5); },
      [](Device &dev) { dev.vk.Binding = {}; },
      [](Device &dev) { const_cast<VulkanCaps *>(dev.caps)->cbSlots = 13; },
   };
   for (const auto spoil : spoils) {
      Fixture f(spoil);
      CHECK(!f.dev.native.enabled);
      const Steps steps = f.draws();
      CHECK(f.ordinary() && contains(steps, "CmdBeginRendering") && steps.back() == "CmdDraw");
      for (const std::string &step : steps) CHECK(is_command(step));
      CHECK(same(f.draws(), {"CmdDraw"}) && same(f.ends(), {"CmdEndRendering"}));
   }
}

/* Draws in one pass, and the passes behind it. */
void passes()
{
   Fixture f;
   auto &nvk = f.nvk;
   auto &hw = nvk.registers;
   const Steps first = f.draws();
   CHECK(begins(first, draw(3)) && f.native() && f.dev.passReady);
   /* The one sample is in the middle, and that is what shaders are told. */
   CHECK(nvk.table[SAMPLE_LOCATIONS / 4] == 0x88 && !nvk.table[SAMPLE_LOCATIONS / 4 + 1] && !nvk.table[SAMPLE_LOCATIONS / 4 + 3]);
   CHECK(hw[NVB197_SET_ANTI_ALIAS_SAMPLE_POSITIONS(0)] == 0x88888888);
   /* The target with the layers of the pass, where nothing else is one. */
   for (uint32_t w = 0; w < 9; ++w) CHECK(hw[NVB197_SET_COLOR_TARGET_A(0) + 4 * w] == (w == COLOR_LAYERS ? 1 : f.targets[0].words[w]));
   CHECK(hw[NVB197_SET_COLOR_COMPRESSION(0)] == f.targets[0].words[COLOR_COMPRESSION]);
   for (uint32_t i = 1; i < 8; ++i) CHECK(hw[NVB197_SET_COLOR_TARGET_FORMAT(i)] == NVB197_SET_COLOR_TARGET_FORMAT_V_DISABLED);
   CHECK(hw[NVB197_SET_SURFACE_CLIP_HORIZONTAL] == 32u << 16 && hw[NVB197_SET_SURFACE_CLIP_VERTICAL] == 16u << 16);
   CHECK(!hw[NVB197_SET_ZT_SELECT] && hw[NVB197_SET_CT_SELECT] == target_select(1));
   /* Every constant which nobody has bound is an empty buffer. */
   CHECK((nvk.buffers[GROUP_PS][2 + 3] == ConstantBuffer{0, 0}) && contains(first, write(NVB197_BIND_GROUP_CONSTANT_BUFFER(GROUP_PS), 5 << 4)));

   /* The same state again is the draw itself, five or six words behind the header. */
   CHECK(same(f.draws(6), {draw(6)}) && same(f.draws(), {draw(3)}));
   f.table.pfnDrawInstanced(f.h, 5, 9, 4, 7);
   CHECK(same(nvk.run(), {draw(5, 9, 4, 7)}));
   f.table.pfnDrawIndexed(f.h, 3, 1, -2); /* no index buffer */
   CHECK(nvk.run().empty());
   const uint64_t indices = f.buffers[0].slice.address();
   f.table.pfnIaSetIndexBuffer(f.h, {&f.buffers[0]}, DXGI_FORMAT_R16_UINT, 0x40);
   CHECK(same(f.draws(), {draw(3)}));
   f.table.pfnDrawIndexed(f.h, 3, 1, -2);
   CHECK(same(nvk.run(), {call(NVK_MME_BIND_IB, {uint32_t(indices >> 32), uint32_t(indices) + 0x40, (1 << 20) - 0x1040, VK_INDEX_TYPE_UINT16}),
                          draw_indexed(3, 1, 1, -2)}));
   f.table.pfnDrawIndexedInstanced(f.h, 12, 2, 37, -5, 19);
   CHECK(same(nvk.run(), {draw_indexed(12, 2, 37, -5, 19)}) && f.buffers[0].sliceLastUse == f.dev.recordingSeq());

   /* A pass has the layers which all of its targets have, and so do those
    * places which have no target. */
   f.ends();
   f.views[0].layers = 5; f.views[1].layers = 3;
   const D3D10DDI_HRENDERTARGETVIEW both[2] = {{&f.views[0]}, {&f.views[1]}}, upper[2] = {{}, {&f.views[1]}};
   f.table.pfnSetRenderTargets(f.h, both, 2, 6, {&f.views[2]});
   f.views[2].layers = 4;
   f.draws();
   for (uint32_t i = 0; i < 8; ++i) CHECK(hw[NVB197_SET_COLOR_TARGET_A(i) + 4 * COLOR_LAYERS] == 3);
   CHECK(hw[NVB197_SET_ZT_SELECT] == 1 && hw[NVB197_SET_ZT_SIZE_C] == f.targets[2].words[DEPTH_LAYERS] + 3);
   f.views[0].layers = f.views[1].layers = f.views[2].layers = 1;
   f.target(&f.views[0]);
   f.draws();
   for (uint32_t i = 0; i < 8; ++i) CHECK(hw[NVB197_SET_COLOR_TARGET_A(i) + 4 * COLOR_LAYERS] == 1);

   /* What is known stays known in the next pass, even with another target. */
   const uint32_t *const words = f.dev.native.next;
   CHECK(f.ends().empty() && !f.dev.native.next && !nvk.rendering);
   if (own_memory)
      CHECK(f.dev.commands.next == words && !f.dev.cmd);
   else
      CHECK(nvk.cursor == words && nvk.limit == words && !nvk.last);
   CHECK(same(f.draws(), {barrier(), draw(3)}) && f.native());
   f.target(&f.views[1]);
   Steps other = f.draws();
   CHECK(other.size() == 2 + TARGET_WORDS && other[1 + 3] == write(NVB197_SET_COLOR_TARGET_A(0) + 4 * 3, f.targets[1].words[3]));

   /* Nothing is written to a target which is not there, even below others. */
   f.table.pfnSetRenderTargets(f.h, both, 2, 6, {});
   CHECK(f.draws().back() == draw(3) && (nvk.calls[NVK_MME_SET_WRITE_MASK] == std::vector<uint32_t>{2, 0xff}));
   f.table.pfnSetRenderTargets(f.h, upper, 2, 6, {});
   CHECK(contains(f.draws(), call(NVK_MME_SET_WRITE_MASK, {2, 0xf0})));
   CHECK(hw[NVB197_SET_COLOR_TARGET_FORMAT(0)] == NVB197_SET_COLOR_TARGET_FORMAT_V_DISABLED && hw[NVB197_SET_COLOR_TARGET_A(1) + 4] == f.targets[1].words[1]);
   f.table.pfnSetRenderTargets(f.h, both, 2, 6, {});
   CHECK(contains(f.draws(), call(NVK_MME_SET_WRITE_MASK, {2, 0xff})) && hw[NVB197_SET_COLOR_TARGET_A(0) + 4] == f.targets[0].words[1]);
   f.target(&f.views[1]);
   f.draws();

   /* Not any more if NVK has used the 3D engine, for whatever it was. */
   const auto registers = hw;
   const auto calls = nvk.calls;
   CHECK(f.ends().empty());
   f.blit();
   for (auto &r : hw) r.second = UNUSED;
   nvk.calls.clear();
   CHECK(begins(f.draws(), draw(3)));
   for (const auto &r : registers)
      CHECK(hw[r.first] == r.second || !std::count_if(first.begin(), first.end(), [&](const std::string &step) {
         return !step.compare(0, step.find(':'), write(r.first, 0), 0, step.find(':')); }));
   for (uint32_t n : {NVK_MME_SET_WRITE_MASK, NVK_MME_SET_VIEWPORT_MIN_MAX_Z, NVK_MME_SET_Z_CLAMP, NVK_MME_SET_VB_ENABLES, NVK_MME_SET_ANTI_ALIAS})
      CHECK(!nvk.calls[n].empty() && nvk.calls[n] == calls.at(n));

   /* Or in another command buffer. */
   CHECK(f.dev.stats.nativePasses == 10 && f.dev.stats.renderPasses == 10);
   CHECK(SUCCEEDED(flush(&f.dev, false)) && !f.dev.native.next && !f.dev.stats.nativePasses && !f.dev.stats.nativeDraws);
   f.table.pfnDraw(f.h, 3, 0);
   CHECK(begins(nvk.run(), draw(3)) && f.dev.stats.nativePasses == 1 && !f.dev.stats.nativeDraws);
   CHECK(same(f.draws(), {draw(3)}) && f.ends().empty() && f.dev.stats.nativeDraws == 2 && f.dev.stats.draws == 2);
   f.draws();
   CHECK(f.ends().empty() && f.dev.stats.nativeDraws == 3 && f.dev.stats.nativePasses == 2);

   /* Nothing is drawn, or even begun, without a device. */
   f.dev.lost = DXGI_ERROR_DEVICE_REMOVED;
   CHECK(f.draws().empty() && !f.dev.native.next);
}

/* A shader which reads its own target waits for every draw before. Those are
 * recorded here nevertheless. */
void feedback()
{
   Fixture f;
   View &texture = f.views[3];
   texture.res = &f.images[0];
   texture.cache[0].image = f.images[0].storage.image;
   const D3D10DDI_HSHADERRESOURCEVIEW srv{&texture};
   f.table.pfnPsSetShaderResources(f.h, 2, 1, &srv);
   f.pixel_shader(&f.ps[1]);
   CHECK(begins(f.draws(), draw(3)) && f.native() && !f.dev.passReady);
   CHECK(same(f.draws(4), {barrier(), draw(4)}) && f.native() && !f.dev.passReady);
   f.pixel_shader(&f.ps[0]);
   f.draws();
   CHECK(f.dev.passReady && same(f.draws(), {draw(3)}));
}

/* What only NVK does is in a pass of its own with everything bound again, and
 * so is whatever comes behind it until that pass ends. */
void refusals()
{
   Fixture f;
   auto &nvk = f.nvk;
   f.constants(STAGE_VS, 13, &f.buffers[1]);
   f.constants(STAGE_PS, 3, &f.buffers[2]);
   const D3D10DDI_HSHADERRESOURCEVIEW srv{&f.views[3]};
   f.table.pfnPsSetShaderResources(f.h, 2, 1, &srv);
   f.pixel_shader(&f.ps[1]);
   CHECK(begins(f.draws(), draw(3)) && same(f.draws(), {draw(3)}));

   /* All that is bound, where NVK looks for it. */
   auto bound_for_nvk = [&] {
      const uint32_t srv = f.dev.vk.Binding.get_image_handle(handle<VkImageView>(&f.targets[3]));
      const bool all[] = {
         nvk.bound_shaders[0] == handle<VkShaderEXT>(&f.programs[0]), nvk.bound_shaders[4] == handle<VkShaderEXT>(&f.programs[2]),
         nvk.constants[13] == ConstantBuffer{f.buffers[1].slice.address(), 0x1000},
         nvk.constants[STAGE_PS * D3D_CB_SLOTS + 3] == ConstantBuffer{f.buffers[2].slice.address(), 0x1000},
         nvk.handles[STAGE_PS * 48 + 16 + 2] == srv};
      for (unsigned i = 0; i < std::size(all); ++i)
         if (!all[i]) std::fprintf(stderr, "binding %u is not there\n", i);
      return all[0] && all[1] && all[2] && all[3] && all[4];
   };
   auto forget = [&] { nvk.constants.clear(); nvk.handles.clear(); std::fill_n(nvk.bound_shaders, 6, VkShaderEXT(VK_NULL_HANDLE)); };
   /* `change` makes the next draw one for NVK, `restore` those behind it not. */
   auto refused = [&](auto change, auto restore) {
      forget();
      CHECK(f.native());
      const uint32_t passes = f.dev.stats.renderPasses, native = f.dev.stats.nativePasses;
      change();
      CHECK(begins_ordinary(f.draws()) && f.ordinary() && bound_for_nvk());
      CHECK(f.dev.stats.renderPasses == passes + 1 && f.dev.stats.nativePasses == native && same(f.draws(), {"CmdDraw"}));
      restore();
      f.ends();
      CHECK(begins(f.draws(), draw(3)) && f.native() && same(f.draws(), {draw(3)}));
      CHECK(f.dev.stats.nativePasses == native + 1 && f.dev.stats.renderPasses == passes + 2);
   };
   RasterizerState several = f.raster, forced = f.raster;
   several.samples = VK_SAMPLE_COUNT_4_BIT;
   f.adapter.vk.caps.tirColorSamples = VK_SAMPLE_COUNT_4_BIT;
   forced.forceSampleCount = true;
   for (RasterizerState *state : {&several, &forced})
      refused([&] { f.table.pfnSetRasterizerState(f.h, {state}); }, [&] { f.table.pfnSetRasterizerState(f.h, {}); });
   /* A target which NVK does not give the words of. */
   f.targets[1].fits = false;
   refused([&] { f.target(&f.views[1]); }, [&] { f.targets[1].fits = true; });
   f.target(&f.views[0]);
   f.draws();
   f.targets[2].fits = false;
   refused([&] { f.target(&f.views[0], &f.views[2]); }, [&] { f.target(&f.views[0]); });
   f.targets[2].fits = true;

   /* Shaders with something in descriptor sets, or which streams out. */
   Shader sets[3];
   for (unsigned i = 0; i < 3; ++i) {
      Shader &s = sets[i];
      s.dev = &f.dev; s.stage = STAGE_PS; s.cbMask = f.ps[1].cbMask; s.samplerMask = f.ps[1].samplerMask;
      s.srvMask[0] = 1 << 2; s.srvKind[2] = 5;
      s.variants = f.ps[1].variants;
   }
   sets[0].uavMask = 1;
   sets[1].srvMask[1] = 1 << 0; sets[1].srvKind[32] = 5;
   sets[2].so = std::make_shared<StreamOutput>(StreamOutput{{}, 0, false});
   for (Shader &s : sets) {
      s.srvs_known();
      CHECK(s.native == Shader::Native::Unknown);
      forget();
      f.pixel_shader(&s);
      const Steps steps = f.draws();
      CHECK(f.ordinary() && begins_ordinary(steps) && bound_for_nvk() && s.native == Shader::Native::Unfit);
      f.pixel_shader(&f.ps[1]);
      CHECK(f.draws().back() == "CmdDraw" && f.ordinary() && same(f.ends(), {"CmdEndRendering"}) && begins(f.draws(), draw(3)));
   }
   CHECK(f.ps[1].native == Shader::Native::Fits && f.vs.native == Shader::Native::Fits);

   /* The arguments of a draw may be on the GPU. */
   Resource &args = f.buffers[0];
   args.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
   forget();
   DrawIndirect11(f.h, {&args}, 0);
   const Steps indirect = nvk.run();
   CHECK(f.ordinary() && !f.dev.native.refused && contains(indirect, "CmdBeginRendering") && indirect.back() == "CmdDrawIndirect" && bound_for_nvk());
   CHECK(same(f.draws(), {"CmdDraw"}) && same(f.ends(), {"CmdEndRendering"}) && begins(f.draws(), draw(3)));
   DrawIndirect11(f.h, {&args}, 2); /* This is not one, and so nothing ends. */
   CHECK(f.native() && nvk.run().empty() && !f.dev.native.refused);
   f.dev.lost = S_OK;
   /* Or only the number of vertices, if a draw before has made them. */
   Resource &captured = f.buffers[1];
   f.adapter.vk.caps.transformFeedback = true;
   f.stream(0, &captured, 16, 0);
   f.table.pfnDrawAuto(f.h);
   CHECK(f.native() && nvk.run().empty()); /* none did */
   captured.soCounter = {&f.chunk, 0x8000, 4};
   captured.soVertexStride = 16;
   forget();
   f.table.pfnDrawAuto(f.h);
   const Steps automatic = nvk.run();
   CHECK(f.ordinary() && !f.dev.native.refused && automatic.back() == "CmdDrawIndirectByteCountEXT" && bound_for_nvk());
   CHECK(same(f.ends(), {"CmdEndRendering"}) && begins(f.draws(), draw(3)));

   /* NVK may know only when a shader is bound that it has to do that. The draw
    * is there once then, and the next one with this shader does not try. */
   f.programs[3].fits = false;
   f.pixel_shader(&f.ps[2]);
   const Steps late = f.draws();
   CHECK(f.ordinary() && !f.dev.native.again && f.ps[2].native == Shader::Native::Unfit);
   CHECK(contains(late, "CmdBeginRendering") && contains(late, "CmdDraw") && late.back() == "CmdDraw");
   CHECK(nvk.bound_shaders[4] == handle<VkShaderEXT>(&f.programs[3]) && nvk.bound_shaders[0] == handle<VkShaderEXT>(&f.programs[0]));
   for (const std::string &step : late) CHECK(step.compare(0, 6, "call 0") && step != draw(3));
   CHECK(same(f.ends(), {"CmdEndRendering"}) && same(f.draws(), {"CmdPipelineBarrier2", "CmdBeginRendering", "CmdDraw"}));
   f.pixel_shader(&f.ps[1]);
   CHECK(f.draws().back() == "CmdDraw" && same(f.ends(), {"CmdEndRendering"}) && begins(f.draws(), draw(3)));
   /* Or when the same shader needs another variant for the next blend state. */
   BlendState dual{};
   dual.dualSource = dual.dualSourceEncoded = true;
   f.ps[0].variants.push_back({1u << 31, handle<VkShaderEXT>(&f.programs[3])});
   f.pixel_shader(&f.ps[0]);
   CHECK(f.draws().back() == draw(3) && f.native());
   const FLOAT factor[4] = {};
   f.table.pfnSetBlendState(f.h, {&dual}, factor, ~0u);
   const Steps variant = f.draws();
   CHECK(f.ordinary() && !f.dev.native.again && contains(variant, "CmdBeginRendering") && variant.back() == "CmdDraw");
   CHECK(nvk.bound_shaders[4] == handle<VkShaderEXT>(&f.programs[3]) && f.ps[0].native == Shader::Native::Unfit);
}

/* In a pass of NVK's a draw is a call of NVK's macro as well, as long as NVK
 * has nothing left to do for it. */
void ordinary_passes()
{
   Fixture f([](Device &dev) { dev.vk.Native = {}; });
   auto &nvk = f.nvk;
   auto &stats = f.dev.stats;
   nvk.dynamic[0] = 0;
   const Steps first = f.draws();
   CHECK(f.ordinary() && first.back() == draw(3) && contains(first, "CmdBeginRendering"));
   CHECK(same(f.draws(5), {draw(5)}));
   f.constants(STAGE_PS, 3, &f.buffers[1]);
   CHECK(same(f.draws(), {"set_constant_buffers", draw(3)}));
   f.table.pfnIaSetIndexBuffer(f.h, {&f.buffers[0]}, DXGI_FORMAT_R16_UINT, 0x40);
   f.table.pfnDrawIndexedInstanced(f.h, 3, 2, 1, -2, 7);
   CHECK(nvk.run().back() == draw_indexed(3, 2, 1, -2, 7) && stats.gm20bDraws == 4 && stats.draws == 4);

   /* Without vertices it is left to NVK, and does not count as refused. */
   CHECK(same(f.draws(0), {"CmdDraw"}));
   f.table.pfnDrawInstanced(f.h, 3, 0, 0, 0);
   CHECK(same(nvk.run(), {"CmdDraw"}));
   f.ends();
   CHECK(f.draws(0).back() == "CmdDraw" && same(f.draws(), {draw(3)}));
   CHECK(stats.gm20bDraws == 5 && !stats.gm20bFallbacks && stats.draws == 8);

   /* One which is captured is between the commands which begin and end that,
    * and so is every one behind it. */
   Shader gs;
   f.program(gs, STAGE_GS, 3, 0);
   gs.so = std::make_shared<StreamOutput>(StreamOutput{{}, 16, false});
   f.adapter.vk.caps.transformFeedback = true;
   f.adapter.vk.caps.maxFeedbackBuffer = UINT_MAX;
   f.buffers[2].bind |= D3D10_DDI_BIND_STREAM_OUTPUT;
   f.buffers[2].soCounter = {&f.chunk, 0x8000, 4};
   f.table.pfnGsSetShader(f.h, {&gs});
   CHECK(f.draws().back() == draw(3));
   const D3D10DDI_HRESOURCE output{&f.buffers[2]};
   const UINT offset = UINT_MAX;
   f.table.pfnSoSetTargets(f.h, 1, 3, &output, &offset);
   const Steps captured{"CmdBindTransformFeedbackBuffersEXT", "CmdBeginTransformFeedbackEXT", "CmdDraw", "CmdEndTransformFeedbackEXT"};
   for (unsigned i = 0; i < 3; ++i) {
      const Steps steps = f.draws();
      CHECK(steps.size() > 4 && same({steps.end() - 4, steps.end()}, captured) && !f.dev.passReady);
   }
   CHECK(stats.gm20bDraws == 6 && stats.gm20bFallbacks == 3 && f.buffers[2].soVertexStride == 16);
   f.table.pfnSoSetTargets(f.h, 0, 4, nullptr, nullptr);
   CHECK(f.draws().back() == draw(3) && same(f.draws(), {draw(3)}));
}

/* What is set again takes no words, and a part of it only its own. */
void state()
{
   Fixture f;
   auto &nvk = f.nvk;
   f.target(&f.views[0], &f.views[2]);
   f.vs.inputRegisters = 1;
   f.table.pfnIaSetInputLayout(f.h, {&f.layout});
   const D3D10_DDI_VIEWPORT viewports[3] = {{0, 0, 32, 16, 0, 1}, {0, 0, 8, 8, 0, 1}, {4, 2, 8, 8, 0.25f, 0.5f}};
   auto viewport = [&](UINT count, const D3D10_DDI_VIEWPORT *v) { f.table.pfnSetViewports(f.h, count, 16 - count, v); return f.draws(); };
   CHECK(begins(f.draws(), draw(3)));
   viewport(2, viewports);
   for (unsigned i = 0; i < 2; ++i) {
      f.dev.dirty |= DIRTY_VERTEX_INPUT | DIRTY_VERTEX_BUFFERS | DIRTY_TOPOLOGY | DIRTY_RASTERIZER | DIRTY_DEPTH_STENCIL | DIRTY_BLEND |
                     DIRTY_VIEWPORTS | DIRTY_SCISSORS | DIRTY_SHADERS;
      CHECK(same(f.draws(), {draw(3)}));
   }

   /* Applications may choose any bits for some registers. None of them are
    * those of a register which nobody has set yet. */
   {
      Fixture fresh;
      RasterizerState raster{};
      FLOAT ones[4];
      std::memset(ones, 0xff, sizeof(ones));
      raster.desc = {D3D10_DDI_FILL_SOLID, D3D10_DDI_CULL_NONE, FALSE, 0, ones[0], ones[0], TRUE, FALSE, FALSE, FALSE};
      fresh.table.pfnSetRasterizerState(fresh.h, {&raster});
      fresh.table.pfnSetBlendState(fresh.h, {}, ones, ~0u);
      const Steps first = fresh.draws();
      for (uint32_t method : {NVB197_SET_SLOPE_SCALE_DEPTH_BIAS, NVB197_SET_DEPTH_BIAS_CLAMP, NVB197_SET_BLEND_CONST_RED, NVB197_SET_BLEND_CONST_ALPHA})
         CHECK(contains(first, write(method, ~0u)));
   }
   driver = &nvk;

   /* One rectangle more or less, and one which moves. */
   CHECK(nvk.reg(NVB197_SET_SCISSOR_ENABLE(1)) == 1 && nvk.reg(NVB197_SET_SCISSOR_HORIZONTAL(1)) == 32u << 16);
   for (unsigned i = 0; i < 2; ++i) CHECK(nvk.reg(NVB197_SET_VIEWPORT_COORDINATE_SWIZZLE(i)) == viewport_swizzle);
   Steps steps = viewport(1, viewports);
   CHECK(same(steps, {write(NVB197_SET_SCISSOR_ENABLE(1), 0), draw(3)}));
   steps = viewport(2, viewports + 1);
   CHECK(nvk.reg(NVB197_SET_VIEWPORT_SCALE_X(0)) == float_bits(4) && nvk.reg(NVB197_SET_VIEWPORT_OFFSET_X(1)) == float_bits(8));
   CHECK(nvk.reg(NVB197_SET_VIEWPORT_CLIP_HORIZONTAL(1)) == (4 | 8 << 16) && nvk.reg(NVB197_SET_VIEWPORT_CLIP_VERTICAL(1)) == (2 | 8 << 16));
   CHECK(contains(steps, call(NVK_MME_SET_VIEWPORT_MIN_MAX_Z, {1, float_bits(0.25f), float_bits(0.5f)})) && nvk.reg(NVB197_SET_SCISSOR_ENABLE(1)) == 1);
   CHECK(!contains(steps, call(NVK_MME_SET_VIEWPORT_MIN_MAX_Z, {0, 0, float_bits(1)})));
   /* The range of depth is what is between the two ends, in either order. */
   const D3D10_DDI_VIEWPORT turned{0, 0, 32, 16, 0.75f, 0.5f};
   steps = viewport(1, &turned);
   CHECK(contains(steps, call(NVK_MME_SET_VIEWPORT_MIN_MAX_Z, {0, float_bits(0.5f), float_bits(0.75f)})));
   CHECK(nvk.reg(NVB197_SET_VIEWPORT_SCALE_Z(0)) == float_bits(-0.25f) && nvk.reg(NVB197_SET_VIEWPORT_OFFSET_Z(0)) == float_bits(0.75f));
   viewport(1, viewports);

   /* Which face it is makes no difference as long as none is left out. */
   constexpr uint32_t cull = NVB197_OGL_SET_CULL, face = NVB197_OGL_SET_CULL_FACE;
   RasterizerState front{}, none{};
   front.desc = {D3D10_DDI_FILL_SOLID, D3D10_DDI_CULL_FRONT, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE};
   none.desc = front.desc;
   none.desc.CullMode = D3D10_DDI_CULL_NONE;
   auto raster = [&](RasterizerState *s) { f.table.pfnSetRasterizerState(f.h, {s}); return f.draws(); };
   CHECK(same(raster(&front), {write(face, NVB197_OGL_SET_CULL_FACE_V_FRONT), draw(3)}));
   CHECK(same(raster(&none), {write(cull, 0), draw(3)}) && same(raster(&front), {write(cull, 1), draw(3)}));
   CHECK(same(raster(nullptr), {write(face, NVB197_OGL_SET_CULL_FACE_V_BACK), draw(3)}));

   /* The same for a logic operation, which only integers have here. */
   constexpr uint32_t logic = NVB197_SET_LOGIC_OP, function = NVB197_SET_LOGIC_OP_FUNC, constant = NVB197_SET_BLEND_CONST_RED;
   BlendState states[2]{};
   states[0].equations[0] = states[1].equations[0] = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                                      VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
   states[0].desc.RenderTargetWriteMask[0] = states[1].desc.RenderTargetWriteMask[0] = 0xf;
   states[0].logicOpEnabled = states[1].logicOpEnabled = true;
   states[0].logicOp = VK_LOGIC_OP_XOR;
   states[1].logicOp = VK_LOGIC_OP_INVERT;
   auto blend = [&](BlendState *s, FLOAT red) { const FLOAT c[4] = {red, 0, 0, 0}; f.table.pfnSetBlendState(f.h, {s}, c, ~0u); return f.draws(); };
   blend(nullptr, 0);
   CHECK(same(blend(&states[0], 0), {write(logic, 1), write(function, NVB197_SET_LOGIC_OP_FUNC_V_XOR), draw(3)}));
   CHECK(same(blend(&states[1], 0), {write(function, NVB197_SET_LOGIC_OP_FUNC_V_INVERT), draw(3)}));
   CHECK(same(blend(nullptr, 0), {write(logic, 0), draw(3)}) && same(blend(&states[1], 0), {write(logic, 1), draw(3)}));
   CHECK(same(blend(nullptr, 0.5f), {write(logic, 0), write(constant, float_bits(0.5f)), write(constant + 4, 0), write(constant + 8, 0),
                                     write(constant + 12, 0), draw(3)}));

   /* Lines of Direct3D 9 are smooth if the application wants that. */
   constexpr uint32_t one_sample = NVB197_SET_LINE_MULTISAMPLE_OVERRIDE, smooth = NVB197_SET_ANTI_ALIASED_LINE;
   RasterizerState lines{};
   lines.desc = front.desc;
   blend(nullptr, 0);
   raster(&lines);
   f.adapter.vk.caps.bresenhamLines = true;
   f.table.pfnIaSetTopology(f.h, legacy_line_list);
   CHECK(contains(f.draws(), write(one_sample, 1)) && !nvk.reg(smooth));
   RasterizerState antialiased = lines;
   antialiased.legacySmoothLine = true;
   CHECK(same(raster(&antialiased), {write(one_sample, 1), write(smooth, 1), draw(3)}));
   CHECK(same(raster(&lines), {write(one_sample, 1), write(smooth, 0), draw(3)}));
   f.table.pfnIaSetTopology(f.h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   CHECK(contains(f.draws(), write(one_sample, 0)));

   /* Only 16 of the bits are for samples, and a strip is what can be cut. */
   const FLOAT zero[4] = {};
   blend(nullptr, 0);
   f.table.pfnSetBlendState(f.h, {}, zero, 0xffff);
   CHECK(same(f.draws(), {draw(3)}));
   f.table.pfnSetBlendState(f.h, {}, zero, 0);
   constexpr uint32_t mask = NVB197_SET_SAMPLE_MASK_X0_Y0;
   CHECK(same(f.draws(), {write(mask, 0), write(mask + 4, 0), write(mask + 8, 0), write(mask + 12, 0), draw(3)}));
   f.table.pfnIaSetTopology(f.h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   CHECK(same(f.draws(), {write(NVB197_SET_PRIMITIVE_TOPOLOGY, NVB197_SET_PRIMITIVE_TOPOLOGY_V_TRIANGLESTRIP),
                          write(NVB197_SET_DA_PRIMITIVE_RESTART, 1), draw(3)}));
}

/* Shaders which have most of their setup in common replace each other with what
 * is different. */
void shaders()
{
   Fixture f;
   auto &nvk = f.nvk;
   constexpr uint32_t g = GROUP_PS;
   Program &first = f.programs[1], &second = f.programs[3];
   const std::string program[2] = {write(NVB197_SET_PIPELINE_PROGRAM(g + 1), first.native.program),
                                   write(NVB197_SET_PIPELINE_PROGRAM(g + 1), second.native.program)};
   const std::string registers[2] = {write(NVB197_SET_PIPELINE_REGISTER_COUNT(g + 1), 5), write(NVB197_SET_PIPELINE_REGISTER_COUNT(g + 1), 7)};
   const std::string on = write(NVB197_SET_PIPELINE_SHADER(g + 1), 1 | (g + 1) << 4), off = write(NVB197_SET_PIPELINE_SHADER(g + 1), (g + 1) << 4);
   f.draws();
   f.pixel_shader(&f.ps[2]);
   CHECK(same(f.draws(), {program[1], registers[1], draw(3)}) && same(f.draws(), {draw(3)}));
   /* Without a pixel shader the last one is still set up. */
   f.pixel_shader(nullptr);
   CHECK(same(f.draws(), {off, draw(3)}) && same(f.draws(), {draw(3)}));
   f.pixel_shader(&f.ps[2]);
   CHECK(same(f.draws(), {on, draw(3)}));
   f.pixel_shader(nullptr);
   CHECK(same(f.draws(), {off, draw(3)}));
   f.pixel_shader(&f.ps[0]);
   CHECK(same(f.draws(), {on, program[0], registers[0], draw(3)}));

   /* The data of a shader is the second buffer of its stage. */
   second.native.data_address = UINT64_C(0x7'0000'0100);
   second.native.data_size = 0x90;
   second.native.registers = 5;
   f.pixel_shader(&f.ps[2]);
   const Steps data = f.draws();
   CHECK(data.size() == 1 + 3 + 1 + 1 + 1 && data[0] == program[1] && data[4] == write(NVB197_BIND_GROUP_CONSTANT_BUFFER(g), 1 | 1 << 4));
   CHECK((nvk.buffers[g][1] == ConstantBuffer{second.native.data_address, 0x100}));
   f.pixel_shader(&f.ps[0]);
   CHECK(same(f.draws(), {program[0], draw(3)}));
   f.pixel_shader(&f.ps[2]);
   CHECK(same(f.draws(), {program[1], draw(3)})); /* It is still there. */
   second.native.data_size = 0x18000; /* more than a buffer can have */
   f.pixel_shader(&f.ps[0]); f.draws();
   f.pixel_shader(&f.ps[2]); f.draws();
   CHECK((nvk.buffers[g][1] == ConstantBuffer{second.native.data_address, 0x10000}));

   /* Behind another setup the last shader of the same kind is of no use. */
   Program &third = f.programs[2];
   second.native.setup = third.native.setup = 0x66;
   second.native.registers = 7; /* as in its words */
   third.native.registers = first.native.registers;
   third.native.program = first.native.program;
   for (Shader *s : {&f.ps[0], &f.ps[2], &f.ps[1]}) { f.pixel_shader(s); f.draws(); }
   CHECK(nvk.reg(NVB197_SET_PIPELINE_REGISTER_COUNT(g + 1)) == third.native.registers);
   CHECK(nvk.reg(NVB197_SET_PIPELINE_PROGRAM(g + 1)) == third.native.program);

   /* Setup without a number is not like any other, and always complete. */
   first.native.setup = third.native.setup = 0;
   f.pixel_shader(&f.ps[0]);
   f.draws();
   f.pixel_shader(&f.ps[1]);
   CHECK(f.draws().size() == 4 + 1);
   for (unsigned i = 0; i < 2; ++i) {
      f.pixel_shader(&f.ps[0]);
      CHECK(f.draws().size() == 4 + 1);
      f.pixel_shader(&f.ps[2]);
      CHECK(f.draws().size() == 4 + 1);
   }

   /* The last stage before the rasterizer has something of its own. */
   Shader other;
   Program &vertex = f.programs[2];
   f.program(other, STAGE_VS, 2, 0x11);
   const std::string last = write(NVB197_SET_ATTRIBUTE_POINT_SIZE, 2);
   f.table.pfnVsSetShader(f.h, {&other});
   Steps steps = f.draws();
   CHECK(steps.size() == 3 && !contains(steps, last)); /* as in the one before */
   vertex.native.last_setup = 0x23;
   f.table.pfnVsSetShader(f.h, {&f.vs}); f.draws();
   f.table.pfnVsSetShader(f.h, {&other}); steps = f.draws();
   CHECK(steps.size() == 4 && steps[2] == last && steps[3] == draw(3));
   f.table.pfnVsSetShader(f.h, {&f.vs}); steps = f.draws();
   CHECK(steps.size() == 4 && steps[2] == write(NVB197_SET_ATTRIBUTE_POINT_SIZE, 0));
   vertex.native.last_setup = f.programs[0].native.last_setup = 0;
   for (Shader *s : {&other, &f.vs}) {
      f.table.pfnVsSetShader(f.h, {s});
      CHECK(f.draws().size() == 4);
   }
   /* That is the geometry shader as long as there is one. */
   Shader geometry;
   f.program(geometry, STAGE_GS, 3, 0x44);
   f.pixel_shader(&f.ps[0]);
   f.draws();
   f.programs[3].native.last_setup = 0x24;
   f.programs[3].native.data_size = 0;
   f.table.pfnGsSetShader(f.h, {&geometry});
   steps = f.draws();
   CHECK(steps.size() == 6 && steps[0] == write(NVB197_SET_PIPELINE_SHADER(GROUP_GS + 1), 1 | (GROUP_GS + 1) << 4) &&
         steps[4] == write(NVB197_SET_ATTRIBUTE_POINT_SIZE, 3) && steps[5] == draw(3));
   f.table.pfnVsSetShader(f.h, {&other});
   CHECK(!contains(f.draws(), write(NVB197_SET_ATTRIBUTE_POINT_SIZE, 2)));
   f.table.pfnGsSetShader(f.h, {});
   CHECK(same(f.draws(), {write(NVB197_SET_PIPELINE_SHADER(GROUP_GS + 1), (GROUP_GS + 1) << 4), write(NVB197_SET_ATTRIBUTE_POINT_SIZE, 2), draw(3)}));
}

/* Constant buffers have the same place in every shader, and stay there. */
void constants()
{
   Fixture f;
   auto &nvk = f.nvk;
   auto expect = [&](uint32_t g, uint32_t slot, uint64_t address, uint32_t size) {
      const uint32_t bind = NVB197_BIND_GROUP_CONSTANT_BUFFER(g);
      if (!size)
         return Steps{write(bind, (slot + 2) << 4), draw(3)};
      return Steps{write(NVB197_SET_CONSTANT_BUFFER_SELECTOR_A, size), write(NVB197_SET_CONSTANT_BUFFER_SELECTOR_B, uint32_t(address >> 32)),
                   write(NVB197_SET_CONSTANT_BUFFER_SELECTOR_C, uint32_t(address)), write(bind, 1 | (slot + 2) << 4),
                   call(NVK_MME_SELECT_CB0, {0}), draw(3)};
   };
   Resource &b = f.buffers[1], &c = f.buffers[2];
   f.draws();
   f.constants(STAGE_PS, 3, &b);
   CHECK(same(f.draws(), expect(GROUP_PS, 3, b.slice.address(), 0x1000)) && b.sliceLastUse == f.dev.recordingSeq() && same(f.draws(), {draw(3)}));
   f.constants(STAGE_VS, 13, &c);
   CHECK(same(f.draws(), expect(GROUP_VS, 13, c.slice.address(), 0x1000)));
   /* Nobody reads this one yet. The next shader does, and then the last ones
    * are still where they were. */
   f.constants(STAGE_PS, 7, &c);
   CHECK(same(f.draws(), {draw(3)}));
   f.constants(STAGE_PS, 3, &c); /* nor when there is something else to do */
   CHECK(same(f.draws(), expect(GROUP_PS, 3, c.slice.address(), 0x1000)));
   f.constants(STAGE_PS, 3, &b);
   f.draws();
   f.ps[2].cbMask = 1 << 7;
   f.pixel_shader(&f.ps[2]);
   Steps steps = f.draws();
   CHECK(steps.size() == 2 + 6 && (nvk.buffers[GROUP_PS][2 + 7] == ConstantBuffer{c.slice.address(), 0x1000}));
   f.pixel_shader(&f.ps[0]);
   CHECK(f.draws().size() == 3);
   f.pixel_shader(&f.ps[2]);
   CHECK(f.draws().size() == 3);
   f.pixel_shader(&f.ps[0]);
   f.draws();
   f.constants(STAGE_PS, 3, nullptr);
   CHECK(same(f.draws(), expect(GROUP_PS, 3, 0, 0)) && same(f.draws(), {draw(3)}));

   /* As long as the hardware takes: in steps of 256 bytes, and up to 64 KiB. */
   b.size = b.slice.size = 0x110;
   f.constants(STAGE_PS, 3, &b);
   CHECK(same(f.draws(), expect(GROUP_PS, 3, b.slice.address(), 0x200)));
   Resource large = b;
   large.size = large.slice.size = 0x20000;
   large.slice.offset = 0x40000;
   f.constants(STAGE_PS, 3, &large);
   CHECK(same(f.draws(), expect(GROUP_PS, 3, large.slice.address(), 0x10000)));
   /* Other storage for the same buffer, as after a rename. */
   large.slice.offset = 0x60000;
   constants_changed(&f.dev, STAGE_PS, 1 << 3);
   CHECK(same(f.draws(), expect(GROUP_PS, 3, large.slice.address(), 0x10000)));
   constants_changed(&f.dev, STAGE_PS, 1 << 3);
   CHECK(same(f.draws(), {draw(3)}));

   /* Between passes it is not known who takes them. */
   CHECK(f.ends().empty());
   f.constants(STAGE_PS, 3, &c);
   CHECK(nvk.run().empty());
   Steps next = expect(GROUP_PS, 3, c.slice.address(), 0x1000);
   next.insert(next.begin(), barrier());
   CHECK(same(f.draws(), next));
   CHECK(nvk.constants.empty() && nvk.handles.empty());

   /* UAM's shaders look up the length, in the root table as the handles are. */
   f.dev.vk.GmShader.upload = [](VkDevice, const tgd3d_gm20b_program *, VkShaderEXT *) VKAPI_CALL -> VkResult { return VK_ERROR_UNKNOWN; };
   f.constants(STAGE_VS, 13, &b);
   steps = f.draws();
   CHECK(steps.size() == 7 && steps[5] == root(HANDLES + 4 * (TGD3D_GM20B_VS_LENGTHS + 13), {0x11}));
}

/* Textures and samplers are words of the root table. */
void handles()
{
   Fixture f;
   auto &nvk = f.nvk;
   const uint32_t slot = HANDLES + 4 * (STAGE_PS * 48 + 16 + 2);
   const uint32_t texture = f.dev.vk.Binding.get_image_handle(handle<VkImageView>(&f.targets[3]));
   auto srv = [&](View *v) { const D3D10DDI_HSHADERRESOURCEVIEW s{v}; f.table.pfnPsSetShaderResources(f.h, 2, 1, &s); };
   f.pixel_shader(&f.ps[1]);
   CHECK(begins(f.draws(), draw(3)) && nvk.table[slot / 4] == 0);
   srv(&f.views[3]);
   CHECK(same(f.draws(), {root(slot, {texture}), draw(3)}) && same(f.draws(), {draw(3)}));
   CHECK(f.images[3].storage.lastUse == f.dev.recordingSeq());
   srv(nullptr);
   srv(&f.views[3]);
   CHECK(same(f.draws(), {draw(3)}));
   CHECK(f.ends().empty() && same(f.draws(), {barrier(), draw(3)}));
   CHECK(nvk.handles.empty());
}

/* Vertices: what an application may ask for and the hardware does not have. */
void vertices()
{
   Fixture f;
   auto &nvk = f.nvk;
   f.vs.inputRegisters = 1;
   auto &element = f.layout.elements[0];
   f.stream(2, &f.buffers[0], 12, 0x20);
   f.table.pfnIaSetInputLayout(f.h, {&f.layout});
   CHECK(begins(f.draws(), draw(3)));
   const uint64_t address = f.buffers[0].slice.address() + 0x20;
   const uint32_t high = uint32_t(address >> 32), low = uint32_t(address);
   CHECK((nvk.calls[NVK_MME_BIND_VB] == std::vector<uint32_t>{2, high, low, 0xfe0}) &&
         (nvk.calls[NVK_MME_SET_VB_STRIDE] == std::vector<uint32_t>{2 << 16 | 12}) && (nvk.calls[NVK_MME_SET_VB_ENABLES] == std::vector<uint32_t>{4}));
   CHECK(nvk.reg(NVB197_SET_VERTEX_ATTRIBUTE_A(0)) == (uint32_t(VK_FORMAT_R32G32B32_SFLOAT) << 21 | 2));
   CHECK(!nvk.reg(NVB197_SET_VERTEX_STREAM_INSTANCE_A(2)) && f.buffers[0].sliceLastUse == f.dev.recordingSeq());
   /* The stride alone, of which the macro has 16 bits. */
   f.stream(2, &f.buffers[0], 16, 0x20);
   CHECK(same(f.draws(), {call(NVK_MME_SET_VB_STRIDE, {2 << 16 | 16}), draw(3)}));
   f.stream(2, &f.buffers[0], 0x50010, 0x20);
   CHECK(same(f.draws(), {draw(3)}));
   f.stream(2, &f.buffers[0], 16, 0x40);
   CHECK(same(f.draws(), {call(NVK_MME_BIND_VB, {2, high, low + 0x20, 0xfc0}), draw(3)}));
   /* Nothing there reads as zeros, from a page for that. The KMD wants its
    * address right in front of the call. */
   f.stream(2, nullptr, 0, 0);
   CHECK(same(f.draws(), {write(scratch(NVK_MME_SCRATCH_ZERO_ADDR_HI), uint32_t(ZERO_PAGE >> 32)),
                          write(scratch(NVK_MME_SCRATCH_ZERO_ADDR_HI) + 4, uint32_t(ZERO_PAGE)), call(NVK_MME_BIND_VB, {2, 0, 0, 0}),
                          call(NVK_MME_SET_VB_STRIDE, {2 << 16}), draw(3)}));
   f.stream(2, &f.buffers[0], 16, 0x1000); /* behind its end */
   CHECK(same(f.draws(), {draw(3)}));
   /* Any 32 bits are a step rate, so that there is none for "not known". */
   ElementLayout steps[3] = {f.layout, f.layout, f.layout};
   for (unsigned i = 0; i < 3; ++i) {
      steps[i].elements[0].InputSlotClass = D3D10_DDI_INPUT_PER_INSTANCE_DATA;
      steps[i].elements[0].InstanceDataStepRate = i ? 7 : ~0u;
   }
   CHECK(f.ends().empty());
   f.blit(); /* The first rate of all is this one. */
   f.adapter.vk.caps.instanceDivisor = true;
   const uint32_t frequency = NVB197_SET_VERTEX_STREAM_A_FREQUENCY(2), instanced = NVB197_SET_VERTEX_STREAM_INSTANCE_A(2);
   f.table.pfnIaSetInputLayout(f.h, {&steps[0]});
   Steps first = f.draws();
   CHECK(begins(first, draw(3)) && contains(first, write(frequency, ~0u)) && contains(first, write(instanced, 1)));
   f.table.pfnIaSetInputLayout(f.h, {&steps[1]});
   CHECK(same(f.draws(), {write(frequency, 7), draw(3)}));
   f.table.pfnIaSetInputLayout(f.h, {&steps[2]});
   CHECK(same(f.draws(), {draw(3)}));
   /* An attribute which is not in the next layout reads zeros there. */
   steps[2].count = 2;
   steps[2].elements[1] = element;
   steps[2].elements[1].InputRegister = 3;
   f.vs.inputRegisters = 9;
   f.table.pfnVsSetShader(f.h, {}); f.table.pfnVsSetShader(f.h, {&f.vs});
   f.table.pfnIaSetInputLayout(f.h, {&steps[1]}); f.draws();
   f.table.pfnIaSetInputLayout(f.h, {&steps[2]}); f.draws();
   CHECK(nvk.reg(NVB197_SET_VERTEX_ATTRIBUTE_A(3)) == (uint32_t(VK_FORMAT_R32G32B32_SFLOAT) << 21 | 2));
   f.table.pfnIaSetInputLayout(f.h, {&steps[1]});
   CHECK(contains(f.draws(), write(NVB197_SET_VERTEX_ATTRIBUTE_A(3), inactive_attribute)));

   /* Neighbours share a packet, and those behind a gap do not. */
   ElementLayout several{};
   several.count = 5;
   f.vs.inputRegisters = 0;
   for (unsigned i = 0; i < 5; ++i) {
      several.elements[i] = element;
      several.elements[i].InputRegister = i < 2 ? 1 + i : 2 + i; /* 1, 2, 4, 5, 6 */
      several.elements[i].AlignedByteOffset = 4 * i;
      f.vs.inputRegisters |= 1 << several.elements[i].InputRegister;
   }
   f.table.pfnVsSetShader(f.h, {}); f.table.pfnVsSetShader(f.h, {&f.vs});
   f.table.pfnIaSetInputLayout(f.h, {&several});
   f.draws();
   for (const auto &e : several.elements)
      if (e.InputRegister)
         CHECK(nvk.reg(NVB197_SET_VERTEX_ATTRIBUTE_A(e.InputRegister)) == (uint32_t(VK_FORMAT_R32G32B32_SFLOAT) << 21 | e.AlignedByteOffset << 7 | 2));
   for (uint32_t i : {0, 3}) CHECK(nvk.reg(NVB197_SET_VERTEX_ATTRIBUTE_A(i)) == inactive_attribute);

   /* The same place may be the start of another buffer, and hold indices of
    * another size. */
   f.stream(2, &f.buffers[0], 16, 0);
   f.draws();
   Resource shorter = f.buffers[0];
   shorter.size = 0x100;
   f.stream(2, &shorter, 16, 0);
   CHECK(same(f.draws(), {call(NVK_MME_BIND_VB, {2, high, low - 0x20, 0x100}), draw(3)}));
   f.table.pfnIaSetIndexBuffer(f.h, {&f.buffers[1]}, DXGI_FORMAT_R16_UINT, 0);
   f.table.pfnDrawIndexed(f.h, 3, 0, 0);
   nvk.run();
   f.table.pfnIaSetIndexBuffer(f.h, {&f.buffers[1]}, DXGI_FORMAT_R32_UINT, 0);
   f.table.pfnDrawIndexed(f.h, 3, 0, 0);
   CHECK(nvk.run().size() == 2 && nvk.calls[NVK_MME_BIND_IB][3] == VK_INDEX_TYPE_UINT32);

   /* An index buffer which is not there either. */
   f.table.pfnIaSetIndexBuffer(f.h, {&f.buffers[1]}, DXGI_FORMAT_R32_UINT, 1 << 20);
   f.table.pfnDrawIndexed(f.h, 3, 0, 0);
   const Steps indices = nvk.run();
   CHECK(indices.size() == 4 && indices[0] == write(scratch(NVK_MME_SCRATCH_ZERO_ADDR_HI), uint32_t(ZERO_PAGE >> 32)));
   CHECK(nvk.calls[NVK_MME_BIND_IB][2] == 0 && nvk.calls[NVK_MME_BIND_IB][3] == VK_INDEX_TYPE_UINT32);
}

/* A clear in the open pass, at its beginning, or in a pass of its own. */
void clears()
{
   Fixture f;
   auto &nvk = f.nvk;
   const FLOAT red[4] = {1, 0, 0, 1};
   const uint32_t one = float_bits(1.0f);
   const std::string always = write(NVB197_SET_RENDER_ENABLE_OVERRIDE, NVB197_SET_RENDER_ENABLE_OVERRIDE_MODE_ALWAYS_RENDER),
                     again = write(NVB197_SET_RENDER_ENABLE_OVERRIDE, NVB197_SET_RENDER_ENABLE_OVERRIDE_MODE_USE_RENDER_ENABLE);
   const std::string rectangle[2] = {write(NVB197_SET_CLEAR_RECT_HORIZONTAL, 32 << 16), write(NVB197_SET_CLEAR_RECT_VERTICAL, 16 << 16)};
   const std::string control = write(NVB197_SET_CLEAR_SURFACE_CONTROL, uint32_t(NVDEF(NVB197, SET_CLEAR_SURFACE_CONTROL, USE_CLEAR_RECT, TRUE)));
   const Steps color{control, rectangle[0], rectangle[1], write(NVB197_SET_COLOR_CLEAR_VALUE(0), one), write(NVB197_SET_COLOR_CLEAR_VALUE(1), 0),
                     write(NVB197_SET_COLOR_CLEAR_VALUE(2), 0), write(NVB197_SET_COLOR_CLEAR_VALUE(3), one), call(NVK_MME_CLEAR, {clear_color(0), 1})};
   auto clear_target = [&] { f.table.pfnClearRenderTargetView(f.h, {&f.views[0]}, const_cast<FLOAT *>(red)); };
   auto clear_depth_stencil = [&](UINT flags) { f.table.pfnClearDepthStencilView(f.h, {&f.views[2]}, flags, 0.5f, 0x1ff & 0xff); };
   /* Before the first draw it waits for the pass. */
   clear_target();
   CHECK(!f.dev.recording() && f.dev.pendingClears.size() == 1);
   f.target(&f.views[0], &f.views[2]);
   const Steps first = f.draws();
   CHECK(begins(first, draw(3)) && f.dev.pendingClears.empty());
   const auto start = std::find(first.begin(), first.end(), always);
   Steps inside = color;
   inside.push_back(again);
   CHECK(start != first.end() && Steps(start + 1, start + 1 + inside.size()) == inside);
   clear_target();
   CHECK(same(nvk.run(), color) && f.native() && same(f.draws(), {draw(3)}));
   clear_depth_stencil(D3D10_DDI_CLEAR_DEPTH | D3D10_DDI_CLEAR_STENCIL);
   CHECK(same(nvk.run(), {control, write(NVB197_SET_Z_CLEAR_VALUE, float_bits(0.5f)), write(NVB197_SET_STENCIL_CLEAR_VALUE, 0xff), rectangle[0],
                          rectangle[1], call(NVK_MME_CLEAR, {clear_depth | clear_stencil, 1})}));
   clear_depth_stencil(D3D10_DDI_CLEAR_STENCIL);
   CHECK(same(nvk.run(), {control, write(NVB197_SET_STENCIL_CLEAR_VALUE, 0xff), rectangle[0], rectangle[1], call(NVK_MME_CLEAR, {clear_stencil, 1})}));
   CHECK(same(f.draws(), {draw(3)}));
   /* Depth goes along with the first color. */
   CHECK(f.ends().empty());
   clear_target();
   clear_depth_stencil(D3D10_DDI_CLEAR_DEPTH);
   Steps both = f.draws();
   CHECK(contains(both, call(NVK_MME_CLEAR, {clear_color(0) | clear_depth, 1})) && both.back() == draw(3) && f.native());
   /* With the first one only, and in every layer. */
   CHECK(f.ends().empty());
   const D3D10DDI_HRENDERTARGETVIEW two[2] = {{&f.views[0]}, {&f.views[1]}};
   for (View &v : f.views) v.layers = 6;
   f.table.pfnSetRenderTargets(f.h, two, 2, 6, {&f.views[2]});
   for (unsigned i = 0; i < 2; ++i) f.table.pfnClearRenderTargetView(f.h, {&f.views[i]}, const_cast<FLOAT *>(red));
   clear_depth_stencil(D3D10_DDI_CLEAR_DEPTH);
   both = f.draws();
   CHECK(contains(both, call(NVK_MME_CLEAR, {clear_color(0) | clear_depth, 6})) && contains(both, call(NVK_MME_CLEAR, {clear_color(1), 6})));
   for (View &v : f.views) v.layers = 1;
   CHECK(f.ends().empty());
   /* There is nothing to clear in a target which is not there. */
   VkRenderingAttachmentInfo colors[2] = {};
   colors[0].imageView = handle<VkImageView>(&f.targets[0]);
   colors[0].loadOp = colors[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   VkRenderingInfo pass = {};
   pass.renderArea.extent = {32, 16};
   pass.layerCount = 1;
   pass.colorAttachmentCount = 2;
   pass.pColorAttachments = colors;
   CHECK(native_begin(&f.dev, pass, VK_FORMAT_UNDEFINED));
   native_end(&f.dev);
   both = nvk.run();
   CHECK(contains(both, call(NVK_MME_CLEAR, {clear_color(0), 1})) && !contains(both, call(NVK_MME_CLEAR, {clear_color(1), 1})));
   f.target(&f.views[0], &f.views[2]);
   f.draws();
   /* Something else is not cleared in this pass, and may never be a target
    * again. Then that takes a pass without a draw. */
   CHECK(f.ends().empty());
   f.table.pfnClearRenderTargetView(f.h, {&f.views[1]}, const_cast<FLOAT *>(red));
   CHECK(nvk.run().empty() && f.dev.pendingClears.size() == 1);
   flush_pending_clears(&f.dev, nullptr);
   const Steps alone = nvk.run();
   CHECK(!f.dev.native.next && !f.dev.rendering && !nvk.rendering && contains(alone, always) && contains(alone, call(NVK_MME_CLEAR, {clear_color(0), 1})));
   CHECK(contains(alone, write(NVB197_SET_ZT_SELECT, 0)) && !contains(alone, "CmdBeginRendering"));
   CHECK(contains(f.draws(), write(NVB197_SET_ZT_SELECT, 1)) && f.native());
   /* In a pass of NVK's it is NVK's. */
   CHECK(f.ends().empty());
   f.programs[3].fits = false;
   f.pixel_shader(&f.ps[2]);
   CHECK(f.draws().back() == "CmdDraw" && f.ordinary());
   clear_target();
   CHECK(same(nvk.run(), {"CmdClearAttachments"}) && nvk.clear.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT && nvk.clear.clearValue.color.float32[0] == 1);
   CHECK(same(f.draws(), {"CmdDraw"}));
}

/* Parts of a target are cleared in the open pass if it has that target and is
 * large enough, and otherwise in a pass of their own. If nothing of the target
 * is left, the next pass can begin with that. */
void rectangles()
{
   const FLOAT red[4] = {1, 0, 0, 1};
   const uint32_t one = float_bits(1.0f);
   const std::string control = write(NVB197_SET_CLEAR_SURFACE_CONTROL, uint32_t(NVDEF(NVB197, SET_CLEAR_SURFACE_CONTROL, USE_CLEAR_RECT, TRUE)));
   const std::string always = write(NVB197_SET_RENDER_ENABLE_OVERRIDE, NVB197_SET_RENDER_ENABLE_OVERRIDE_MODE_ALWAYS_RENDER);
   const Steps color{write(NVB197_SET_COLOR_CLEAR_VALUE(0), one), write(NVB197_SET_COLOR_CLEAR_VALUE(1), 0),
                     write(NVB197_SET_COLOR_CLEAR_VALUE(2), 0), write(NVB197_SET_COLOR_CLEAR_VALUE(3), one)};
   const std::string half = write(NVB197_SET_Z_CLEAR_VALUE, float_bits(0.5f)), stencil = write(NVB197_SET_STENCIL_CLEAR_VALUE, 0x7f);
   /* These surfaces in these rectangles, up to 32 at a time. */
   const auto cleared = [&](uint32_t surfaces, const std::vector<RECT> &rects, uint32_t layers = 1) {
      Steps steps;
      for (size_t i = 0; i < rects.size(); ++i) {
         const RECT &r = rects[i];
         if (i % 32 == 0) {
            steps.push_back(control);
            if (surfaces & clear_depth) steps.push_back(half);
            if (surfaces & clear_stencil) steps.push_back(stencil);
         }
         steps.push_back(write(NVB197_SET_CLEAR_RECT_HORIZONTAL, uint32_t(r.left | r.right << 16)));
         steps.push_back(write(NVB197_SET_CLEAR_RECT_VERTICAL, uint32_t(r.top | r.bottom << 16)));
         if (i % 32 == 0 && !(surfaces & (clear_depth | clear_stencil))) steps = steps + color;
         steps.push_back(call(NVK_MME_CLEAR, {surfaces, layers}));
      }
      return steps;
   };
   const auto ends_with = [](const Steps &all, const Steps &last) {
      return all.size() >= last.size() && same(Steps(all.end() - last.size(), all.end()), last);
   };

   Fixture f;
   auto &nvk = f.nvk;
   Device &dev = f.dev;
   for (unsigned i = 0; i < 2; ++i) f.views[i].format = DXGI_FORMAT_R8G8B8A8_UNORM;
   f.views[2].info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   const auto clear = [&](unsigned i, const std::vector<RECT> &rects) {
      ClearView11(f.h, D3D10DDI_HT_RENDERTARGETVIEW, &f.views[i], red, rects.data(), UINT(rects.size()));
      return nvk.run();
   };
   const auto clear_z = [&](UINT flags, const std::vector<RECT> &rects) {
      clear_depth_stencil_rects(&dev, &f.views[2], flags, 0.5f, 0x7f, rects.data(), UINT(rects.size()));
      return nvk.run();
   };
   const auto bind = [&] {
      const D3D10DDI_HRENDERTARGETVIEW both[2] = {{&f.views[0]}, {&f.views[1]}};
      f.table.pfnSetRenderTargets(f.h, both, 2, 6, {&f.views[2]});
   };
   const auto nothing_open = [&] { return !dev.rendering && !dev.native.next && !nvk.rendering; };
   /* A pass from here which does nothing but this, and does not wait for a predicate. */
   const auto alone = [&](const Steps &steps, const Steps &what) {
      for (const std::string &step : steps)
         if (is_command(step) && step != barrier()) return unexpected(steps, step.c_str());
      return nothing_open() && !contains(steps, always) && steps.size() > what.size() && ends_with(steps, what);
   };
   constexpr uint32_t D = D3D10_DDI_CLEAR_DEPTH, S = D3D10_DDI_CLEAR_STENCIL;
   const RECT all = {0, 0, 32, 16};

   /* In the open pass: whatever is outside of the target is left out. */
   bind();
   CHECK(begins(f.draws(), draw(3)) && f.native());
   CHECK(same(clear(1, {{-5, 2, 8, 9}, {40, 0, 50, 5}, {30, 10, 99, 99}}), cleared(clear_color(1), {{0, 2, 8, 9}, {30, 10, 32, 16}})));
   CHECK(clear(1, {{40, 0, 50, 5}, {4, 4, 4, 9}}).empty());
   CHECK(same(clear_z(D | S, {{1, 2, 3, 4}}), cleared(clear_depth | clear_stencil, {{1, 2, 3, 4}})));
   CHECK(same(clear_z(S, {{1, 2, 3, 4}, {5, 6, 7, 8}}), cleared(clear_stencil, {{1, 2, 3, 4}, {5, 6, 7, 8}})));
   CHECK(f.native() && same(f.draws(), {draw(3)}));
   /* Everything, whatever else there is, and however large the rectangle. */
   CHECK(same(clear(0, {{1, 1, 2, 2}, {-1, -1, 99, 99}, {3, 3, 4, 4}}), cleared(clear_color(0), {all})));
   CHECK(same(clear_z(D, {all}), cleared(clear_depth, {all})) && f.native());
   /* As many as there are. */
   for (const int count : {31, 32, 33, 64, 65}) {
      std::vector<RECT> many;
      for (int i = 0; i < count; ++i) many.push_back({i % 31, i % 7, i % 31 + 1, i % 7 + 3});
      CHECK(same(clear(0, many), cleared(clear_color(0), many)));
      many.insert(many.begin() + count / 2, {50, 50, 60, 60}); /* These take no place. */
      many.push_back({-9, -9, -2, -2});
      std::vector<RECT> there = many;
      there.erase(there.begin() + count / 2);
      there.pop_back();
      CHECK(same(clear(0, many), cleared(clear_color(0), there)));
   }
   CHECK(dev.stats.renderPasses == 1 && dev.stats.nativePasses == 1);

   /* In every layer. */
   f.ends();
   for (View &v : f.views) v.layers = 6;
   CHECK(f.draws().back() == draw(3));
   CHECK(same(clear(1, {{1, 2, 3, 4}}), cleared(clear_color(1), {{1, 2, 3, 4}}, 6)));
   CHECK(same(clear(1, {{1, 2, 3, 4}, {5, 6, 7, 8}}), cleared(clear_color(1), {{1, 2, 3, 4}, {5, 6, 7, 8}}, 6)));
   f.table.pfnClearRenderTargetView(f.h, {&f.views[1]}, const_cast<FLOAT *>(red));
   CHECK(same(nvk.run(), cleared(clear_color(1), {all}, 6)) && f.native());
   for (View &v : f.views) v.layers = 1;

   /* Another image than those of the pass. That also is the first target of its pass. */
   f.target(&f.views[0]);
   f.draws();
   CHECK(alone(clear(1, {{1, 2, 3, 4}, {5, 6, 7, 8}}), cleared(clear_color(0), {{1, 2, 3, 4}, {5, 6, 7, 8}})));
   CHECK(nvk.reg(NVB197_SET_COLOR_TARGET_A(0) + 4) == f.targets[1].words[1] && nvk.reg(NVB197_SET_ZT_SELECT) == 0);
   CHECK(alone(clear_z(D, {{1, 2, 3, 4}}), cleared(clear_depth, {{1, 2, 3, 4}})));
   CHECK(nvk.reg(NVB197_SET_ZT_SELECT) == 1 && nvk.reg(NVB197_SET_COLOR_TARGET_FORMAT(0)) == NVB197_SET_COLOR_TARGET_FORMAT_V_DISABLED);
   CHECK(f.images[1].storage.lastUse == dev.recordingSeq() && f.images[2].storage.lastUse == dev.recordingSeq());
   CHECK(f.draws().back() == draw(3) && f.native() && nvk.reg(NVB197_SET_COLOR_TARGET_A(0) + 4) == f.targets[0].words[1]);
   /* If nothing of it is left, that waits until somebody wants it, like any other clear. */
   CHECK(clear(1, {all}).empty() && nothing_open() && dev.pendingClears.size() == 1);
   CHECK(clear_z(D | S, {all}).empty() && dev.pendingClears.size() == 2);
   bind();
   const Steps both = f.draws();
   CHECK(contains(both, always) && contains(both, call(NVK_MME_CLEAR, {clear_color(1) | clear_depth | clear_stencil, 1})));
   CHECK(both.back() == draw(3) && dev.pendingClears.empty() && f.native());

   /* A part of what waits for its clear comes behind that. */
   f.target(&f.views[0]);
   f.draws();
   CHECK(clear(1, {all}).empty() && dev.pendingClears.size() == 1);
   const Steps behind = clear(1, {{1, 2, 3, 4}});
   CHECK(nothing_open() && dev.pendingClears.empty() && contains(behind, always) && contains(behind, call(NVK_MME_CLEAR, {clear_color(0), 1})) == false);
   CHECK(std::count(behind.begin(), behind.end(), call(NVK_MME_CLEAR, {clear_color(0), 1})) == 2);
   CHECK(ends_with(behind, cleared(clear_color(0), {{1, 2, 3, 4}})));

   /* The depth buffer of Direct3D 9 may be larger than the target. What is
    * beyond the pass cannot be cleared there, and neither may it be lost. */
   f.views[2].width = 64; f.views[2].height = 32;
   f.target(&f.views[0], &f.views[2]);
   CHECK(f.draws().back() == draw(3) && f.native());
   CHECK(same(clear_z(D, {{1, 2, 32, 16}, {70, 0, 80, 9}}), cleared(clear_depth, {{1, 2, 32, 16}})) && f.native());
   for (const RECT &beyond : {RECT{1, 2, 33, 16}, RECT{1, 2, 32, 17}, RECT{0, 0, 32, 32}, RECT{0, 0, 64, 16}}) {
      CHECK(f.draws().back() == draw(3) && f.native());
      CHECK(alone(clear_z(D, {{1, 1, 2, 2}, beyond}), cleared(clear_depth, {{1, 1, 2, 2}, beyond})));
      CHECK(nvk.reg(NVB197_SET_SURFACE_CLIP_HORIZONTAL) == 64u << 16 && nvk.reg(NVB197_SET_SURFACE_CLIP_VERTICAL) == 32u << 16);
   }
   for (const RECT &size : {RECT{0, 0, 64, 32}, RECT{0, 0, 64, 16}, RECT{0, 0, 32, 32}}) {
      f.views[2].width = size.right; f.views[2].height = size.bottom;
      const Steps whole[3] = {cleared(clear_depth, {size}), cleared(clear_color(0), {all}), {draw(3)}};
      for (const bool open : {false, true}) {
         if (open) CHECK(f.draws().back() == draw(3) && f.native());
         CHECK(clear_z(D, {size}).empty() && nothing_open() && dev.pendingClears.size() == 1);
         CHECK(clear(0, {all}).empty() && dev.pendingClears.size() == 2);
         const Steps steps = f.draws();
         /* All of the depth buffer, then the pass of the draw with the clear of its target. */
         size_t found[3];
         for (unsigned i = 0; i < 3; ++i)
            found[i] = std::search(steps.begin(), steps.end(), whole[i].begin(), whole[i].end()) - steps.begin();
         CHECK(found[0] < found[1] && found[1] < found[2] && found[2] == steps.size() - 1 && dev.pendingClears.empty());
         const Steps between(steps.begin() + found[0], steps.begin() + found[1]);
         CHECK(contains(between, write(NVB197_SET_SURFACE_CLIP_HORIZONTAL, 32u << 16)) && contains(between, write(NVB197_SET_SURFACE_CLIP_VERTICAL, 16u << 16)));
         CHECK(f.native());
      }
   }
   f.views[2].width = 32; f.views[2].height = 16;

   /* What a shader has read in the pass must not be changed in it. */
   f.target(&f.views[0], &f.views[2]);
   f.draws();
   dev.depthSampled = true;
   CHECK(alone(clear_z(D, {{1, 2, 3, 4}}), cleared(clear_depth, {{1, 2, 3, 4}})));
   f.draws();
   dev.depthSampled = true;
   CHECK(same(clear(0, {{1, 2, 3, 4}}), cleared(clear_color(0), {{1, 2, 3, 4}})) && f.native());
   CHECK(clear_z(D, {all}).empty() && nothing_open() && dev.pendingClears.size() == 1);
   CHECK(contains(f.draws(), call(NVK_MME_CLEAR, {clear_depth, 1})));

   /* A submission names so many primaries. Before there is one more, those go. */
   static unsigned submitted;
   submitted = 0;
   dev.vk.QueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) VKAPI_CALL { ++submitted; return VK_SUCCESS; };
   for (const bool known : {true, false}) {
      f.target(&f.views[0]);
      f.draws();
      dev.writtenCount = WSI_WIN32_MAX_WRITTEN_PRIMARIES;
      for (uint32_t i = 0; i < dev.writtenCount; ++i) dev.writtenAllocations[i] = 0x100 + i;
      f.images[1].storage.writtenAllocation = known ? 0x103 : 0x200;
      CHECK(ends_with(clear(1, {{1, 2, 3, 4}}), cleared(clear_color(0), {{1, 2, 3, 4}})) && nothing_open() && SUCCEEDED(dev.lost));
      CHECK(submitted == !known && dev.writtenCount == (known ? WSI_WIN32_MAX_WRITTEN_PRIMARIES : 1));
      CHECK(dev.writtenAllocations[0] == (known ? 0x100u : 0x200u));
   }
   f.images[1].storage.writtenAllocation = 0;

   /* NVK clears parts in its own passes, and if it is asked to, or the image
    * is none for a pass from here. */
   const Steps ordinary{"CmdBeginRendering", "CmdClearAttachments", "CmdEndRendering"};
   for (const bool asked : {false, true}) {
      f.target(&f.views[0]);
      f.draws();
      if (asked) dev.native.blits = false;
      else f.targets[1].fits = false;
      const Steps by_nvk = clear(1, {{1, 2, 3, 4}});
      CHECK(nothing_open() && ends_with(by_nvk, ordinary) && nvk.clear.colorAttachment == 0 && nvk.clear.clearValue.color.float32[0] == 1);
      CHECK(nvk.info.renderArea.extent.width == 32 && nvk.color[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
      dev.native.blits = f.targets[1].fits = true;
   }
   f.target(&f.views[0]);
   CHECK(f.draws().back() == draw(3) && f.native());
   dev.native.blits = false; /* not even in the open pass then */
   CHECK(ends_with(clear(0, {{1, 2, 3, 4}}), ordinary) && nothing_open());
   CHECK(f.draws().back() == draw(3) && f.native());
   dev.native.blits = true;
   f.programs[3].fits = false;
   f.pixel_shader(&f.ps[2]);
   bind();
   CHECK(f.draws().back() == "CmdDraw" && f.ordinary());
   CHECK(same(clear(1, {{1, 2, 3, 4}}), {"CmdClearAttachments"}) && nvk.clear.colorAttachment == 1);
   CHECK(same(clear_z(S, {{1, 2, 3, 4}}), {"CmdClearAttachments"}) && nvk.clear.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT &&
         nvk.clear.clearValue.depthStencil.stencil == 0x7f);
   CHECK(same(f.draws(), {"CmdDraw"}));
}

/* ---- Blits ---- */

/* An image with levels and layers which can be read and drawn into. */
struct Image : Resource {
   Image(Fixture &f, unsigned n, UINT w, UINT h, UINT levels = 1, UINT layers = 1, DXGI_FORMAT f_ = DXGI_FORMAT_R8G8B8A8_UNORM)
   {
      dev = &f.dev; kind = ResKind::Image; format = f_; vkFormat = format_info(f_)->vk; aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      width = w; height = h; mips = levels; arraySize = layers;
      bind = D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE;
      storage.image = handle<VkImage>(0x80 + n); storage.layoutReady = true;
   }
   ~Image() { storage_destroy(dev, storage, false); }
   UINT at(UINT level, UINT layer = 0) const { return layer * mips + level; }
   RECT all(UINT level = 0) const { return {0, 0, LONG(mipWidth(level)), LONG(mipHeight(level))}; }
};

/* What the GPU has: every register, the last arguments of each macro, handles
 * of the shaders and constant buffers. */
struct Hardware {
   std::map<uint32_t, uint32_t> registers;
   std::map<uint32_t, std::vector<uint32_t>> calls;
   std::vector<uint32_t> table;
   std::array<ConstantBuffer, GROUP_COUNT * 18> buffers;
   explicit Hardware(const Driver &nvk) : registers(nvk.registers), calls(nvk.calls), table(nvk.table)
   {
      std::copy_n(&nvk.buffers[0][0], buffers.size(), buffers.begin());
   }
};
/* The same but for what `skip` leaves out, which can name all kinds by the step which changes them. */
bool same_hardware(const Hardware &got, const Hardware &want, const std::function<bool(const std::string &)> &skip)
{
   bool ok = true;
   const auto differs = [&](const std::string &what) {
      if (skip(what)) return;
      std::fprintf(stderr, "another value: %s\n", what.c_str());
      ok = false;
   };
   for (const auto &r : got.registers)
      if (const auto w = want.registers.find(r.first); w == want.registers.end() || w->second != r.second)
         differs(write(r.first, r.second));
   for (const auto &c : got.calls)
      if (const auto w = want.calls.find(c.first); w == want.calls.end() || w->second != c.second)
         differs(call(c.first, c.second));
   for (uint32_t i = 0; i < got.table.size(); ++i)
      if (got.table[i] != want.table[i])
         differs(root(4 * i, {got.table[i]}));
   for (uint32_t i = 0; i < got.buffers.size(); ++i)
      if (!(got.buffers[i] == want.buffers[i]))
         differs(words("buffer", i / 18, {i % 18, uint32_t(got.buffers[i].address >> 32), uint32_t(got.buffers[i].address), got.buffers[i].size}));
   return ok;
}

constexpr uint32_t PICTURE = HANDLES + 4 * (STAGE_PS * 48 + 15); /* sampler and texture in slot 0 */

/* A blit is a draw for each layer, with a level of the source for the first
 * vertex and a layer for the first instance. Nothing is written twice. */
void blits()
{
   Fixture f;
   Device &dev = f.dev;
   Driver &nvk = f.nvk;
   auto &hw = nvk.registers;
   const FrameStats &stats = dev.stats;
   dev.currentChunk = &f.uploads;
   Image from(f, 0, 64, 32, 3, 4), to(f, 1, 32, 16, 2, 3), next(f, 2, 16, 8);
   const auto nothing_open = [&] { return !dev.rendering && !dev.native.next && !nvk.rendering; };
   const auto blit = [&](Image &target, UINT dst, const RECT &a, Image &source, UINT src, const RECT &b) {
      CHECK(native_color_blit(&dev, &target, dst, a, &source, src, b) == S_OK && nothing_open());
      return nvk.run();
   };
   /* All words of a color target but the layers, which are behind them in the text. */
   const auto has_target = [&](const Image &image, VkFormat format, uint32_t level, uint32_t layer, uint32_t layers) {
      for (uint32_t w = 0; w < TARGET_WORDS - 1; ++w)
         CHECK(hw[NVB197_SET_COLOR_TARGET_A(0) + 4 * w] ==
               (w == COLOR_LAYERS ? layers : Driver::target_word(image.storage.image, format, level, layer, w)));
      CHECK(hw[NVB197_SET_COLOR_COMPRESSION(0)] == Driver::target_word(image.storage.image, format, level, layer, COLOR_COMPRESSION));
      for (uint32_t i = 1; i < 8; ++i)
         CHECK(hw[NVB197_SET_COLOR_TARGET_FORMAT(i)] == NVB197_SET_COLOR_TARGET_FORMAT_V_DISABLED);
      return !hw[NVB197_SET_ZT_SELECT] && hw[NVB197_SET_SURFACE_CLIP_HORIZONTAL] == image.mipWidth(level) << 16 &&
             hw[NVB197_SET_SURFACE_CLIP_VERTICAL] == image.mipHeight(level) << 16;
   };
   const auto picture = [&](Stage stage) -> const Driver::Picture & {
      const uint32_t program = hw[NVB197_SET_PIPELINE_PROGRAM(native_group[stage] + 1)];
      CHECK(hw[NVB197_SET_PIPELINE_SHADER(native_group[stage] + 1)] & 1);
      for (const auto &p : nvk.pictures)
         if (p.second.program->native.program == program) return p.second;
      std::exit(1);
   };
   const auto region = [&] { /* which the vertex shader has */
      const ConstantBuffer &b = nvk.buffers[GROUP_VS][native_slot(0)];
      const Chunk &chunk = b.address - f.uploads.address < f.uploads.size ? f.uploads : f.reports;
      CHECK(b.size == 0x100 && b.address >= chunk.address && b.address + b.size <= chunk.address + chunk.size);
      std::array<float, 4> values;
      memcpy(values.data(), chunk.cpu + (b.address - chunk.address), sizeof(values));
      return values;
   };
   const auto texture = [&](const Image &image) -> VkImageViewCreateInfo { /* which the pixel shader has */
      for (const auto &v : nvk.views)
         if (uint32_t(uintptr_t(v.first)) == nvk.table[PICTURE / 4 + 1] && v.second.image == image.storage.image) return v.second;
      std::exit(1);
   };

   /* The first one of a recording, in a part of a level and a layer, from all of another. */
   Steps steps = blit(to, to.at(1, 1), {2, 1, 10, 7}, from, from.at(1, 2), from.all(1));
   CHECK(begins(steps, draw(3, 1, 4 * 1, 2 << 11)) && has_target(to, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1));
   CHECK(hw[NVB197_SET_SCISSOR_ENABLE(0)] == 1 && hw[NVB197_SET_SCISSOR_HORIZONTAL(0)] == (2 | 10 << 16) &&
         hw[NVB197_SET_SCISSOR_VERTICAL(0)] == (1 | 7 << 16) && !hw[NVB197_SET_SCISSOR_ENABLE(1)]);
   CHECK(hw[NVB197_SET_VIEWPORT_SCALE_X(0)] == float_bits(4) && hw[NVB197_SET_VIEWPORT_OFFSET_X(0)] == float_bits(6) &&
         hw[NVB197_SET_VIEWPORT_OFFSET_Y(0)] == float_bits(4) && hw[NVB197_SET_VIEWPORT_OFFSET_Z(0)] == 0);
   CHECK(!hw[NVB197_SET_DEPTH_TEST] && !hw[NVB197_SET_DEPTH_WRITE] && !hw[NVB197_SET_STENCIL_TEST] && !hw[NVB197_SET_BLEND(0)] &&
         !hw[NVB197_OGL_SET_CULL] && !hw[NVB197_SET_LOGIC_OP] && !hw[NVB197_SET_ANTI_ALIAS_ALPHA_CONTROL]);
   CHECK((nvk.calls[NVK_MME_SET_WRITE_MASK] == std::vector<uint32_t>{1, 0xf}) && (nvk.calls[NVK_MME_SET_VB_ENABLES] == std::vector<uint32_t>{0}));
   CHECK(picture(STAGE_VS).rotation == 0 && (region() == std::array<float, 4>{0, 0, 1, 1}) && dev.blitPrograms.whole.cpu() >= f.reports.cpu);
   CHECK((picture(STAGE_PS).bindings == std::vector<uint32_t>{STAGE_PS * 48 + 15, STAGE_PS * 48 + 16}) ||
         (picture(STAGE_PS).bindings == std::vector<uint32_t>{STAGE_PS * 48 + 16, STAGE_PS * 48 + 15}));
   for (const Stage stage : {STAGE_HS, STAGE_DS, STAGE_GS})
      CHECK(!(hw[NVB197_SET_PIPELINE_SHADER(native_group[stage] + 1)] & 1));
   /* It reads the image with all of its levels and layers, and is larger than what it draws. */
   const VkImageViewCreateInfo view = texture(from);
   CHECK(view.viewType == VK_IMAGE_VIEW_TYPE_2D_ARRAY && view.format == VK_FORMAT_R8G8B8A8_UNORM && view.subresourceRange.levelCount == 3 &&
         view.subresourceRange.layerCount == 4 && !view.subresourceRange.baseMipLevel && !view.subresourceRange.baseArrayLayer);
   const uint32_t scaled = nvk.table[PICTURE / 4];
   CHECK(nvk.samplers.at(dev.blitPrograms.linear) == VK_FILTER_LINEAR && scaled == (1u << 20 | uint32_t(uintptr_t(dev.blitPrograms.linear)) << 21));
   CHECK(stats.nativeBlits == 1 && !stats.otherBlits && stats.nativePasses == 1 && stats.renderPasses == 1 && stats.draws == 1 && stats.nativeDraws == 1);
   CHECK(from.storage.lastUse == dev.recordingSeq() && to.storage.lastUse == dev.recordingSeq() && to.storage.writeSerial == dev.writeSerial);

   /* The same again is a barrier and the draw. */
   const uint32_t made = nvk.made;
   CHECK(same(blit(to, to.at(1, 1), {2, 1, 10, 7}, from, from.at(1, 2), from.all(1)), {barrier(), draw(3, 1, 4, 2 << 11)}));
   /* Another place to read from is in the draw as well. */
   CHECK(same(blit(to, to.at(1, 1), {2, 1, 10, 7}, from, from.at(0, 3), from.all(0)), {barrier(), draw(3, 1, 0, 3 << 11)}));
   CHECK(same(blit(to, to.at(1, 1), {2, 1, 10, 7}, from, from.at(2, 0), from.all(2)), {barrier(), draw(3, 1, 8, 0)}));
   CHECK(nvk.made == made && nvk.views.size() == 1);
   /* A part of it takes a constant buffer, which is free when the GPU is done. */
   const uint32_t live = f.uploads.live;
   steps = blit(to, to.at(1, 1), {2, 1, 10, 7}, from, from.at(1, 2), {8, 4, 24, 12});
   CHECK(steps.size() == 1 + 3 + 1 + 1 + 1 && steps.back() == draw(3, 1, 4, 2 << 11) && (region() == std::array<float, 4>{0.25f, 0.25f, 0.5f, 0.5f}));
   CHECK(f.uploads.live == live && nvk.made == made);
   /* Without scaling there is nothing to filter. */
   steps = blit(to, to.at(1, 1), {2, 1, 10, 7}, from, from.at(1, 2), {8, 4, 16, 10});
   CHECK(contains(steps, root(PICTURE, {1u << 20 | uint32_t(uintptr_t(dev.blitPointSampler)) << 21})) &&
         nvk.samplers.at(dev.blitPointSampler) == VK_FILTER_NEAREST && nvk.made == made + 1);
   /* Another target, also the source of the one before. That one is written first. */
   const uint64_t before = to.storage.writeSerial;
   steps = blit(next, 0, next.all(), to, to.at(1, 1), to.all(1));
   CHECK(steps[0] == barrier() && steps.back() == draw(3, 1, 4, 1 << 11) && has_target(next, VK_FORMAT_R8G8B8A8_UNORM, 0, 0, 1));
   CHECK(dev.barrierSerial >= before && texture(to).subresourceRange.layerCount == 3);
   /* What waits for its clear is cleared before somebody reads it. */
   View clear;
   clear.dev = &dev; clear.res = &to; clear.type = ViewType::RTV; clear.width = 32; clear.height = 16; clear.layers = 1;
   clear.info.viewType = VK_IMAGE_VIEW_TYPE_2D;
   clear.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
   clear.cache[0] = {to.storage.image, handle<VkImageView>(&f.targets[1]), false, 0};
   f.table.pfnClearRenderTargetView(f.h, {&clear}, const_cast<FLOAT *>(std::array<FLOAT, 4>{}.data()));
   CHECK(dev.pendingClears.size() == 1);
   steps = blit(next, 0, next.all(), to, 0, to.all());
   CHECK(dev.pendingClears.empty() && std::count(steps.begin(), steps.end(), barrier()) == 2 && contains(steps, call(NVK_MME_CLEAR, {clear_color(0), 1})));

   /* Formats without alpha keep what is there. Both images count. */
   Image opaque(f, 3, 16, 8, 1, 1, DXGI_FORMAT_B8G8R8X8_UNORM);
   blit(opaque, 0, opaque.all(), from, 0, from.all());
   CHECK((nvk.calls[NVK_MME_SET_WRITE_MASK] == std::vector<uint32_t>{1, 0x7}) && texture(from).components.a == VK_COMPONENT_SWIZZLE_IDENTITY);
   blit(next, 0, next.all(), opaque, 0, opaque.all());
   CHECK((nvk.calls[NVK_MME_SET_WRITE_MASK] == std::vector<uint32_t>{1, 0xf}) && texture(opaque).components.a == VK_COMPONENT_SWIZZLE_ONE);

   /* It closes a pass, and the next draw begins one. */
   f.draws();
   CHECK(f.native());
   blit(next, 0, next.all(), from, 0, from.all());
   CHECK(f.draws().back() == draw(3) && f.native());

   /* In another command buffer nothing is known, but all objects are there. */
   const uint32_t now = nvk.made;
   CHECK(SUCCEEDED(flush(&dev, false)));
   CHECK(begins(blit(next, 0, next.all(), from, 0, from.all()), draw(3)) && nvk.made == now);

   /* As many layers as an array has. */
   Image large(f, 4, 4, 4, 1, 2048), same_size(f, 5, 4, 4, 1, 2048);
   CHECK(blit(large, 0, large.all(), same_size, 2047, same_size.all()).back() == draw(3, 1, 0, 2047u << 11));
   blit_destroy(&dev);
   CHECK(nvk.pictures.empty() && nvk.samplers.size() == (dev.defaultSampler ? 1 : 0) && !dev.blitPrograms.whole && !dev.blitPrograms.pixel.handle);
}

/* Each level of a texture comes from the one before, in all layers at once. */
void levels()
{
   Fixture f;
   Device &dev = f.dev;
   Driver &nvk = f.nvk;
   auto &hw = nvk.registers;
   dev.currentChunk = &f.uploads;
   /* Without a kind of its own, and the view is on another curve. */
   Image texture(f, 0, 16, 9, 4, 8, DXGI_FORMAT_R8G8B8A8_TYPELESS);
   View view;
   view.dev = &dev; view.res = &texture;
   view.format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
   view.formatFlags = format_info(view.format)->flags;
   view.info.viewType = VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
   view.info.format = VK_FORMAT_R8G8B8A8_SRGB;
   view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 3, 2, 6};
   D3D10DDI_DEVICEFUNCS table = {};
   resource_fill_table(&table);
   table.pfnGenMips(f.h, {&view});
   const Steps steps = nvk.run();
   const std::string draws[2] = {draw(3, 6, 4 * 1, 2 << 11), draw(3, 6, 4 * 2, 2 << 11)};
   const auto first = std::find(steps.begin(), steps.end(), draws[0]);
   CHECK(begins(steps, draws[1]) && first != steps.end() && *(first + 1) == barrier());
   /* The second one has another target, smaller rectangles, and that is all. */
   const Steps second(first + 1, steps.end());
   Steps want{barrier(), write(NVB197_SET_SURFACE_CLIP_HORIZONTAL, 2 << 16), write(NVB197_SET_SURFACE_CLIP_VERTICAL, 1 << 16)};
   for (uint32_t w = 0; w < TARGET_WORDS; ++w)
      want.push_back(write(w == COLOR_COMPRESSION ? NVB197_SET_COLOR_COMPRESSION(0) : NVB197_SET_COLOR_TARGET_A(0) + 4 * w,
                           w == COLOR_LAYERS ? 6 : Driver::target_word(texture.storage.image, VK_FORMAT_R8G8B8A8_SRGB, 3, 2, w)));
   want = want + Steps{write(NVB197_SET_VIEWPORT_SCALE_X(0), float_bits(1)), write(NVB197_SET_VIEWPORT_SCALE_Y(0), float_bits(0.5f)),
                       write(NVB197_SET_VIEWPORT_SCALE_Z(0), float_bits(1)), write(NVB197_SET_VIEWPORT_OFFSET_X(0), float_bits(1)),
                       write(NVB197_SET_VIEWPORT_OFFSET_Y(0), float_bits(0.5f)), write(NVB197_SET_VIEWPORT_OFFSET_Z(0), 0),
                       write(NVB197_SET_VIEWPORT_CLIP_HORIZONTAL(0), 2 << 16), write(NVB197_SET_VIEWPORT_CLIP_VERTICAL(0), 1 << 16),
                       write(NVB197_SET_SCISSOR_ENABLE(0), 1), write(NVB197_SET_SCISSOR_HORIZONTAL(0), 2 << 16),
                       write(NVB197_SET_SCISSOR_VERTICAL(0), 1 << 16), draws[1]};
   CHECK(same(second, want));
   CHECK(!contains(second, root(PICTURE + 4, {nvk.table[PICTURE / 4 + 1]})) && nvk.views.size() == 1 && nvk.views.begin()->second.format == VK_FORMAT_R8G8B8A8_SRGB);
   CHECK(nvk.table[PICTURE / 4] == (1u << 20 | uint32_t(uintptr_t(dev.blitPrograms.linear)) << 21) && hw[NVB197_SET_VIEWPORT_SCALE_X(0)] == float_bits(1));
   CHECK(dev.stats.nativeBlits == 2 && !dev.stats.otherBlits && dev.stats.copyBytes == 4 * (4 * 2 + 2 * 1) && !dev.rendering);
   CHECK(texture.storage.writeSerial == dev.writeSerial && texture.storage.lastUse == dev.recordingSeq());
   /* One level is nothing to do. */
   view.info.subresourceRange.levelCount = 1;
   table.pfnGenMips(f.h, {&view});
   CHECK(nvk.run().empty());
   /* Something else than colors, or one with depth, is NVK's. */
   for (unsigned n = 0; n < 2; ++n) {
      view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 2, 0, 1};
      view.formatFlags = n ? 0 : FMT_UINT;
      view.info.viewType = n ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
      texture.imageType = n ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
      table.pfnGenMips(f.h, {&view});
      CHECK(contains(nvk.run(), "CmdBlitImage") && dev.stats.otherBlits == n + 1 && dev.stats.nativeBlits == 2);
   }
   texture.imageType = VK_IMAGE_TYPE_2D;
   blit_destroy(&dev);
}

/* The application does not learn that there is no memory for the view of a
 * level, and would go on with levels which nobody has made. So the device goes,
 * which it is told of once. */
void levels_without_memory()
{
   static HRESULT told;
   static unsigned times;
   for (const bool memory : {true, false}) {
      Fixture f([](Device &dev) { dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { told = hr; ++times; }; });
      Device &dev = f.dev;
      dev.currentChunk = &f.uploads;
      Image texture(f, 0, 16, 16, 3, 2);
      View view;
      view.dev = &dev; view.res = &texture;
      view.format = DXGI_FORMAT_R8G8B8A8_UNORM;
      view.formatFlags = format_info(view.format)->flags;
      view.info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
      view.info.format = VK_FORMAT_R8G8B8A8_UNORM;
      view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 3, 0, 2};
      D3D10DDI_DEVICEFUNCS table = {};
      resource_fill_table(&table);
      times = 0;
      f.nvk.no_view = !memory;
      for (unsigned i = memory; i < 2; ++i) table.pfnGenMips(f.h, {&view});
      if (memory) {
         CHECK(!times && dev.stats.nativeBlits == 2 && SUCCEEDED(dev.lost));
      } else {
         CHECK(times == 1 && told == D3DDDIERR_DEVICEREMOVED && dev.lost == told && !dev.stats.nativeBlits && !dev.stats.otherBlits);
         dev.lost = S_OK; /* as far as this fixture is concerned */
      }
      const Steps steps = f.nvk.run();
      CHECK(!contains(steps, "CmdBlitImage") && contains(steps, draw(3, 2, 4 * 1)) == memory);
      blit_destroy(&dev);
   }
}

/* The draw behind a blit has all that it would have without: registers, what
 * macros have been told, constants and textures. */
void state_after_blits()
{
   const FLOAT factors[4] = {0.5f, 0.25f, 0.125f, 1};
   const D3D10_DDI_VIEWPORT viewports[3] = {{1, 2, 30, 12, 0, 1}, {0, 0, 8, 8, 0.5f, 1}, {4, 2, 8, 8, 0.25f, 0.5f}};
   const D3D10_DDI_RECT rects[3] = {{0, 1, 20, 9}, {1, 1, 5, 5}, {2, 2, 9, 9}};
   RasterizerState raster{};
   raster.desc = {D3D10_DDI_FILL_WIREFRAME, D3D10_DDI_CULL_FRONT, TRUE, 3, 1, 2, FALSE, TRUE, FALSE, FALSE};
   DepthStencilState depth{};
   const D3D10_DDI_DEPTH_STENCILOP_DESC face = {D3D10_DDI_STENCIL_OP_REPLACE, D3D10_DDI_STENCIL_OP_INCR, D3D10_DDI_STENCIL_OP_ZERO,
                                                D3D10_DDI_COMPARISON_LESS};
   depth.desc.DepthEnable = depth.desc.StencilEnable = depth.desc.FrontEnable = depth.desc.BackEnable = TRUE;
   depth.desc.DepthWriteMask = D3D10_DDI_DEPTH_WRITE_MASK_ALL;
   depth.desc.DepthFunc = D3D10_DDI_COMPARISON_GREATER;
   depth.desc.StencilReadMask = 0x7f; depth.desc.StencilWriteMask = 0x3f;
   depth.desc.FrontFace = depth.desc.BackFace = face;
   BlendState blend{}, logic{};
   blend.equations[0] = logic.equations[0] = {VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_OP_SUBTRACT,
                                              VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MAX};
   blend.desc.BlendEnable[0] = blend.desc.AlphaToCoverageEnable = TRUE;
   blend.desc.RenderTargetWriteMask[0] = 0x6;
   logic.desc.RenderTargetWriteMask[0] = logic.desc.RenderTargetWriteMask[1] = 0xf;
   logic.logicOpEnabled = true;
   logic.logicOp = VK_LOGIC_OP_XOR;
   Shader *geometry = nullptr;
   const std::function<void(Fixture &)> states[] = {
      [](Fixture &) {},
      [&](Fixture &f) { /* everything the fixed stages have */
         f.target(&f.views[0], &f.views[2]);
         f.table.pfnSetRasterizerState(f.h, {&raster});
         f.table.pfnSetDepthStencilState(f.h, {&depth}, 3);
         f.table.pfnSetBlendState(f.h, {&blend}, factors, 1);
         f.table.pfnSetViewports(f.h, 3, 13, viewports);
         f.table.pfnSetScissorRects(f.h, 3, 13, rects);
      },
      [&](Fixture &f) { /* slot 0 of both stages */
         f.ps[1].srvMask[0] = f.ps[1].samplerMask = 1;
         f.ps[1].srvKind[0] = 5;
         f.ps[1].srvs_known();
         f.pixel_shader(&f.ps[1]);
         const D3D10DDI_HSHADERRESOURCEVIEW s{&f.views[3]};
         f.table.pfnPsSetShaderResources(f.h, 0, 1, &s);
         f.constants(STAGE_VS, 0, &f.buffers[1]);
         f.constants(STAGE_PS, 3, &f.buffers[2]);
      },
      [](Fixture &f) { /* only depth, and nothing which draws pixels */
         const D3D10DDI_HRENDERTARGETVIEW none{};
         f.table.pfnSetRenderTargets(f.h, &none, 0, 8, {&f.views[2]});
         f.pixel_shader(nullptr);
      },
      [&](Fixture &f) { /* other primitives with a vertex buffer */
         f.vs.inputRegisters = 1;
         f.stream(2, &f.buffers[0], 12, 0x20);
         f.table.pfnIaSetInputLayout(f.h, {&f.layout});
         f.table.pfnIaSetTopology(f.h, D3D10_DDI_PRIMITIVE_TOPOLOGY_LINESTRIP);
      },
      [&](Fixture &f) { /* another last stage before the rasterizer */
         f.program(*geometry, STAGE_GS, 3, 0x55);
         f.table.pfnGsSetShader(f.h, {geometry});
      },
      [&](Fixture &f) { /* two targets with layers */
         const D3D10DDI_HRENDERTARGETVIEW two[2] = {{&f.views[0]}, {&f.views[1]}};
         f.views[0].layers = f.views[1].layers = 5;
         f.table.pfnSetRenderTargets(f.h, two, 2, 6, {});
         f.table.pfnSetBlendState(f.h, {&logic}, factors, ~0u);
      },
   };
   const auto name = [](const std::string &step) { return step.substr(0, step.find(':')); };
   for (size_t n = 0; n < std::size(states); ++n) {
      for (unsigned kind = 0; kind < 4; ++kind) {
         Shader gs;
         geometry = &gs;
         Fixture f;
         Device &dev = f.dev;
         Driver &nvk = f.nvk;
         f.adapter.vk.caps.tessellationShader = true;
         dev.currentChunk = &f.uploads;
         Image from(f, 0, 64, 32, 3, 4), to(f, 1, 16, 32), opaque(f, 2, 32, 16, 1, 1, DXGI_FORMAT_B8G8R8X8_UNORM);
         View view;
         view.dev = &dev; view.res = &from; view.format = from.format; view.info.format = from.vkFormat;
         view.info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 3, 0, 4};
         const auto blit = [&] {
            const RECT part = {4, 2, 36, 18};
            if (kind == 0)
               return native_color_blit(&dev, &to, 0, to.all(), &from, 1, from.all(1));
            if (kind == 1)
               return native_color_blit(&dev, &opaque, 0, {1, 2, 9, 7}, &from, 3, part);
            if (kind == 2)
               return native_mips(&dev, &view);
            DXGI_DDI_ARG_BLT turn = {};
            turn.hDevice = reinterpret_cast<DXGI_DDI_HDEVICE>(&dev);
            turn.hSrcResource = reinterpret_cast<DXGI_DDI_HRESOURCE>(static_cast<Resource *>(&from));
            turn.hDstResource = reinterpret_cast<DXGI_DDI_HRESOURCE>(static_cast<Resource *>(&to));
            turn.DstRight = 16; turn.DstBottom = 32;
            turn.Rotate = DXGI_DDI_MODE_ROTATION_ROTATE90;
            return rotated_blit(&dev, &turn, &part);
         };
         states[n](f);
         /* A program which is off is no matter, or slots which no shader reads.
          * Which constant buffer was bound last is nothing but that. */
         const Shader *const pixel = dev.stage[STAGE_PS].shader;
         const auto skip = [&](const std::string &what) {
            const std::string where = name(what);
            for (const uint32_t method : {NVB197_SET_CONSTANT_BUFFER_SELECTOR_A, NVB197_SET_CONSTANT_BUFFER_SELECTOR_B,
                                          NVB197_SET_CONSTANT_BUFFER_SELECTOR_C})
               if (where == name(write(method, 0))) return true;
            if (where == name(call(NVK_MME_SELECT_CB0, {0}))) return true;
            if (!dev.native.colors && where == name(write(NVB197_SET_BLEND(0), 0))) return true; /* without a target */
            for (const uint32_t method : {NVB197_SET_PIPELINE_PROGRAM(GROUP_PS + 1), NVB197_SET_PIPELINE_REGISTER_COUNT(GROUP_PS + 1),
                                          NVB197_SET_PIPELINE_BINDING(GROUP_PS + 1)})
               if (!pixel && where == name(write(method, 0))) return true;
            for (const uint32_t slot : {PICTURE, PICTURE + 4})
               if ((!pixel || !pixel->reads_srv(0)) && where == name(root(slot, {0}))) return true;
            return false;
         };
         f.draws();
         CHECK(f.native());
         const Hardware want(nvk);
         for (const bool first : {false, true}) {
            if (first) {
               CHECK(SUCCEEDED(flush(&dev, false)));
               for (auto &r : nvk.registers) r.second = UNUSED;
               nvk.calls.clear();
               std::fill(nvk.table.begin(), nvk.table.end(), UNUSED);
               for (auto &group : nvk.buffers) for (ConstantBuffer &b : group) b = {1, 1};
            }
            const uint32_t before = dev.stats.nativeBlits;
            CHECK(blit() == S_OK && !dev.rendering && dev.stats.nativeBlits == before + (kind == 2 ? 2 : 1));
            nvk.run();
            f.table.pfnDraw(f.h, 3, 0);
            CHECK(f.native() && nvk.run().back() == draw(3));
            const auto unset = [&](const std::string &what) {
               /* Slots which nobody has set up in this recording are nobody's. */
               return first && (what.find(words("root", 0, {}).substr(0, 4)) == 0 || what.find("buffer") == 0);
            };
            if (!same_hardware(Hardware(nvk), want, [&](const std::string &what) { return skip(what) || unset(what); })) {
               std::fprintf(stderr, "state %zu behind blit %u%s\n", n, kind, first ? ", the first of its recording" : "");
               std::exit(1);
            }
            if (first && pixel && pixel->reads_srv(0))
               CHECK(nvk.table[PICTURE / 4] == want.table[PICTURE / 4] && nvk.table[PICTURE / 4 + 1] == want.table[PICTURE / 4 + 1]);
            if (first)
               CHECK(nvk.buffers[GROUP_VS][native_slot(0)] == want.buffers[GROUP_VS * 18 + native_slot(0)]);
         }
         blit_destroy(&dev);
      }
   }
}

/* What a pass from here cannot do is for NVK, and then nothing has happened
 * yet. Errors are told once. */
void refused_blits()
{
   static HRESULT told;
   static unsigned times;
   struct Case {
      const char *name;
      void (*spoil)(Fixture &, Image &to, Image &from);
   };
   const Case cases[] = {
      {"switched off", [](Fixture &f, Image &, Image &) { f.dev.native.blits = false; }},
      {"no such target", [](Fixture &f, Image &, Image &) { f.nvk.no_target = true; }},
      {"no shader", [](Fixture &f, Image &, Image &) { f.nvk.no_shader = true; }},
      {"a shader for NVK only", [](Fixture &f, Image &, Image &) { f.nvk.unfit_shader = true; }},
      {"no sampler", [](Fixture &f, Image &, Image &) { f.nvk.no_sampler = true; }},
      {"no memory for constants", [](Fixture &f, Image &, Image &) { f.reports.used = f.reports.size; }},
      {"several samples", [](Fixture &, Image &, Image &from) { from.samples = VK_SAMPLE_COUNT_4_BIT; }},
      {"integers", [](Fixture &, Image &to, Image &) { to.format = DXGI_FORMAT_R8G8B8A8_UINT; }},
      {"without a type", [](Fixture &, Image &, Image &from) { from.format = DXGI_FORMAT_R8G8B8A8_TYPELESS; }},
      {"depth", [](Fixture &, Image &, Image &from) { from.aspects = VK_IMAGE_ASPECT_DEPTH_BIT; }},
      {"a volume", [](Fixture &, Image &to, Image &) { to.imageType = VK_IMAGE_TYPE_3D; }},
      {"for copies only", [](Fixture &, Image &, Image &from) { from.bind = 0; }},
      {"the same image", [](Fixture &, Image &to, Image &from) { to.storage.image = from.storage.image; }},
   };
   for (const Case &c : cases) {
      Fixture f([](Device &dev) {
         dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { told = hr; ++times; };
         dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *) VKAPI_CALL {
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
         };
      });
      Device &dev = f.dev;
      times = 0;
      Image from(f, 0, 64, 32), to(f, 1, 32, 16);
      f.draws();
      const VkImage image = to.storage.image;
      c.spoil(f, to, from);
      for (unsigned i = 0; i < 2; ++i) {
         const uint32_t made = f.nvk.made;
         const HRESULT hr = native_color_blit(&dev, &to, 0, {0, 0, 9, 9}, &from, 0, from.all());
         if (hr != S_FALSE || times || !f.native() || !same(f.draws(), {draw(3)}) || dev.stats.nativeBlits) {
            std::fprintf(stderr, "%s: %x\n", c.name, unsigned(hr));
            std::exit(1);
         }
         CHECK(!i || f.nvk.made == made); /* What is of no use is not made again. */
      }
      to.storage.image = image;
      f.nvk.no_shader = f.nvk.no_sampler = false;
      blit_destroy(&dev);
      CHECK(f.nvk.pictures.empty());
   }
   { /* No view of the source: Direct3D hears of it, and nothing is drawn by anybody. */
      Fixture f([](Device &dev) { dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { told = hr; ++times; }; });
      Image from(f, 0, 64, 32), to(f, 1, 32, 16);
      f.draws();
      times = 0;
      f.nvk.no_view = true;
      CHECK(native_color_blit(&f.dev, &to, 0, to.all(), &from, 0, from.all()) == E_OUTOFMEMORY && times == 1 && told == E_OUTOFMEMORY);
      CHECK(f.native() && same(f.draws(), {draw(3)}) && !f.dev.stats.nativeBlits && !to.storage.lastUse);
      f.nvk.no_view = false;
      CHECK(native_color_blit(&f.dev, &to, 0, to.all(), &from, 0, from.all()) == S_OK && f.dev.stats.nativeBlits == 1);
      blit_destroy(&f.dev);
   }
   { /* Nothing more is recorded for a device which is lost. */
      Fixture f;
      Image from(f, 0, 64, 32), to(f, 1, 32, 16);
      f.draws();
      f.ends();
      f.dev.lost = DXGI_ERROR_DEVICE_REMOVED;
      CHECK(native_color_blit(&f.dev, &to, 0, to.all(), &from, 0, from.all()) == DXGI_ERROR_DEVICE_REMOVED);
      CHECK(f.nvk.run().empty() && !f.dev.stats.nativeBlits);
      f.dev.lost = S_OK;
      blit_destroy(&f.dev);
   }
   if (!own_memory) { /* NVK is out of memory: whatever it can do about that, a pass from here cannot begin. */
      Fixture f;
      Image from(f, 0, 64, 32), to(f, 1, 32, 16);
      f.draws();
      f.nvk.result = VK_ERROR_OUT_OF_HOST_MEMORY;
      CHECK(native_color_blit(&f.dev, &to, 0, to.all(), &from, 0, from.all()) == S_FALSE && !f.dev.stats.nativeBlits && !f.dev.native.next);
      blit_destroy(&f.dev);
   }
   /* Blits which turn an image or only change its alpha come to NVK's pass if
    * there is none from here, with the same rectangle. */
   for (const bool native : {false, true}) {
      Fixture f;
      Device &dev = f.dev;
      dev.currentChunk = &f.uploads;
      dev.blitVertex[0] = dev.blitFragment = handle<VkShaderEXT>(2);
      Image from(f, 0, 64, 32, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM), to(f, 1, 32, 16, 1, 1, DXGI_FORMAT_B8G8R8X8_UNORM);
      dev.native.blits = native;
      const RECT part = {1, 2, 9, 7};
      CHECK(blit_bgra_targets(&dev, &to, 0, part, &from, 0, part) == S_OK);
      const Steps steps = f.nvk.run();
      CHECK(contains(steps, draw(3)) == native && contains(steps, "CmdBeginRendering") == !native && contains(steps, "CmdDraw") == !native);
      CHECK(dev.stats.nativeBlits == native && dev.stats.otherBlits == !native && dev.stats.copyBytes == 8 * 5 * 4);
      CHECK(native || (f.nvk.info.renderArea.offset.x == 1 && f.nvk.info.renderArea.extent.width == 8));
      CHECK(f.draws().back() == draw(3) && f.native());
      dev.blitVertex[0] = dev.blitFragment = VK_NULL_HANDLE;
      blit_destroy(&dev);
   }
}

/* The GPU writes number `n` of the results which are not in a pool of NVK's:
 * what it has counted, or the time. */
Steps report(uint32_t n, uint32_t value, uint32_t operation)
{
   const uint64_t address = REPORTS + 16 * n;
   return {write(NVB197_SET_REPORT_SEMAPHORE_A, uint32_t(address >> 32)), write(NVB197_SET_REPORT_SEMAPHORE_B, uint32_t(address)),
           write(NVB197_SET_REPORT_SEMAPHORE_C, value), write(NVB197_SET_REPORT_SEMAPHORE_D, operation)};
}
const std::string WRITES = write(NVB197_FLUSH_PENDING_WRITES, 0);
/* The numbers behind these two are the words of NVK. */
Steps counted(uint32_t n) { return report(n, 0, 0xa80f006) + Steps{WRITES, write(NVB197_SET_ZPASS_PIXEL_COUNT, 0)}; }
Steps time(uint32_t n) { return Steps{WRITES} + report(n, 1, 0xf010); }

/* A query between Begin and End. NVK records it between the words from here,
 * or those for samples are from here if there is memory of tgd3d's own. */
struct Counting {
   D3D10DDI_QUERY type;
   bool own() const { return own_memory && type == D3D10DDI_QUERY_OCCLUSION; }
   Steps starts() const
   {
      return own() ? Steps{write(NVB197_CLEAR_REPORT_VALUE, 1), write(NVB197_SET_ZPASS_PIXEL_COUNT, 1)} : Steps{"CmdBeginQuery"};
   }
   Steps ends(uint32_t n) const { return own() ? counted(n) : Steps{"CmdEndQuery"}; }
};

struct TestQuery {
   Fixture &f;
   alignas(Query) BYTE storage[sizeof(Query)];
   TestQuery(Fixture &fixture, D3D10DDI_QUERY type) : f(fixture)
   {
      D3D10DDIARG_CREATEQUERY desc = {};
      desc.Query = type;
      f.table.pfnCreateQuery(f.h, &desc, {storage}, {});
      CHECK(SUCCEEDED(f.dev.lost));
   }
   ~TestQuery() { f.table.pfnDestroyQuery(f.h, {storage}); }
   TestQuery(const TestQuery &) = delete;
   void begin() { f.table.pfnQueryBegin(f.h, {storage}); }
   void end() { f.table.pfnQueryEnd(f.h, {storage}); }
   /* What an application asks for. That is wrong before the GPU has done it. */
   UINT64 result()
   {
      UINT64 value = ~UINT64_C(0);
      f.table.pfnQueryGetData(f.h, {storage}, &value, sizeof(value), 0);
      return value;
   }
   /* Or only whether the GPU has. */
   void state() { f.table.pfnQueryGetData(f.h, {storage}, nullptr, 0, 0); }
};

void counting(const Counting &c)
{
   Fixture f;
   auto &nvk = f.nvk;
   TestQuery q(f, c.type);
   uint32_t n = 0; /* results so far */
   f.draws();
   q.begin();
   CHECK(nvk.run().empty() && f.native());
   CHECK(same(f.draws(), c.starts() + Steps{draw(3)}) && f.native() && same(f.draws(), {draw(3)}));
   q.end();
   CHECK(same(f.draws(), c.ends(n++) + Steps{draw(3)}) && same(f.draws(), {draw(3)}));
   /* One which is still counting when the pass ends goes on in the next. The
    * barrier is for who has recorded last. */
   const std::string next = c.own() ? BARRIER : "CmdPipelineBarrier2";
   q.begin();
   CHECK(same(f.draws(), c.starts() + Steps{draw(3)}) && same(f.ends(), c.ends(n++)));
   CHECK(same(f.draws(), Steps{next} + c.starts() + Steps{draw(3)}));
   /* No matter how little room is left. */
   for (unsigned i = 0; i < 40; ++i) {
      nvk.room = 1 + i;
      CHECK(same(f.ends(), c.ends(n++)));
      f.leave(nvk.room);
      const Steps steps = f.draws();
      CHECK(same(steps, Steps{barrier()} + c.starts() + Steps{draw(3)}));
   }
   q.end();
   CHECK(same(f.ends(), c.ends(n++)));
   CHECK(!!f.dev.cmd == !c.own() || !own_memory);

   /* In a pass of NVK's, which does not end for them. */
   f.programs[3].fits = false;
   f.pixel_shader(&f.ps[2]);
   CHECK(f.draws().back() == "CmdDraw" && f.ordinary());
   q.begin();
   CHECK(same(f.draws(), c.starts() + Steps{"CmdDraw"}) && f.ordinary() && same(f.draws(), {"CmdDraw"}));
   q.end();
   CHECK(same(f.draws(), c.ends(n++) + Steps{"CmdDraw"}) && f.ordinary());
   q.begin();
   CHECK(same(f.draws(), c.starts() + Steps{"CmdDraw"}));
   CHECK(same(f.ends(), c.ends(n++) + Steps{"CmdEndRendering"}));
}

/* When it is, without a pass, in one, and in one of NVK's. */
void timestamps()
{
   Fixture f;
   auto &nvk = f.nvk;
   TestQuery q(f, D3D10DDI_QUERY_TIMESTAMP);
   auto &pools = f.dev.queries[QUERY_TIMESTAMP].pools;
   if (!own_memory) { /* Only a Vulkan command buffer without a pass takes them. */
      CHECK(pools.size() == 1 && pools[0]->pool && !pools[0]->reports);
      f.draws();
      q.end();
      CHECK(same(nvk.run(), {"CmdPipelineBarrier2", "CmdWriteTimestamp"}) && !f.dev.rendering && !f.dev.native.next);
      return;
   }
   CHECK(pools.size() == 1 && !pools[0]->pool && pools[0]->reports.address() == REPORTS);
   uint32_t n = 0;
   /* It may be the first of a recording. */
   q.end();
   CHECK(same(nvk.run(), Steps{BEGIN, BARRIER} + time(n++)) && !f.dev.cmd && f.dev.cmdHasWork);
   Steps steps = f.draws();
   CHECK(steps[0] == BARRIER && begins(steps, draw(3)));
   /* The pass goes on, with a new packet behind that. */
   q.end();
   CHECK(same(nvk.run(), time(n++)) && f.native() && same(f.draws(), {draw(3)}));
   CHECK(f.ends().empty());
   q.end();
   q.end();
   CHECK(same(nvk.run(), Steps{BARRIER} + time(n) + Steps{BARRIER} + time(n + 1)) && !f.dev.cmd);
   n += 2;
   /* What an application wants to be cleared comes before it. */
   const FLOAT color[4] = {1, 0, 0, 1};
   f.table.pfnClearRenderTargetView(f.h, {&f.views[1]}, const_cast<FLOAT *>(color));
   CHECK(nvk.run().empty());
   q.end();
   steps = nvk.run();
   CHECK(steps.size() > 6 && contains(steps, call(NVK_MME_CLEAR, {clear_color(0), 1})) && f.dev.pendingClears.empty() && !f.dev.cmd);
   CHECK(same(Steps(steps.end() - 6, steps.end()), Steps{BARRIER} + time(n++)));
   /* A pass of NVK's goes on as well. */
   f.programs[3].fits = false;
   f.pixel_shader(&f.ps[2]);
   CHECK(f.draws().back() == "CmdDraw" && f.ordinary() && f.dev.cmd);
   q.end();
   CHECK(same(nvk.run(), time(n++)) && f.ordinary() && same(f.draws(), {"CmdDraw"}));
   /* Behind something of NVK's, which gets the barrier. */
   CHECK(same(f.ends(), {"CmdEndRendering"}) && cmd_begin(&f.dev));
   nvk.command("CmdDispatch");
   nvk.run();
   q.end();
   CHECK(same(nvk.run(), Steps{"CmdPipelineBarrier2"} + time(n++)));
}

/* What the GPU has written is the result, but nothing before it has. */
void results()
{
   static uint64_t done;
   static HRESULT error;
   done = 0;
   Fixture f([](Device &dev) {
      dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *value) VKAPI_CALL { *value = done; return VK_SUCCESS; };
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { error = hr; };
   });
   /* There is something in the memory before. */
   std::fill(std::begin(f.results), std::end(f.results), 77);
   TestQuery samples(f, D3D10DDI_QUERY_OCCLUSION), some(f, D3D10DDI_QUERY_OCCLUSIONPREDICATE), when(f, D3D10DDI_QUERY_TIMESTAMP);
   const Slice counts = f.dev.queries[QUERY_OCCLUSION].pools[0]->reports, times = f.dev.queries[QUERY_TIMESTAMP].pools[0]->reports;
   auto *const count = reinterpret_cast<NativeReport *>(counts.cpu()), *const time = reinterpret_cast<NativeReport *>(times.cpu());
   CHECK(uint8_t(uintptr_t(count)) % 16 == 0 && counts.size == 256 * 16 && times.size == 64 * 16);
   CHECK(!count[0].time && !count[255].value && !count[255].time && !time[0].time && !time[63].time);
   samples.begin();
   some.begin();
   f.draws();
   f.ends(); /* The second part of the result is from the next pass. */
   f.draws();
   samples.end();
   some.end();
   when.end();
   CHECK(SUCCEEDED(flush(&f.dev, false)) && !f.dev.cmd);
   const auto asks = [&](TestQuery &q) { error = S_OK; q.state(); return error; };
   /* Who only asks whether there is a result must get the same answer. */
   const auto waits = [&](TestQuery &q) {
      const bool before = asks(q) == DXGI_DDI_ERR_WASSTILLDRAWING;
      error = S_OK;
      const bool nothing = q.result() == ~UINT64_C(0) && error == DXGI_DDI_ERR_WASSTILLDRAWING;
      return before && nothing && asks(q) == DXGI_DDI_ERR_WASSTILLDRAWING && SUCCEEDED(f.dev.lost);
   };
   const QueryPool *const pool = f.dev.queries[QUERY_OCCLUSION].pools[0];
   count[0] = {40, 1};
   count[1] = {2, 2};
   time[0] = {1, 123456789012};
   CHECK(waits(samples) && waits(some) && waits(when));
   done = f.dev.submitted;
   /* Something is wrong if that has come without a result. It never is zero. */
   for (NativeReport *missing : {&count[1], &count[0], &time[0]}) {
      const NativeReport written = std::exchange(*missing, NativeReport{});
      CHECK(missing == &time[0] ? waits(when) : waits(samples) && waits(some));
      CHECK(pool->users == 2); /* and nobody else gets the others meanwhile */
      *missing = written;
   }
   /* Once there is one it stays, whatever becomes of the memory, and is counted once. */
   CHECK(asks(samples) == S_OK && asks(when) == S_OK && pool->users == 1);
   const auto right = [&] {
      error = S_OK;
      return samples.result() == 42 && when.result() == 123456789012 && BOOL(some.result()) == TRUE && SUCCEEDED(error);
   };
   count[0].time = time[0].time = 0;
   CHECK(waits(some) && pool->users == 1);
   count[0].time = 1;
   CHECK(right() && !pool->users);
   count[0] = count[1] = time[0] = {};
   CHECK(right() && asks(samples) == S_OK && asks(some) == S_OK && asks(when) == S_OK && right());
}

void queries()
{
   counting({D3D10DDI_QUERY_OCCLUSION});
   counting({D3D10DDI_QUERY_PIPELINESTATS});
   timestamps();
   if (own_memory)
      results();
   /* Both at a time, in this order. */
   Fixture f;
   const Counting samples{D3D10DDI_QUERY_OCCLUSION}, statistics{D3D10DDI_QUERY_PIPELINESTATS};
   TestQuery a(f, samples.type), b(f, statistics.type);
   f.draws();
   b.begin();
   a.begin();
   CHECK(same(f.draws(), samples.starts() + statistics.starts() + Steps{draw(3)}) && f.native());
   a.end();
   CHECK(same(f.draws(), samples.ends(0) + Steps{draw(3)}) && f.native());
   a.begin();
   CHECK(same(f.draws(), samples.starts() + Steps{draw(3)}) && same(f.ends(), samples.ends(1) + statistics.ends(0)));
   a.end();
   CHECK(same(f.draws(), Steps{"CmdPipelineBarrier2"} + statistics.starts() + Steps{draw(3)}));
}

/* Makes the pieces of the memory shorter, wherever that is. */
struct Length {
   explicit Length(uint32_t words)
   {
      next_room = words;
      if (own_memory)
         CommandMemory::length = words;
   }
   ~Length()
   {
      next_room = 4096;
      CommandMemory::length = CommandMemory::PIECE_WORDS;
   }
   Length(const Length &) = delete;
};

/* The memory comes in pieces, and nobody writes behind the end of one. */
void room()
{
   Steps want;
   for (uint32_t room = 4096; room >= (own_memory ? 512 : 1); room = room > 700 ? 700 : room > 512 ? 512 : room / 3) {
      const Length length(room);
      Fixture f;
      Steps all;
      auto also = [&](const Steps &steps) { all.insert(all.end(), steps.begin(), steps.end()); };
      const FLOAT factor[4] = {};
      RasterizerState raster{};
      f.vs.inputRegisters = 1;
      f.table.pfnIaSetInputLayout(f.h, {&f.layout});
      for (unsigned i = 0; i < 60; ++i) {
         f.constants(i & 1 ? STAGE_PS : STAGE_VS, i & 1 ? 3 : 0, &f.buffers[i % 3]);
         f.stream(2, i % 5 ? &f.buffers[i % 3] : nullptr, 4 * i, 4 * (i % 7));
         const D3D10_DDI_VIEWPORT viewport{float(i % 4), 0, 16, 16, 0, 1};
         f.table.pfnSetViewports(f.h, 1, 15, &viewport);
         raster.desc.ScissorEnable = i % 3 == 0;
         f.table.pfnSetRasterizerState(f.h, {&raster});
         f.table.pfnSetBlendState(f.h, {}, factor, i % 6 ? ~0u : 1u);
         f.pixel_shader(&f.ps[i % 4 == 3]);
         also(f.draws(i + 1));
         if (i % 9 == 8) also(f.ends());
      }
      CHECK(f.nvk.most <= 512 && f.native());
      if (want.empty()) want = all;
      CHECK(same(all, want));
      CHECK(room < 512 ? f.piece() >= 60 : f.piece() < 11 && (room > 1024 || f.piece() > 1));
   }
}

/* A draw which does not fit by a single word is in the next piece as a whole. */
void last_words()
{
   for (uint32_t i = 0; i < 14; ++i) {
      const Length length(700 + i);
      Fixture f;
      f.table.pfnIaSetIndexBuffer(f.h, {&f.buffers[0]}, DXGI_FORMAT_R16_UINT, 0);
      CHECK(begins(f.draws(), draw(3)));
      for (uint32_t n = 1; n < 200; ++n) {
         if (i & 1) CHECK(same(f.draws(n), {draw(n)}));
         f.table.pfnDrawIndexed(f.h, n, 0, 0);
         CHECK(f.nvk.run().back() == draw_indexed(n));
      }
      CHECK(f.piece() >= 2 && f.ends().empty());
      f.nvk.check_end();
   }
}

/* Most draws need no macro. One word is enough, and those which follow each
 * other share a packet, until anything else is recorded. */
void batches()
{
   constexpr auto on = [](Device &dev) { dev.vk.NativeBatch = true; };
   const auto word = [](uint32_t count, uint32_t start = 0) { return 4u << 28 | count << 16 | start; };
   const auto base = [](uint32_t v) { return write(NVB197_SET_GLOBAL_BASE_VERTEX_INDEX, v); };
   const auto first = [](uint32_t v) { return write(NVB197_SET_GLOBAL_BASE_INSTANCE_INDEX, v); };
   const auto whole = [](bool indexed, uint32_t count, uint32_t start) -> Steps {
      const uint32_t method = indexed ? NVB197_SET_INDEX_BUFFER_F : NVB197_SET_VERTEX_ARRAY_START;
      return {write(NVB197_BEGIN, 4), write(method, start), write(method + 4, count), write(NVB197_END, 0)};
   };
   struct Drawing : Fixture {
      using Fixture::Fixture;
      void vertices(UINT count, UINT start = 0, UINT instances = 1, UINT first = 0)
      {
         table.pfnDrawInstanced(h, count, instances, start, first);
      }
      void indices(UINT count, UINT start = 0, INT base = 0, UINT instances = 1, UINT first = 0)
      {
         table.pfnDrawIndexedInstanced(h, count, instances, start, base, first);
      }
      void index_buffer(DXGI_FORMAT format, UINT offset = 0) { table.pfnIaSetIndexBuffer(h, {&buffers[0]}, format, offset); }
      /* Of draws of one word. FrameStats knows that when the pass is over. */
      uint32_t packets() const
      {
         const FrameStats &s = dev.stats;
         return s.draws - s.nativeCalls - s.nativeLarge - s.nativeEmpty - s.nativeJoined;
      }
   };

   {
      Drawing f(on);
      auto &nvk = f.nvk;
      const auto &stats = f.dev.stats;
      /* The macro does the first one, which leaves all that it writes known. */
      CHECK(begins(f.draws(), draw(3)));
      f.table.pfnDraw(f.h, 3, 0);
      f.vertices(6, 7);
      f.vertices(4095, 65535);
      CHECK(same(nvk.run(), {packed(VERTICES, {word(3), word(6, 7), word(4095, 65535)})}));
      f.vertices(1);
      f.table.pfnIaSetTopology(f.h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      f.vertices(2, 1);
      CHECK(same(nvk.run(), {joined(VERTICES, {word(1), word(2, 1)})}));
      CHECK(stats.nativeCalls == 1 && f.packets() == 1 && !stats.nativeLarge && !stats.nativeEmpty);

      /* Larger numbers have registers of their own. Nothing joins these. */
      f.vertices(4096);
      CHECK(same(nvk.run(), whole(false, 4096, 0)));
      f.vertices(3, 65536);
      CHECK(same(nvk.run(), whole(false, 3, 65536)));
      f.vertices(3);
      CHECK(same(nvk.run(), {packed(VERTICES, {word(3)})}) && stats.nativeLarge == 2 && f.packets() == 2);

      /* Indices are 16 or 32 bits wide, and another buffer ends the packet. */
      const uint64_t address = f.buffers[0].slice.address();
      const auto bind = [&](VkIndexType type) {
         return call(NVK_MME_BIND_IB, {uint32_t(address >> 32), uint32_t(address), (1 << 20) - 0x1000, uint32_t(type)});
      };
      f.index_buffer(DXGI_FORMAT_R16_UINT);
      f.vertices(4);
      CHECK(same(nvk.run(), {joined(VERTICES, {word(4)})}));
      f.indices(6, 2);
      f.table.pfnDrawIndexed(f.h, 3, 8, 0);
      CHECK(same(nvk.run(), {bind(VK_INDEX_TYPE_UINT16), packed(INDICES16, {word(6, 2), word(3, 8)})}));
      f.index_buffer(DXGI_FORMAT_R32_UINT);
      f.indices(6, 2);
      CHECK(same(nvk.run(), {bind(VK_INDEX_TYPE_UINT32), packed(INDICES32, {word(6, 2)})}));
      f.index_buffer(DXGI_FORMAT_R16_UINT);
      f.indices(4097, 65537);
      Steps large = whole(true, 4097, 65537);
      large.insert(large.begin(), bind(VK_INDEX_TYPE_UINT16));
      CHECK(same(nvk.run(), large) && stats.nativeLarge == 3);

      /* What is added to indices is written if it changes. Without indices
       * nothing is added, and the first vertex is part of the draw. */
      f.indices(3, 8, -5);
      f.indices(3, 9, -5);
      f.indices(3, 9, 5);
      CHECK(same(nvk.run(), {base(-5), packed(INDICES16, {word(3, 8), word(3, 9)}), base(5), packed(INDICES16, {word(3, 9)})}));
      f.vertices(3, 5);
      f.indices(3, 0, 0);
      f.vertices(3, 5);
      CHECK(same(nvk.run(), {base(0), packed(VERTICES, {word(3, 5)}), packed(INDICES16, {word(3)}), packed(VERTICES, {word(3, 5)})}));

      /* The macro draws several instances. It ends the packet, and leaves
       * known what it has written. */
      const uint32_t calls = stats.nativeCalls;
      f.vertices(3, 5);
      f.vertices(3, 5, 2);
      f.vertices(3, 5);
      f.vertices(4096, 0, 7);
      CHECK(same(nvk.run(), {joined(VERTICES, {word(3, 5)}), draw(3, 2, 5), packed(VERTICES, {word(3, 5)}), draw(4096, 7)}));
      f.index_buffer(DXGI_FORMAT_R32_UINT);
      f.indices(9, 1, 0, 3);
      f.indices(9, 1);
      f.indices(3, 0, 7, 5);
      CHECK(same(nvk.run(), {bind(VK_INDEX_TYPE_UINT32), draw_indexed(9, 3, 1), packed(INDICES32, {word(9, 1)}),
                             draw_indexed(3, 5, 0, 7)}) && stats.nativeCalls == calls + 4);
      f.indices(3, 0, 7);
      f.vertices(3, 0, 1, 9);
      f.vertices(3, 1, 1, 9);
      f.vertices(3, 1);
      CHECK(same(nvk.run(), {packed(INDICES32, {word(3)}), base(0), first(9), packed(VERTICES, {word(3), word(3, 1)}), first(0),
                             packed(VERTICES, {word(3, 1)})}));

      /* Nothing is no draw, and does not come between others. */
      f.vertices(0);
      f.vertices(3, 0, 0);
      f.indices(0, 7, 7);
      f.vertices(5);
      CHECK(same(nvk.run(), {joined(VERTICES, {word(5)})}) && stats.nativeEmpty == 3);
      const uint32_t packed = stats.draws - stats.nativeCalls - stats.nativeLarge - stats.nativeEmpty;
      CHECK(stats.draws == 35 && packed == 24);
      const uint32_t packets = f.packets();
      CHECK(f.ends().empty() && stats.nativeDraws == 35 && stats.gm20bDraws == 35);
      CHECK(stats.nativePacked() == packed && stats.nativePackets() == packets && packets < packed);
   }

   /* Whatever is recorded in between ends the packet, also if NVK does it. */
   {
      Drawing f(on);
      auto &nvk = f.nvk;
      const auto one = [&](UINT start = 0) { return packed(VERTICES, {word(3, start)}); };
      f.draws();
      CHECK(same(f.draws(), {one()}));
      for (const Counting c : {Counting{D3D10DDI_QUERY_OCCLUSION}, Counting{D3D10DDI_QUERY_PIPELINESTATS}}) {
         TestQuery q(f, c.type);
         q.begin();
         CHECK(same(f.draws(), c.starts() + Steps{one()}));
         q.end();
         CHECK(same(f.draws(), c.ends(0) + Steps{one()}));
      }
      CHECK(f.ends().empty() && same(f.draws(), {barrier(), one()}));
      f.table.pfnIaSetTopology(f.h, D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST);
      CHECK(same(f.draws(), {write(NVB197_SET_PRIMITIVE_TOPOLOGY, NVB197_SET_PRIMITIVE_TOPOLOGY_V_LINELIST),
                             packed(VERTICES, {1u << 28 | 3 << 16})}));
      f.table.pfnIaSetTopology(f.h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      f.draws();
      f.constants(STAGE_VS, 13, &f.buffers[1]);
      Steps steps = f.draws();
      CHECK(steps.size() > 4 && steps.back() == one());
      f.table.pfnClearRenderTargetView(f.h, {&f.views[0]}, std::array<FLOAT, 4>{1, 0, 0, 1}.data());
      f.table.pfnDraw(f.h, 3, 0);
      steps = nvk.run();
      CHECK(steps.size() > 4 && steps.back() == one());
      f.pixel_shader(&f.ps[2]);
      steps = f.draws();
      CHECK(steps.size() > 1 && steps.back() == one());

      /* Nobody knows the registers when NVK has used the 3D engine. */
      f.ends();
      f.blit();
      CHECK(begins(f.draws(), draw(3)) && same(f.draws(), {one()}));
      /* Or in another command buffer. */
      CHECK(SUCCEEDED(flush(&f.dev, false)) && !f.dev.stats.nativeCalls && !f.packets());
      f.table.pfnDraw(f.h, 3, 0);
      CHECK(begins(nvk.run(), draw(3)) && same(f.draws(), {one()}));
      /* A lost device draws nothing, not even into a packet which is there. */
      f.dev.lost = DXGI_ERROR_DEVICE_REMOVED;
      f.vertices(3);
      CHECK(nvk.run().empty());
   }

   /* The memory serves the next command buffer as well. There is no packet
    * then where one has ended before, whatever that kept of it. */
   for (const bool indexed : {false, true}) {
      Drawing f(on);
      auto &nvk = f.nvk;
      const auto one = [&](UINT count) { return indexed ? f.indices(count) : f.vertices(count); };
      f.index_buffer(DXGI_FORMAT_R16_UINT);
      nvk.same_memory = true;
      one(3);
      nvk.run();
      const ptrdiff_t before = f.place();
      one(4);
      one(5);
      const ptrdiff_t end = f.place();
      CHECK(end == before + 3 && nvk.run().size() == 1);
      CHECK(SUCCEEDED(flush(&f.dev, false)));
      one(3);
      const ptrdiff_t after = f.place();
      CHECK(after < end && SUCCEEDED(flush(&f.dev, false)));
      if (own_memory) {
         CHECK(cmd_mark(&f.dev));
         for (ptrdiff_t i = after; i < end; ++i)
            native_words(&f.dev, NOTHING);
      } else {
         CHECK(cmd_begin(&f.dev, nullptr));
         while (f.place() < end - after)
            nvk.command("CmdPipelineBarrier2");
      }
      nvk.run();
      one(3);
      CHECK(f.place() == end && nvk.run().back() == (indexed ? draw_indexed(3) : draw(3)));
      one(6);
      CHECK(same(nvk.run(), {packed(indexed ? INDICES16 : VERTICES, {word(6)})}) && f.ends().empty());
   }

   /* A vertex shader which numbers vertices or instances sees what the last
    * macro has told it. All others can go without. */
   for (const uint8_t reads : {0, 1, 2, 3}) {
      constexpr uint32_t VERTEX = NVK_TGD3D_NATIVE_READS_VERTEX, INSTANCE = NVK_TGD3D_NATIVE_READS_INSTANCE;
      static_assert((VERTEX | INSTANCE) == 3);
      const bool vertex = reads & VERTEX, instance = reads & INSTANCE;
      Drawing f(on);
      auto &nvk = f.nvk;
      f.programs[0].native.draw_parameters = reads;
      f.index_buffer(DXGI_FORMAT_R16_UINT);
      f.vertices(3, 10, 1, 7);
      CHECK(begins(nvk.run(), draw(3, 1, 10, 7)));
      f.vertices(6, 10, 1, 7);
      f.vertices(6, 11, 1, 7);
      if (vertex) /* counted from the first one of the draw */
         CHECK(same(nvk.run(), {packed(VERTICES, {word(6, 10)}), draw(6, 1, 11, 7)}));
      else
         CHECK(same(nvk.run(), {packed(VERTICES, {word(6, 10), word(6, 11)})}));
      f.vertices(6, 11, 1, 8);
      CHECK(same(nvk.run(), instance ? Steps{draw(6, 1, 11, 8)} : Steps{first(8), packed(VERTICES, {word(6, 11)})}));
      f.vertices(65536, 11, 1, 8);
      CHECK(same(nvk.run(), whole(false, 65536, 11)));
      f.vertices(65536, 12, 1, 8);
      CHECK(same(nvk.run(), vertex ? Steps{draw(65536, 1, 12, 8)} : whole(false, 65536, 12)));

      /* Indices only depend on what is added to them. */
      f.indices(3, 0, 4, 1, 8);
      f.indices(3, 1, 4, 1, 8);
      f.indices(3, 2, 4, 1, 8);
      Steps steps = nvk.run(), want = {packed(INDICES16, {word(3), word(3, 1), word(3, 2)})};
      if (vertex)
         want = {draw_indexed(3, 1, 0, 4, 8), packed(INDICES16, {word(3, 1), word(3, 2)})};
      else
         want.insert(want.begin(), base(4));
      steps.erase(steps.begin()); /* the buffer */
      CHECK(same(steps, want));
      f.indices(3, 2, 5, 1, 8);
      CHECK(same(nvk.run(), vertex ? Steps{draw_indexed(3, 1, 2, 5, 8)} : Steps{base(5), packed(INDICES16, {word(3, 2)})}));
      /* The same start means something else without indices. */
      f.vertices(3, 5, 1, 8);
      CHECK(same(nvk.run(), vertex ? Steps{draw(3, 1, 5, 8)} : Steps{base(0), packed(VERTICES, {word(3, 5)})}));
      f.indices(3, 5, 5, 1, 8);
      CHECK(same(nvk.run(), vertex ? Steps{draw_indexed(3, 1, 5, 5, 8)} : Steps{base(5), packed(INDICES16, {word(3, 5)})}));

      /* The next shader asks for both, one of which may have changed since the
       * macro was called last. */
      Shader next;
      f.program(next, STAGE_VS, 3, 0x33);
      next.srvs_known();
      f.programs[3].native.draw_parameters = VERTEX | INSTANCE;
      for (const bool other_base : {false, true}) {
         const INT b = other_base ? 7 : 6;
         const UINT i = other_base ? 9 : 10;
         f.table.pfnVsSetShader(f.h, {&f.vs});
         f.indices(3, 6, 6, 1, 9);
         f.indices(3, 6, b, 1, i);
         nvk.run();
         f.table.pfnVsSetShader(f.h, {&next});
         f.indices(3, 6, b, 1, i);
         f.indices(3, 7, b, 1, i);
         steps = nvk.run();
         CHECK(steps.size() > 2);
         if (other_base ? vertex : instance)
            CHECK(steps.back() == packed(INDICES16, {word(3, 6), word(3, 7)}));
         else
            CHECK(steps[steps.size() - 2] == draw_indexed(3, 1, 6, b, i) && steps.back() == packed(INDICES16, {word(3, 7)}));
      }
      f.table.pfnVsSetShader(f.h, {&f.vs});
   }

   /* A packet ends with the memory, and never has more than 1024 draws. */
   for (const uint32_t room : {8192u, 1030u, 700u, 40u, 13u}) {
      if (own_memory && room < NATIVE_ROOM)
         break;
      const Length length(room);
      Drawing f(on);
      CHECK(begins(f.draws(), draw(3)));
      std::vector<std::string> want;
      for (uint32_t i = 0; i < 3000; ++i) {
         f.vertices(3, i);
         want.push_back(words("", word(3, i), {}));
      }
      std::vector<std::string> got;
      uint32_t most = 0, packets = 0;
      for (const std::string &step : f.nvk.run()) {
         const std::string head = words("packed", VERTICES, {});
         CHECK(!step.compare(0, head.size(), head));
         uint32_t draws = 0;
         for (size_t at = head.size(); at < step.size(); ++draws) {
            const size_t end = std::min(step.find(' ', at + 1), step.size());
            got.push_back(step.substr(at, end - at) + ":");
            at = end;
         }
         most = std::max(most, draws);
         ++packets;
      }
      /* With less room the first piece is larger than the others, as the
       * state before the first draw has to fit. */
      const uint32_t words = own_memory ? room - CommandMemory::LAST_WORDS : room;
      CHECK(got == want && (room < 700 || most == std::min(words - 1, 1024u)));
      CHECK(f.packets() == packets && f.ends().empty());
      f.nvk.check_end();
   }

   /* A packet of its own takes two words, and there may be just one. */
   for (const uint32_t room : {700u, 701u}) {
      const Length length(room);
      Drawing f(on);
      f.index_buffer(DXGI_FORMAT_R16_UINT);
      f.indices(1);
      f.nvk.run();
      for (uint32_t n = 1; n < 1000; ++n) {
         f.vertices(n);
         f.indices(n);
         CHECK(same(f.nvk.run(), {packed(VERTICES, {word(n)}), packed(INDICES16, {word(n)})}));
      }
      CHECK(f.piece() >= 5 && f.ends().empty());
      f.nvk.check_end();
   }

   /* As the class describes them, and as the register has them. */
   static constexpr struct { VkPrimitiveTopology topology; uint32_t begin, value; } topologies[] = {
      {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, 0, 1}, {VK_PRIMITIVE_TOPOLOGY_LINE_LIST, 1, 2}, {VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, 3, 3},
      {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, 4, 4}, {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, 5, 5},
      {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN, 6, 0x1015}, {VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY, 10, 10},
      {VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY, 11, 11}, {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY, 12, 12},
      {VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY, 13, 13}, {VK_PRIMITIVE_TOPOLOGY_PATCH_LIST, 14, 14}};
   for (const auto &t : topologies)
      CHECK(begin_op(t.topology) == t.begin && primitive_topology(t.topology) == t.value);
}

/* Every function asks for as many words as it can take when nothing is known
 * about the hardware. If there is one less, all of them go into the next piece
 * of the memory. */
void reservations()
{
   const Length length(1024);
   Fixture f;
   auto &nvk = f.nvk;
   Device &dev = f.dev;
   CHECK(begins(f.draws(), draw(3)));
   nvk.room = 1; /* The next piece has what is asked for, and not a word more. */
   struct Result { uint32_t asked, written; size_t pieces; Steps steps; };
   auto record = [&](uint32_t left, auto &&function) {
      {
         NativeGap gap(&dev);
         f.leave(left);
      }
      nvk.run();
      std::memset(&dev.hardware, 0xff, offsetof(NativeHardware, shaders));
      std::memset(dev.hardware.shaders, 0, sizeof(dev.hardware.shaders));
      nvk.most = 0;
      const size_t piece = f.piece();
      const uint32_t *const start = dev.native.next;
      function();
      nvk.check_end();
      const size_t pieces = f.piece() - piece;
      const uint32_t *const from = pieces ? f.piece_start() : start;
      const uint32_t asked = !own_memory ? nvk.most : pieces ? uint32_t(dev.native.asked - from) : 0;
      return Result{asked, uint32_t(dev.native.next - from), pieces, nvk.run()};
   };

   VkViewport viewports[16];
   for (uint32_t i = 0; i < 16; ++i) viewports[i] = {float(i), 1, 8, 4, 0.25f, 0.75f};
   for (const uint32_t count : {1, 2, 16}) {
      Steps want;
      for (uint32_t i = 0; i < count; ++i) {
         const float scale_and_offset[6] = {4, 2, 0.5f, i + 4.0f, 3, 0.25f};
         for (uint32_t k = 0; k < 6; ++k) want.push_back(write(NVB197_SET_VIEWPORT_SCALE_X(i) + 4 * k, float_bits(scale_and_offset[k])));
         want.push_back(write(NVB197_SET_VIEWPORT_CLIP_HORIZONTAL(i), i | 8 << 16));
         want.push_back(write(NVB197_SET_VIEWPORT_CLIP_VERTICAL(i), 1 | 4 << 16));
         want.push_back(call(NVK_MME_SET_VIEWPORT_MIN_MAX_Z, {i, float_bits(0.25f), float_bits(0.75f)}));
         want.push_back(write(NVB197_SET_VIEWPORT_COORDINATE_SWIZZLE(i), viewport_swizzle));
      }
      const uint32_t words = 16 * count;
      for (uint32_t left = 1; left < words + 2; ++left) {
         const Result r = record(left, [&] { native_viewports(&dev, count, viewports); });
         CHECK(same(r.steps, want) && r.written == words);
         CHECK(left < words ? r.pieces == 1 && r.asked == words : !r.pieces && !r.asked);
      }
      native_viewports(&dev, count, viewports);
      CHECK(nvk.run().empty());
   }

   /* The others, each with what makes the most words. */
   const FLOAT constants[4] = {1, 2, 3, 4};
   VkBool32 enables[8];
   VkColorComponentFlags masks[8];
   VkColorBlendEquationEXT equations[8];
   VkRect2D rects[16];
   VkVertexInputBindingDescription2EXT bindings[16];
   VkVertexInputAttributeDescription2EXT attributes[32];
   std::fill_n(enables, 8, VK_TRUE);
   std::fill_n(masks, 8, 0xf);
   std::fill_n(equations, 8, VkColorBlendEquationEXT{VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MAX,
                                                     VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_OP_MIN});
   for (uint32_t i = 0; i < 16; ++i) {
      rects[i] = {{int32_t(i), 1}, {0x4000, 0x4000}};
      bindings[i] = {VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, nullptr, i, 0, VK_VERTEX_INPUT_RATE_INSTANCE, 0x10000 + i};
   }
   for (uint32_t i = 0; i < 32; ++i)
      attributes[i] = {VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, nullptr, i, i / 2, VK_FORMAT_R32G32B32_SFLOAT, 4 * i};
   nvk_tgd3d_raster_state raster{};
   raster.depth_bias = 1.5f;
   raster.slope_bias = 2.5f;
   raster.depth_bias_clamp = 3.5f;
   raster.cull_mode = VK_CULL_MODE_BACK_BIT;
   NativeClear clear;
   clear.colors = 0xff;
   VkClearColorValue color{{1, 2, 3, 4}};
   std::fill_n(clear.color, 8, &color);
   clear.depth = clear.stencil = true;
   clear.value = {0.5f, 0xff};
   VkClearRect areas[NativeClear::RECTS];
   for (uint32_t i = 0; i < NativeClear::RECTS; ++i) areas[i] = {{{int32_t(i), 1}, {0x4000, 0x4000}}, 0, 1};
   clear.rects = areas;
   clear.count = 1;
   NativeClear clear_rects = clear;
   clear_rects.colors = 1;
   clear_rects.count = NativeClear::RECTS;
   uint32_t handles[NVK_TGD3D_MAX_HANDLES] = {};
   /* Both bases change, to what does not fit an immediate value. */
   auto draw_without_macro = [&](uint32_t count) {
      dev.hardware.baseVertex = dev.hardware.baseInstance = 0;
      dev.native.batch = true;
      native_draw<true>(&dev, count, 1, 0, -5, IMMEDIATE_END);
      dev.native.batch = false;
   };
   const std::vector<std::pair<const char *, std::function<void()>>> functions{
      {"static", [&] { native_static(&dev); }},
      {"sample mask", [&] { native_sample_mask(&dev, 0xffff); }},
      {"topology", [&] { native_topology(&dev, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST, true, 32); }},
      {"lines", [&] { native_lines(&dev, VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT); }},
      {"rasterizer", [&] { native_raster(&dev, raster, true); }},
      {"depth and stencil", [&] { native_depth_stencil(&dev, {}); }},
      {"blending", [&] { native_blend(&dev, {true, true, VK_LOGIC_OP_COPY, 8, enables, equations, masks, constants}); }},
      {"scissors", [&] { native_scissors(&dev, 16, rects); }},
      {"no scissors", [&] { native_scissors(&dev, 0, rects); }},
      {"vertex input", [&] { native_vertex_input(&dev, 16, bindings, 32, attributes); }},
      {"no streams", [&] { dev.vertexSlots = 0xffff; native_vertex_buffers(&dev); }},
      {"no indices", [&] { dev.indexBuffer = &f.buffers[0]; dev.indexOffset = 1 << 20; native_index_buffer(&dev); }},
      {"shaders", [&] { CHECK(native_shaders(&dev, ~0u)); }},
      {"constant buffers", [&] {
         f.vs.cbMask = (1 << D3D_CB_SLOTS) - 1;
         dev.stage[STAGE_VS].cbDirty = f.vs.cbMask;
         for (uint32_t slot = 0; slot < D3D_CB_SLOTS; ++slot) {
            dev.stage[STAGE_VS].cb[slot] = &f.buffers[slot % 3];
            dev.stage[STAGE_VS].cbOffset[slot] = 256 * slot;
            dev.stage[STAGE_VS].cbBytes[slot] = 256;
         }
         dev.dirty = 1u << (DIRTY_CONSTANTS_SHIFT + STAGE_VS);
         native_constant_buffers(&dev);
      }},
      {"clear", [&] { native_clear(&dev, clear); }},
      {"clear rectangles", [&] { native_clear(&dev, clear_rects); }},
      {"count", [&] { native_count(&dev); }},
      {"counted", [&] { native_counted(&dev, REPORTS); }},
      {"time", [&] { native_time(&dev, REPORTS); }},
      {"handles", [&] { native_handles(&dev, 0, NVK_TGD3D_MAX_HANDLES, handles); }},
      {"draw", [&] { native_draw<true>(&dev, 3, 1, 0, -5, 1); }},
      {"packed draw", [&] { draw_without_macro(3); }},
      {"large draw", [&] { draw_without_macro(PACKED_COUNT_END); }},
   };
   f.programs[0].native.data_size = f.programs[1].native.data_size = 256;
   for (const auto &function : functions) {
      const Result r = record(1, function.second);
      if ((own_memory ? r.pieces == 1 : r.pieces && r.asked <= NATIVE_ROOM) && r.written && r.written <= r.asked)
         continue;
      std::fprintf(stderr, "%s: %u words asked for, %u written, %zu pieces\n", function.first, r.asked, r.written, r.pieces);
      std::exit(1);
   }

   /* A pass with every target there can be, and whatever else it begins with. */
   for (Target &t : f.targets) t.words[COLOR_COMPRESSION] = t.words[DEPTH_LAYER] = IMMEDIATE_END;
   VkRenderingAttachmentInfo colors[8] = {}, depth = {};
   for (VkRenderingAttachmentInfo *a : {colors, colors + 1, colors + 2, colors + 3, colors + 4, colors + 5, colors + 6, colors + 7, &depth}) {
      a->imageView = handle<VkImageView>(&f.targets[a == &depth ? 2 : (a - colors) & 1]);
      a->loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
   }
   VkRenderingInfo info = {};
   info.renderArea.extent = {0x4000, 0x4000};
   info.layerCount = 1;
   info.colorAttachmentCount = 8;
   info.pColorAttachments = colors;
   info.pDepthAttachment = info.pStencilAttachment = &depth;
   native_end(&dev);
   nvk.taken = dev.native.known = false;
   f.leave(1);
   CHECK(native_begin(&dev, info, VK_FORMAT_D24_UNORM_S8_UINT));
   const Steps begin = nvk.run();
   CHECK(contains(begin, write(NVB197_SET_COLOR_COMPRESSION(7), IMMEDIATE_END)) && contains(begin, write(NVB197_SET_ZT_LAYER, IMMEDIATE_END)));
   CHECK(contains(begin, call(NVK_MME_CLEAR, {clear_color(7), 1})) && contains(begin, call(NVK_MME_CLEAR, {clear_color(0) | clear_depth | clear_stencil, 1})));
   nvk.check_end();
   dev.rendering = true;
   CHECK(f.ends().empty());
}

/* The memory by itself. */
void command_memory()
{
   constexpr uint32_t LENGTH = CommandMemory::PIECE_WORDS - CommandMemory::LAST_WORDS, KEPT = 16;
   const long allocations = program_live_allocations();
   {
      CommandMemory m;
      /* Others can see it: a compiler need not make an allocation, or let it
       * fail, if it finds that nobody uses the memory. */
      __asm__ volatile("" : : "r"(&m) : "memory");
      using Check = CommandMemoryCheck;
      struct Handed { uint32_t first, count; bool header; };
      std::vector<Handed> handed;
      auto hand_over = [&] {
         handed.clear();
         m.hand_over([&](uint32_t *words, uint32_t count, bool header) {
            CHECK(!(uintptr_t(words - 8) & 7) || !header);
            handed.push_back({*words, count, header});
         });
      };
      auto was = [&](const std::vector<Handed> &want) {
         return handed.size() == want.size() && std::equal(handed.begin(), handed.end(), want.begin(), [](const Handed &a, const Handed &b) {
            return a.first == b.first && a.count == b.count && a.header == b.header; });
      };
      uint32_t serial = 0;
      auto fill = [&](uint32_t count) { CHECK(m.end - m.next >= ptrdiff_t(count)); while (count--) *m.next++ = ++serial; };

      program_fail_new_after(0);
      CHECK(!m.create() && !m.usable());
      program_fail_new_after(-1);
      CHECK(m.create() && m.usable() && m.create() && Check::pieces(m) == 1 && !m.next && !m.end && !m.pending());

      m.begin();
      uint32_t *const first = m.next;
      CHECK(first && m.end - first == ptrdiff_t(LENGTH) && !m.pending());
      hand_over();
      CHECK(was({}));
      fill(7);
      CHECK(m.pending());
      hand_over();
      CHECK(was({{1, 7, true}}) && !m.pending() && m.next == first + 7);
      hand_over();
      CHECK(was({}));
      /* Two more, one of which nobody has written to, and in the middle of the last. */
      fill(3);
      CHECK(m.grow() && m.pending() && m.grow());
      CHECK(m.pending() && Check::piece(m) == 2 && m.end - m.next == ptrdiff_t(LENGTH));
      fill(LENGTH);
      CHECK(m.next == m.end);
      for (uint32_t i = 0; i < CommandMemory::LAST_WORDS; ++i) *m.next++ = 0; /* behind all others in the same piece */
      CHECK(m.pending() && m.grow());
      fill(1);
      hand_over();
      CHECK(was({{8, 3, false}, {11, CommandMemory::PIECE_WORDS, true}, {11 + LENGTH, 1, true}}) && !m.pending());
      fill(2);
      CHECK(m.grow());
      hand_over(); /* the piece which is full now, and nothing of the next */
      CHECK(was({{12 + LENGTH, 2, false}}) && !m.pending());
      fill(1);
      hand_over();
      CHECK(was({{14 + LENGTH, 1, true}}));
      m.finish();
      CHECK(!m.next && !m.end && !m.pending() && m.usable() && Check::pieces(m) == 5);

      /* They serve the next recording, which has nothing of the last one. */
      m.begin();
      CHECK(m.next == first && !m.pending());
      fill(1);
      CHECK(m.grow() && Check::pieces(m) == 5);
      fill(2);
      hand_over();
      CHECK(was({{15 + LENGTH, 1, true}, {16 + LENGTH, 2, true}}));
      m.finish();

      /* A long one keeps its memory, until there is one which is not. */
      for (const uint32_t length : {KEPT - 1, KEPT, KEPT + 1, 40u, 30u, 1u, KEPT + 1}) {
         const uint32_t before = Check::pieces(m);
         m.begin();
         for (uint32_t i = 1; i < length; ++i) CHECK(m.grow());
         CHECK(Check::piece(m) == length - 1 && Check::pieces(m) == std::max(before, length));
         m.finish();
         /* Beyond KEPT, only what this one has had stays. */
         CHECK(Check::pieces(m) == std::max(std::min(before, KEPT), length));
      }

      /* Without memory for another piece it is this one from its start. */
      m.begin();
      for (uint32_t i = 1; i < KEPT + 1; ++i) CHECK(m.grow());
      fill(5);
      const uint32_t *const start = m.next - 5;
      program_fail_new_after(0);
      CHECK(!m.grow() && m.next == start && m.end - start == ptrdiff_t(LENGTH));
      program_fail_new_after(-1);
      CHECK(m.grow() && m.next != start);
      m.destroy();
      CHECK(!m.usable() && !m.next && !m.end && !m.pending() && !Check::pieces(m) && program_live_allocations() == allocations + 1);
      m.finish();
      CHECK(m.create());
   }
   CHECK(program_live_allocations() == allocations);
}

/* Recordings in memory of tgd3d's own: what they begin and end with, and what
 * NVK gets when. */
void own_recordings()
{
   constexpr uint32_t HEADER = NVK_TGD3D_NATIVE_HEADER, ALONE = NVK_TGD3D_NATIVE_ALONE;
   using Flags = std::vector<uint32_t>;
   static unsigned submitted;
   submitted = 0;
   const Length length(700);
   Fixture f([](Device &dev) {
      dev.vk.QueueSubmit2 = [](VkQueue, uint32_t count, const VkSubmitInfo2 *info, VkFence) VKAPI_CALL {
         CHECK(count == 1 && info->commandBufferInfoCount == 1 && info->pCommandBufferInfos->commandBuffer == driver->dev->cmd);
         ++submitted; return VK_SUCCESS;
      };
   });
   auto &nvk = f.nvk;
   Device &dev = f.dev;
   const FrameStats &stats = dev.stats;
   auto submit = [&] {
      const unsigned before = submitted;
      CHECK(SUCCEEDED(flush(&dev, false)) && !dev.recording() && !dev.cmd && !dev.gmWriter.cursor && !dev.native.next);
      CHECK(!stats.commandWords && !stats.commandGaps);
      return submitted == before + 1;
   };
   auto starts = [&](const Steps &steps) { return steps[0] == BEGIN && steps[1] == BARRIER && begins(steps, draw(3)); };

   CHECK(SUCCEEDED(flush(&dev, false)) && !submitted && !dev.recording()); /* There is nothing yet. */

   /* NVK's command buffer is there for the submission only. */
   CHECK(starts(f.draws()) && !dev.cmd && !dev.gmWriter.cursor && dev.recording() && dev.native.known);
   const uint32_t *const memory = f.piece_start();
   CHECK(f.ends().empty() && same(f.draws(), {BARRIER, draw(3)}));
   const ptrdiff_t used = f.place();
   CHECK(submit() && nvk.appended == Flags{ALONE | HEADER} && ptrdiff_t(nvk.appended_words) == used + 2 && same(nvk.ended, {END}));
   /* The next recording starts from nothing, in the same memory. */
   CHECK(starts(f.draws()) && f.piece_start() == memory);
   /* One which is longer than a piece still has nothing from NVK. */
   const D3D10_DDI_VIEWPORT viewports[2] = {{0, 0, 32, 16, 0, 1}, {0, 0, 8, 8, 0, 1}};
   while (f.piece() < 3) {
      f.table.pfnSetViewports(f.h, 1, 15, &viewports[f.place() & 1]);
      CHECK(f.draws().back() == draw(3));
   }
   CHECK(submit() && nvk.appended == (Flags{ALONE | HEADER, HEADER, HEADER, HEADER}) && same(nvk.ended, {END}));
   CHECK(CommandMemoryCheck::pieces(dev.commands) == 4);

   /* What NVK records comes behind all that is there by then. */
   CHECK(starts(f.draws()));
   CHECK(cmd_begin(&dev) == dev.cmd && dev.cmd && nvk.taken);
   CHECK(nvk.appended == Flags{HEADER} && nvk.appended_words == stats.commandWords && stats.commandGaps == 1);
   nvk.command("CmdCopyBuffer");
   CHECK(same(nvk.run(), {"CmdPipelineBarrier2", "CmdCopyBuffer"}));
   /* Barriers next to its commands are NVK's, but the 3D engine is as it was. */
   CHECK(same(f.draws(), {"CmdPipelineBarrier2", draw(3)}) && nvk.appended.size() == 1 && f.native());
   CHECK(cmd_begin(&dev) && nvk.appended == (Flags{HEADER, 0}) && stats.commandGaps == 2 && stats.commandWords == nvk.appended_words);
   nvk.command("CmdCopyBuffer");
   CHECK(cmd_begin(&dev) && stats.commandGaps == 2);
   nvk.command("CmdCopyBuffer");
   CHECK(same(nvk.run(), {"CmdPipelineBarrier2", "CmdCopyBuffer", "CmdPipelineBarrier2", "CmdCopyBuffer"}));
   CHECK(submit() && nvk.appended.size() == 2 && same(nvk.ended, {"CmdPipelineBarrier2"}));

   /* It may be the first, or have used the 3D engine. */
   CHECK(cmd_begin(&dev) && !nvk.taken && !dev.native.known && nvk.appended.empty() && stats.commandGaps == 1);
   nvk.command("CmdDispatch");
   CHECK(same(nvk.run(), {"CmdPipelineBarrier2", "CmdDispatch"}));
   Steps steps = f.draws();
   CHECK(steps[0] == "CmdPipelineBarrier2" && begins(steps, draw(3)) && nvk.taken && dev.native.known);
   f.ends();
   f.blit();
   steps = f.draws();
   CHECK(steps[0] == "CmdPipelineBarrier2" && begins(steps, draw(3)));
   f.ends();
   CHECK(submit() && nvk.appended == (Flags{HEADER, 0, HEADER}) && same(nvk.ended, {END})); /* A piece ends in the second pass. */

   /* A color which nobody has used yet, or somebody else in between. */
   CHECK(starts(f.draws()));
   ImageStorage &color = f.images[1].storage, &depth = f.images[2].storage;
   color.layoutReady = false;
   f.target(&f.views[1]);
   steps = f.draws();
   CHECK(contains(steps, FIRST_USE) && steps.back() == draw(3) && color.layoutReady && !dev.cmd);
   f.target(&f.views[0]);
   f.draws();
   color.externalShared = true;
   f.target(&f.views[1]);
   steps = f.draws();
   CHECK(contains(steps, FIRST_USE) && steps.back() == draw(3) && !dev.cmd && dev.sharedImages.size() == 1);
   f.target(&f.views[0]);
   f.draws();
   f.target(&f.views[1]);
   CHECK(!contains(f.draws(), FIRST_USE)); /* once in a recording */
   CHECK(submit() && nvk.appended == Flags{ALONE | HEADER} && same(nvk.ended, {END}) && dev.sharedImages.empty());
   /* With depth NVK may have more to do than anybody else knows of. */
   CHECK(contains(f.draws(), FIRST_USE) && !dev.cmd);
   depth.layoutReady = false;
   depth.aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   f.target(&f.views[1], &f.views[2]);
   steps = f.draws();
   CHECK(contains(steps, "CmdPipelineBarrier2") && steps.back() == draw(3) && dev.cmd && nvk.appended == Flags{HEADER} && stats.commandGaps == 1);
   /* Behind something of NVK's both are NVK's. */
   color.layoutReady = color.externalShared = false;
   f.target(&f.views[0]);
   f.ends();
   CHECK(cmd_begin(&dev));
   nvk.command("CmdCopyBuffer");
   nvk.run();
   f.target(&f.views[1]);
   steps = f.draws();
   CHECK(!contains(steps, FIRST_USE) && std::count(steps.begin(), steps.end(), "CmdPipelineBarrier2") == 2 && steps.back() == draw(3));
   CHECK(submit());

   /* A pass of NVK's ends before anything from here goes on. */
   f.draws();
   f.programs[3].fits = false;
   f.pixel_shader(&f.ps[2]);
   steps = f.draws();
   CHECK(begins_ordinary(steps) && steps[0] == BARRIER && f.ordinary() && !dev.commands.pending());
   f.pixel_shader(&f.ps[0]);
   CHECK(submit() && same(nvk.ended, {"CmdEndRendering", "CmdPipelineBarrier2"}) && nvk.appended == Flags{HEADER});
}

std::string moves(const Slice &to, uint32_t at, const Slice &from, uint32_t source, uint32_t bytes, bool waits = false)
{
   return copy(rows(to.address() + at, bytes), rows(from.address() + source, bytes), bytes, 1, 0, waits);
}
std::string fills(const Slice &to, uint32_t at, uint32_t count, uint32_t value, bool waits = false)
{
   return copy(rows(to.address() + at, 4 * count), words("words", 1, {value}), count, 1, 4, waits);
}

/* Copies and fills with words from here: which ones these are, what they wait
 * for, and what comes behind them. That their registers are those which NVK
 * uses is checked in its tests/host/native_copies.c. */
void copies()
{
   const Length length(700);
   Fixture f([](Device &dev) { dev.vk.QueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) VKAPI_CALL { return VK_SUCCESS; }; });
   Device &dev = f.dev;
   Driver &nvk = f.nvk;
   const FrameStats &stats = dev.stats;
   const Slice &a = f.buffers[0].slice, &b = f.buffers[1].slice, &c = f.buffers[2].slice;
   ImageStorage &image = f.images[3].storage, &other = f.images[1].storage;
   const VkBufferImageCopy region = {a.offset + 0x40, 64, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 1, 2, 1}, {8, 4, 0}, {20, 10, 1}};
   const auto texels = [&](const Resource &r) { return texels_of(&r, 3, region.imageOffset, region.imageExtent); };
   const auto upload = [&] { return copy_to_image(&dev, image, a, region, texels(f.images[3]), bytes_of(a, 0x40, 0xa00)); };
   const std::string NVK_BARRIER = "CmdPipelineBarrier2", NVK_UPLOAD = "CmdCopyBufferToImage";
   if (!own_memory) { /* NVK does them all. */
      CHECK(!dev.native.copies);
      nvk.levels[image.image] = {};
      CHECK(copy_bytes(&dev, a, 0x10, b, 0x20, 0x31) && same(nvk.run(), {NVK_BARRIER, "CmdCopyBuffer"}));
      CHECK(fill_bytes(&dev, c, 0, 16, 1) && same(nvk.run(), {"CmdFillBuffer"}));
      CHECK(upload() && same(nvk.run(), {NVK_BARRIER, NVK_UPLOAD}) && !stats.nativeCopies && stats.otherCopies == 3);
      return;
   }
   CHECK(dev.native.copies);

   /* One waits for others only if they have something in common that is written. */
   CHECK(copy_bytes(&dev, a, 0x10, b, 0x20, 0x30) && same(nvk.run(), {BEGIN, BARRIER, moves(a, 0x10, b, 0x20, 0x30)}));
   CHECK(copy_bytes(&dev, a, 0x40, b, 0x20, 0x30) && same(nvk.run(), {moves(a, 0x40, b, 0x20, 0x30)}));
   CHECK(copy_bytes(&dev, c, 0, a, 0x6f, 4) && same(nvk.run(), {moves(c, 0, a, 0x6f, 4, true)}));
   CHECK(copy_bytes(&dev, a, 0x10, b, 0, 4) && same(nvk.run(), {moves(a, 0x10, b, 0, 4)})); /* The first ones are over. */
   CHECK(copy_bytes(&dev, b, 3, c, 0x100, 1) && same(nvk.run(), {moves(b, 3, c, 0x100, 1, true)}));
   CHECK(fill_bytes(&dev, c, 0x100, 8, 7) && same(nvk.run(), {fills(c, 0x100, 2, 7, true)}));
   CHECK(fill_bytes(&dev, c, 0x108, 4, 8) && same(nvk.run(), {fills(c, 0x108, 1, 8)}));
   CHECK(fill_bytes(&dev, c, 0x104, 4, 9) && same(nvk.run(), {fills(c, 0x104, 1, 9, true)}));
   for (uint32_t i = 0; i < 40; ++i) /* or if there are too many */
      CHECK(copy_bytes(&dev, a, 16 * i, b, 16 * i, 16) && same(nvk.run(), {moves(a, 16 * i, b, 16 * i, 16, i % 12 == 11)}));
   /* Much takes more than one, and only the first of them can have to wait. */
   const Slice all = {&f.chunk, 0, f.chunk.size};
   const uint64_t base = f.chunk.address;
   constexpr uint32_t line = CopyBytes::LONGEST;
   CHECK(copy_bytes(&dev, all, 0x80000, all, 1, 3 * line + 5) &&
         same(nvk.run(), {copy(rows(base + 0x80000, line), rows(base + 1, line), line, 3, 0, true),
                          copy(rows(base + 0x80000 + 3 * line, 5), rows(base + 1 + 3 * line, 5), 5, 1)}));
   CHECK(fill_bytes(&dev, all, 4, 7 * line + 8, 5) &&
         same(nvk.run(), {copy(rows(base + 4, line), words("words", 1, {5}), line / 4, 7, 4, true),
                          copy(rows(base + 4 + 7 * line, 8), words("words", 1, {5}), 2, 1, 4)}));
   CHECK(stats.nativeCopies == 50 && !stats.otherCopies && !dev.cmd);

   /* Draws wait for them, and they for draws. */
   Steps steps = f.draws();
   CHECK(steps[0] == COPIED && steps[1] == BARRIER && begins(steps, draw(3)) && f.native() && !dev.cmd);
   CHECK(copy_bytes(&dev, a, 0, b, 0, 4) && same(nvk.run(), {BARRIER, moves(a, 0, b, 0, 4)}) && !dev.rendering);
   CHECK(same(f.draws(), {COPIED, BARRIER, draw(3)}));
   CHECK(copy_bytes(&dev, a, 0, b, 0, 4) && SUCCEEDED(flush(&dev, false)));
   CHECK(same(nvk.ended, {BARRIER, moves(a, 0, b, 0, 4), COPIED, END}) && nvk.appended[0] & NVK_TGD3D_NATIVE_ALONE);

   /* They are in one piece of the memory with everything they need. */
   CHECK(copy_bytes(&dev, a, 0, b, 0, 4));
   for (uint32_t room = 0; room < 40; ++room) {
      CHECK(cmd_mark(&dev));
      f.leave(room);
      nvk.run();
      const size_t piece = f.piece();
      const bool copying = dev.native.copying; /* This is over if the last piece has been full. */
      CHECK(copying || room > 4 + 4 + CopyBytes::WORDS);
      CHECK(copy_bytes(&dev, a, 0, b, 0, 4) && f.piece() == piece + (room < 4 + 4 + CopyBytes::WORDS));
      CHECK(same(nvk.run(), (copying ? Steps{COPIED} : Steps{}) + Steps{BARRIER, moves(a, 0, b, 0, 4)}));
   }
   /* Each piece can be a submission of its own, and has to wait for its copies
    * then, however little room there is. */
   const auto ends_with_copies = [&](size_t before) {
      const auto pieces = CommandMemoryCheck::pending(dev);
      const uint32_t *const end = pieces[pieces.size() - 1 - (f.piece() - before)].end;
      return std::equal(std::begin(COPIES_DONE), std::end(COPIES_DONE), end - std::size(COPIES_DONE));
   };
   CHECK(cmd_mark(&dev) && copy_bytes(&dev, a, 0, b, 0, 16) && nvk.run().size() == 3);
   for (uint32_t i = 1, more = 0; more < 3; ++i) {
      const size_t piece = f.piece();
      CHECK(copy_bytes(&dev, a, 16 * (i % 12), b, 16 * (i % 12), 16));
      const std::string moved = moves(a, 16 * (i % 12), b, 16 * (i % 12), 16, i % 12 == 0);
      if (f.piece() == piece) {
         CHECK(same(nvk.run(), {moved}));
         continue;
      }
      CHECK(same(nvk.run(), {COPIED, moved}) && f.piece() == piece + 1 && ends_with_copies(piece));
      ++more;
   }
   for (uint32_t room = 0; room < 2 * CopyBytes::WORDS + 4; ++room) {
      /* This takes two of them. */
      const auto twice = [&] { return copy_bytes(&dev, all, 0x80000, all, 1, 3 * line + 5); };
      const std::string first = copy(rows(base + 0x80000, line), rows(base + 1, line), line, 3),
                        second = copy(rows(base + 0x80000 + 3 * line, 5), rows(base + 1 + 3 * line, 5), 5, 1);
      CHECK(cmd_mark(&dev) && twice() && nvk.run().back() == second);
      dev.copiesSinceBarrier = 0; /* as if there was no other */
      f.leave(room);
      nvk.run();
      const size_t piece = f.piece();
      CHECK(twice() && f.piece() == piece + (room < 2 * CopyBytes::WORDS) && dev.native.copying);
      steps = nvk.run();
      CHECK(room < CopyBytes::WORDS       ? same(steps, {COPIED, first, second}) :
            room < 2 * CopyBytes::WORDS ? same(steps, {first, COPIED, second}) :
                                            same(steps, {first, second}));
      CHECK(f.piece() == piece || ends_with_copies(piece));
   }
   steps = f.draws();
   CHECK(steps[0] == COPIED && steps[1] == BARRIER && begins(steps, draw(3)));
   CHECK(copy_bytes(&dev, a, 0, b, 0, 4) && same(nvk.run(), {BARRIER, moves(a, 0, b, 0, 4)}));

   /* Images: from the level and the layer which are meant, a slice at a time. */
   constexpr uint64_t IMAGE = UINT64_C(0x6'0000'0000), LEVEL = 0x1000000, LAYER = 0x100000;
   nvk.levels[image.image] = {IMAGE, LAYER, 0x200, 0x80, 100, 60, 8, false, 2, 1, 4, 1, 1, 1, 1};
   nvk.levels[other.image] = {2 * IMAGE, LAYER, 0x300, 0xc0, 190, 50, 1, true, 0, 0, 4, 1, 1, 1, 1};
   const auto texel = [&](int32_t x, int32_t y, int32_t z) { return blocks(IMAGE + LEVEL + 2 * LAYER, 0x1120, {0x80, 60, 8}, {x, y, z}); };
   const uint64_t memory = a.address() + 0x40;
   CHECK(cmd_mark(&dev) && upload() && same(nvk.run(), {COPIED, BARRIER, copy(texel(8, 4, 0), rows(memory, 0x100), 20, 10, 4)}));
   VkBufferImageCopy slices = region;
   slices.imageOffset.z = 5;
   slices.imageExtent.depth = 3;
   CHECK(copy_from_image(&dev, a, image, slices, bytes_of(a, 0x40, 0x1e00), texels(f.images[3])) &&
         same(nvk.run(), {copy(rows(memory, 0x100), texel(8, 4, 5), 20, 10, 4, true), copy(rows(memory + 0xa00, 0x100), texel(8, 4, 6), 20, 10, 4),
                          copy(rows(memory + 0x1400, 0x100), texel(8, 4, 7), 20, 10, 4)}));
   const VkImageCopy both = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {3, 2, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 1, 2, 1}, {40, 30, 1}, {16, 8, 1}};
   const auto between = [&] { return copy_image(&dev, image, other, both, texels(f.images[3]), texels(f.images[1])); };
   const std::string own = copy(texel(40, 30, 1), rows(2 * IMAGE + 2 * 0x300 + 12, 0x300), 16, 8, 4, true);
   CHECK(between() && same(nvk.run(), {own}));
   /* NVK is asked for a level once, as long as it is the same one. */
   CHECK(nvk.asked == 2 && between() && upload() && nvk.asked == 2);
   VkImageCopy down = {both.dstSubresource, {0, 0, 0}, {VK_IMAGE_ASPECT_COLOR_BIT, 2, 2, 1}, {4, 0, 0}, {5, 6, 1}};
   nvk.run();
   CHECK(copy_image(&dev, image, image, down, texels(f.images[3]), texels(f.images[3])) && nvk.asked == 4);
   CHECK(same(nvk.run(), {copy(blocks(IMAGE + 2 * LEVEL + 2 * LAYER, 0x1120, {0x80, 60, 8}, {4, 0, 0}), texel(0, 0, 0), 5, 6, 4, true)}));
   CHECK(between() && nvk.asked == 4); /* The source came last. */
   nvk.run();
   /* The first use drops what caches have of it, also for the one which is read. */
   image.layoutReady = other.layoutReady = false;
   CHECK(between() && same(nvk.run(), {FIRST_USE, FIRST_USE, own}) && !dev.cmd);
   image.layoutReady = false;
   CHECK(upload() && same(nvk.run(), {COPIED, BARRIER, FIRST_USE, copy(texel(8, 4, 0), rows(memory, 0x100), 20, 10, 4)}));
   CHECK(copy_bytes(&dev, b, 0, c, 0, 4) && same(nvk.run(), {moves(b, 0, c, 0, 4)})); /* Nobody has to wait for that. */

   /* A clear which has not found its pass comes before a copy of the same image. */
   const auto back = [&] {
      const VkImageCopy from = {both.dstSubresource, both.dstOffset, both.srcSubresource, both.srcOffset, both.extent};
      return copy_image(&dev, other, image, from, texels(f.images[1]), texels(f.images[3]));
   };
   for (unsigned to = 0; to < 2; ++to) {
      FLOAT color[4] = {1, 0, 0, 1};
      f.table.pfnClearRenderTargetView(f.h, {&f.views[1]}, color);
      CHECK(copy_bytes(&dev, b, 0x10 + 8 * to, c, 0, 4) && upload() && dev.pendingClears.size() == 1);
      nvk.run();
      CHECK((to ? back() : between()) && dev.pendingClears.empty());
      steps = nvk.run();
      const auto clear = std::find(steps.begin(), steps.end(), call(NVK_MME_CLEAR, {clear_color(0), 1}));
      const size_t left = steps.end() - clear;
      CHECK(left > 3 && steps[steps.size() - 2] == BARRIER && !is_command(steps.back()));
      CHECK(steps.back() == (to ? copy(rows(2 * IMAGE + 2 * 0x300 + 12, 0x300), texel(40, 30, 1), 16, 8, 4) :
                                  copy(texel(40, 30, 1), rows(2 * IMAGE + 2 * 0x300 + 12, 0x300), 16, 8, 4)));
   }

   /* NVK gets those of which it alone knows how. It waits for the ones before,
    * and the next one from here for these if that depends on them. */
   for (unsigned why = 0; why < 7; ++why) {
      const nvk_tgd3d_native_level was[2] = {nvk.levels[image.image], nvk.levels[other.image]};
      const auto forget = [&] { image.copiedLevel = other.copiedLevel = UINT32_MAX; }; /* These are other images now. */
      const uint32_t before = stats.otherCopies;
      CHECK(cmd_mark(&dev));
      f.leave(600); /* No piece ends in between. */
      CHECK(copy_bytes(&dev, b, 0, c, 0, 4));
      nvk.run();
      switch (why) {
      case 0: nvk.levels.erase(image.image); break;
      case 1: nvk.levels.erase(other.image); break;
      case 2: nvk.levels[other.image].element_bytes = 8; break;
      case 3: nvk.levels[image.image].samples_x = 2; break;
      case 4: nvk.levels[other.image].samples_y = 2; break;
      case 5: image.aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT; break;
      case 6: other.aspects = VK_IMAGE_ASPECT_STENCIL_BIT; break;
      }
      forget();
      CHECK(between() && same(nvk.run(), {COPIED, NVK_BARRIER, "CmdCopyImage"}) && stats.otherCopies == before + 1);
      if (why == 0 || why == 5) {
         CHECK(copy_from_image(&dev, a, image, region, bytes_of(a, 0x40, 0xa00), texels(f.images[3])) &&
               same(nvk.run(), {NVK_BARRIER, "CmdCopyImageToBuffer"}));
         CHECK(upload() && same(nvk.run(), {NVK_BARRIER, NVK_UPLOAD}));
      }
      nvk.levels[image.image] = was[0];
      nvk.levels[other.image] = was[1];
      forget();
      image.aspects = other.aspects = VK_IMAGE_ASPECT_COLOR_BIT;
      CHECK(copy_bytes(&dev, b, 0, c, 0, 4) && same(nvk.run(), {moves(b, 0, c, 0, 4)}));
      CHECK(copy_bytes(&dev, c, 0x10, b, 0, 4) && same(nvk.run(), {COPIED, BARRIER, moves(c, 0x10, b, 0, 4)}));
      CHECK(copy_bytes(&dev, c, 0, b, 0, 4) && same(nvk.run(), {moves(c, 0, b, 0, 4)}));
      CHECK(copy_bytes(&dev, b, 0, c, 0, 4) && same(nvk.run(), {moves(b, 0, c, 0, 4, true)}));
      /* Nothing has gone out of order. */
      CHECK(cmd_begin(&dev) && same(nvk.run(), {COPIED, NVK_BARRIER}));
      nvk.command("CmdDispatch");
      nvk.run();
      CHECK(copy_bytes(&dev, b, 0, c, 0, 4) && same(nvk.run(), {NVK_BARRIER, moves(b, 0, c, 0, 4)}));
   }
   /* Stencil goes along where nobody has to take it out. */
   image.aspects = other.aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   CHECK(cmd_mark(&dev) && between());
   CHECK(nvk.run().back() == copy(texel(40, 30, 1), rows(2 * IMAGE + 2 * 0x300 + 12, 0x300), 16, 8, 4));
   /* NVK may have to do something before the first use of depth. The copy comes
    * after that, and somebody has to wait for it. */
   image.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
   image.layoutReady = false;
   CHECK(cmd_mark(&dev) && copy_from_image(&dev, a, image, region, bytes_of(a, 0x40, 0xa00), texels(f.images[3])));
   CHECK(same(nvk.run(), {COPIED, BARRIER, NVK_BARRIER, copy(rows(memory, 0x100), texel(8, 4, 0), 20, 10, 4)}));
   CHECK(SUCCEEDED(flush(&dev, false)) && same(nvk.ended, {COPIED, END}));

   /* Nothing is recorded any more once the device is lost. */
   f.dev.lost = DXGI_ERROR_DEVICE_REMOVED;
   CHECK(!copy_bytes(&dev, a, 0, b, 0, 4) && !fill_bytes(&dev, a, 0, 4, 0) && !upload() && !between() && !dev.recording());
}

/* Without the switch they are NVK's, with the rest from here as before. */
void copies_by_nvk()
{
   Fixture f([](Device &dev) { dev.vk.NativeCopies = false; });
   const Slice &a = f.buffers[0].slice, &b = f.buffers[1].slice;
   CHECK(!f.dev.native.copies && f.dev.commands.usable());
   CHECK(copy_bytes(&f.dev, a, 0, b, 0, 4) && same(f.nvk.run(), {"CmdPipelineBarrier2", "CmdCopyBuffer"}));
   Steps steps = f.draws();
   CHECK(steps[0] == "CmdPipelineBarrier2" && begins(steps, draw(3)));
   CHECK(copy_bytes(&f.dev, a, 0, b, 0, 4) && same(f.nvk.run(), {"CmdPipelineBarrier2", "CmdCopyBuffer"}));

   /* So they are if the device gets no memory for commands. */
   Fixture g([](Device &dev) {
      dev.vk.CreateSampler = [](VkDevice, const VkSamplerCreateInfo *, const VkAllocationCallbacks *, VkSampler *) VKAPI_CALL {
         shader_cache_fail_next_new(); /* the last thing before that */
         return VK_SUCCESS;
      };
   });
   CHECK(g.dev.vk.NativeCopies && !g.dev.commands.usable() && !g.dev.native.copies);
   CHECK(copy_bytes(&g.dev, g.buffers[0].slice, 0, g.buffers[1].slice, 0, 4) &&
         same(g.nvk.run(), {"CmdPipelineBarrier2", "CmdCopyBuffer"}));
}

/* Those which Direct3D has calls of their own for: the counter of a buffer for
 * streams, the one of a view which appends, and what a view of a buffer shows. */
void counters()
{
   Fixture f;
   Device &dev = f.dev;
   Driver &nvk = f.nvk;
   f.adapter.vk.caps.transformFeedback = true;
   f.adapter.vk.caps.maxFeedbackBuffer = UINT_MAX;
   Resource &stream = f.buffers[0], &counts = f.buffers[1], &data = f.buffers[2];
   stream.bind |= D3D10_DDI_BIND_STREAM_OUTPUT;
   stream.soCounter = {&f.chunk, 0x8000, 4};
   const D3D10DDI_HRESOURCE streams[2] = {{nullptr}, {&stream}};
   const UINT begin[2] = {8, 0x24}, append[2] = {0, UINT_MAX};
   f.table.pfnSoSetTargets(f.h, 2, 2, streams, begin);
   CHECK(same(nvk.run(), {BEGIN, BARRIER, fills(stream.soCounter, 0, 1, 0x24)}) && dev.soTargets[1] == &stream);
   f.table.pfnSoSetTargets(f.h, 2, 2, streams, append); /* It goes on where it is. */
   CHECK(same(nvk.run(), {}));

   View views[2];
   for (View &v : views) {
      v.dev = &dev; v.res = &data; v.type = ViewType::UAV; v.format = DXGI_FORMAT_R32_UINT;
      v.bufferOffset = 0x40; v.bufferRange = 0x80;
      v.counter = {&f.chunk, 0x8010 + 4 * VkDeviceSize(&v - views), 4};
   }
   const D3D11DDI_HUNORDEREDACCESSVIEW both[2] = {{&views[0]}, {&views[1]}};
   const UINT initial[2] = {5, 7}, second[2] = {UINT_MAX, 6};
   CsSetUavs(f.h, 1, 2, both, initial);
   CHECK(same(nvk.run(), {fills(views[0].counter, 0, 1, 5), fills(views[1].counter, 0, 1, 7)}));
   CHECK(dev.computeUav[1] == &views[0] && dev.computeUav[2] == &views[1]);
   CsSetUavs(f.h, 1, 2, both, second);
   CHECK(same(nvk.run(), {fills(views[1].counter, 0, 1, 6, true)}));
   CopyStructureCount11(f.h, {&counts}, 0x18, both[1]);
   CHECK(same(nvk.run(), {moves(counts.slice, 0x18, views[1].counter, 0, 4, true)}) && counts.sliceLastWrite == dev.recordingSeq());
   const UINT values[4] = {9, 1, 2, 3}; /* Only the first one counts. */
   ClearUavUint11(f.h, both[0], values);
   CHECK(same(nvk.run(), {fills(data.slice, 0x40, 0x20, 9)}) && data.sliceLastWrite == dev.recordingSeq());
   CHECK(SUCCEEDED(dev.lost) && dev.stats.nativeCopies == 6 && !dev.stats.otherCopies && !dev.cmd);
}

/* In memory of tgd3d's own a buffer has no VkBuffer until a command of NVK's
 * names it. If it cannot have one, that command is missing and so is whatever
 * depends on it: nothing else is bound in its place, nothing is drawn or
 * dispatched, and the device is lost. An empty slot is no such case. */
struct Late {
   static inline unsigned fails, made, gone, errors; /* 1: there is no VkBuffer, 2: none at this address */
   static inline HRESULT error;
   static void names(Device &dev)
   {
      fails = made = gone = errors = 0;
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { ++errors; error = hr; };
      dev.vk.CreateBuffer = [](VkDevice, const VkBufferCreateInfo *, const VkAllocationCallbacks *, VkBuffer *out) VKAPI_CALL {
         if (fails == 1) return VK_ERROR_OUT_OF_HOST_MEMORY;
         *out = handle<VkBuffer>(0x900 + ++made); return VK_SUCCESS;
      };
      dev.vk.DestroyBuffer = [](VkDevice, VkBuffer buffer, const VkAllocationCallbacks *) VKAPI_CALL { CHECK(buffer); ++gone; };
      dev.vk.Native.place_buffer = [](VkBuffer buffer, uint64_t address) VKAPI_CALL -> VkResult {
         CHECK(buffer && address); return fails == 2 ? VK_ERROR_INVALID_EXTERNAL_HANDLE : VK_SUCCESS;
      };
   }

   Device &dev;
   Chunk chunks[4];
   Resource buffers[4]; /* one in each */
   explicit Late(Device &device) : dev(device)
   {
      for (unsigned i = 0; i < 4; ++i) {
         chunks[i].backing = handle<RuntimeResource *>(0x44); /* that is not NVK's */
         chunks[i].address = UINT64_C(0x4'0000'0000) + 0x10000 * i;
         chunks[i].size = 0x2000;
         buffers[i].dev = &dev; buffers[i].kind = ResKind::Buffer; buffers[i].size = 0x800;
         buffers[i].slice = {&chunks[i], 0x100 * (i + 1), 0x800};
         buffers[i].bind = D3D10_DDI_BIND_CONSTANT_BUFFER | D3D10_DDI_BIND_INDEX_BUFFER | D3D10_DDI_BIND_VERTEX_BUFFER;
      }
   }
   void forget() { for (Chunk &c : chunks) c.buffer = VK_NULL_HANDLE; }
   Named named(unsigned i, VkDeviceSize at, VkDeviceSize size) const { return {chunks[i].buffer, buffers[i].slice.offset + at, size}; }

   /* `record` names those of `chunks` which are in `wanted`, and none of them
    * can have a buffer. Then none of `missing` is recorded, and the device
    * records nothing more. Were it still there, the same would do everything,
    * because nothing has been taken for done. Returns what has been recorded
    * then, and what was before in `before`. */
   template<typename Record>
   Steps without(unsigned why, unsigned wanted, Record record, const Steps &missing, Steps *before = nullptr, int line = __builtin_LINE())
   {
      const auto check = [line](bool good, const char *what) {
         if (good) return;
         std::fprintf(stderr, "%s:%d: %s\n", __FILE__, line, what);
         std::exit(1);
      };
      const uint32_t draws = dev.stats.draws, updates = driver->updates;
      fails = why; errors = gone = 0;
      record();
      const Steps first = driver->run();
      for (const std::string &step : missing)
         check(!std::count(first.begin(), first.end(), step), (step + " in spite of that").c_str());
      check(errors == 1 && error == D3DDDIERR_DEVICEREMOVED && FAILED(dev.lost), "the device is not lost");
      check(gone == (why == 2), "the VkBuffer is not destroyed");
      check(dev.stats.draws == draws, "it counts as a draw");
      check(driver->updates == updates || !std::count(missing.begin(), missing.end(), "CmdBindDescriptorSets"), "a set is filled for it");
      const VertexBufferBindings &vb = dev.emittedVB;
      bool same = dev.emittedIB == driver->indices.buffer && dev.emittedIBOffset == driver->indices.offset;
      for (const auto &s : driver->streams) same &= s.second == Named(vb.buffers[s.first], vb.offsets[s.first], vb.sizes[s.first]);
      check(same, "something is taken for bound");
      for (unsigned i = 0; i < 4; ++i)
         check(!(wanted >> i & 1) || !chunks[i].buffer, "a name which does not exist is kept");
      record();
      check(driver->run().empty() && errors == 1, "something is recorded without a device");
      fails = 0;
      dev.lost = S_OK;
      record();
      for (unsigned i = 0; i < 4; ++i)
         check(!(wanted >> i & 1) || chunks[i].buffer, "it is not named later");
      check(errors == 1, "an error without a cause");
      if (before) *before = first;
      return driver->run();
   }
};

void missing_buffers()
{
   /* Vertices and indices of a draw: in a pass which is ready but for these,
    * with other state to set as well, and when a pass begins. */
   unsigned refused = 0, drawn = 0;
   for (const bool prepared : {false, true}) { /* NVK has nothing left to do, so that Direct3D's calls write its macro. */
      Fixture f(Late::names);
      Driver &nvk = f.nvk;
      Device &dev = f.dev;
      Late late(dev);
      nvk.dynamic[0] = !prepared;
      f.adapter.vk.caps.transformFeedback = true;
      f.programs[3].fits = false;
      f.pixel_shader(&f.ps[2]);
      f.layout.count = 2;
      f.layout.elements[1] = f.layout.elements[0];
      f.layout.elements[0].InputSlot = 1;
      f.layout.elements[1].InputSlot = 3;
      f.table.pfnIaSetInputLayout(f.h, {&f.layout});
      D3D10DDI_DEVICEFUNCS ordinary = {};
      draw_fill_table(&ordinary);
      Resource arguments = f.buffers[0], source = f.buffers[0];
      arguments.misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
      source.soCounter = {&f.chunk, 0x8000, 4};
      source.soVertexStride = 16;
      f.stream(0, &source, 16, 0);
      const auto indices = [&](Resource &b, UINT offset) { f.table.pfnIaSetIndexBuffer(f.h, {&b}, DXGI_FORMAT_R16_UINT, offset); };

      for (unsigned entry = 0; entry < 11; ++entry) {
         const D3D10DDI_DEVICEFUNCS &table = entry < 4 ? f.table : ordinary;
         const bool indexed = entry % 4 == 2 || entry % 4 == 3, calls = prepared && entry < 4;
         const auto record = [&] {
            switch (entry) {
            case 0: case 4: table.pfnDraw(f.h, 3, 0); break;
            case 1: case 5: table.pfnDrawInstanced(f.h, 3, 2, 0, 0); break;
            case 2: case 6: table.pfnDrawIndexed(f.h, 3, 0, 0); break;
            case 3: case 7: table.pfnDrawIndexedInstanced(f.h, 3, 2, 0, 0, 0); break;
            case 8: table.pfnDrawAuto(f.h); break;
            case 9: DrawIndirect11(f.h, {&arguments}, 0); break;
            case 10: DrawIndexedIndirect11(f.h, {&arguments}, 0); break;
            }
         };
         const std::string draws[] = {
            calls ? draw(3) : "CmdDraw", calls ? draw(3, 2) : "CmdDraw", calls ? draw_indexed(3) : "CmdDrawIndexed",
            calls ? draw_indexed(3, 2) : "CmdDrawIndexed", "CmdDraw", "CmdDraw", "CmdDrawIndexed", "CmdDrawIndexed",
            "CmdDrawIndirectByteCountEXT", "CmdDrawIndirect", "CmdDrawIndexedIndirect"};
         for (unsigned way = 0; way < 3; ++way) for (unsigned missing = 0; missing < 8; ++missing) for (const unsigned why : {1, 2}) {
            /* All of it is there, in other places than next. */
            Late::fails = Late::errors = 0;
            f.stream(1, &f.buffers[1], 12, 0);
            f.stream(3, &f.buffers[1], 16, 0x10);
            indices(f.buffers[1], 0x20);
            f.table.pfnDrawIndexed(f.h, 3, 0, 0);
            CHECK(f.ordinary() && dev.passReady && !dev.dirty && !Late::errors);
            nvk.run();

            late.forget();
            f.stream(1, missing & 1 ? &late.buffers[0] : &f.buffers[2], 12, 0x40);
            f.stream(3, missing & 2 ? &late.buffers[1] : &f.buffers[2], 16, 0x80);
            if (missing & 4) indices(late.buffers[2], 0x60);
            if (way == 1) {
               f.table.pfnIaSetTopology(f.h, dev.topology == D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST ?
                  D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            } else if (way == 2) {
               CHECK(same(f.ends(), {"CmdEndRendering"}));
            }
            const bool indexed_draw = indexed || entry == 10;
            const unsigned wanted = missing & (indexed_draw ? 7 : 3);
            Steps steps, before;
            if (wanted) {
               Steps none = {draws[entry]};
               if (wanted & 3) none.push_back("CmdBindVertexBuffers2");
               if (wanted & 4) none.push_back("CmdBindIndexBuffer");
               steps = late.without(why, wanted, record, none, &before);
               CHECK(way ? contains(before, "CmdBeginRendering") == (way == 2) : before.empty());
               ++refused;
            } else {
               Late::fails = why; /* Nobody asks for one which this draw does not read. */
               const unsigned made = Late::made;
               record();
               steps = nvk.run();
               CHECK(Late::made == made && !Late::errors && !late.chunks[2].buffer);
               ++drawn;
            }
            const Steps all = before + steps; /* What is there may be bound before something is not. */
            CHECK(steps.back() == draws[entry] && contains(all, "CmdBindVertexBuffers2") && nvk.rendering);
            CHECK(contains(all, "CmdBindIndexBuffer") == (indexed_draw && (missing & 4)));
            CHECK(nvk.streams[1] == (missing & 1 ? late.named(0, 0x40, 0x7c0) : Named(f.chunk.buffer, 0x3040, 0xfc0)));
            CHECK(nvk.streams[3] == (missing & 2 ? late.named(1, 0x80, 0x780) : Named(f.chunk.buffer, 0x3080, 0xf80)));
            if (indexed_draw) CHECK(nvk.indices == (missing & 4 ? late.named(2, 0x60, VK_WHOLE_SIZE) : Named(f.chunk.buffer, 0x2020, VK_WHOLE_SIZE)));
         }
         /* No buffer, or none behind the offset. */
         late.forget();
         for (unsigned way = 0; way < 2; ++way) {
            Late::fails = 1;
            Late::errors = 0;
            f.stream(1, nullptr, 12, 0x40);
            f.stream(3, &late.buffers[1], 16, 0x800);
            if (way) f.ends();
            record();
            const Steps steps = nvk.run();
            CHECK(steps.back() == draws[entry] && contains(steps, "CmdBindVertexBuffers2") == !way);
            CHECK(nvk.streams[1] == Named() && nvk.streams[3] == Named() && !late.chunks[1].buffer && !Late::errors);
         }
      }
      Late::fails = 0;
   }
   CHECK(refused == 2 * 3 * 2 * (6 * 6 + 5 * 7) && drawn == 2 * 3 * 2 * (6 * 2 + 5 * 1));

   /* What a pixel shader counts in, or the same with nothing to count in. */
   {
      Fixture f([](Device &dev) {
         Late::names(dev);
         dev.adapter->vk.caps.graphicsUavSlots = 4;
         dev.adapter->vk.caps.graphicsUavStages = VK_SHADER_STAGE_FRAGMENT_BIT;
      });
      Driver &nvk = f.nvk;
      Late late(f.dev);
      const uint32_t binding = graphics_uav_binding(STAGE_PS, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
      Shader counts;
      f.program(counts, STAGE_PS, 2, 0);
      counts.uavMask = 1 << 1;
      counts.bindings = {{binding, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0}};
      counts.srvs_known();
      f.pixel_shader(&counts);
      View view;
      view.dev = &f.dev; view.res = &f.buffers[2]; view.type = ViewType::UAV;
      const auto record = [&] { f.table.pfnDraw(f.h, 3, 0); };
      for (const unsigned why : {1, 2}) {
         late.forget();
         view.counter = {&late.chunks[0], 0x40, 4};
         f.dev.graphicsUav[1] = &view;
         f.dev.dirty |= DIRTY_GRAPHICS_UAVS;
         const Steps steps = late.without(why, 1, record, {"CmdBindDescriptorSets", "CmdDraw"});
         CHECK(contains(steps, "CmdBindDescriptorSets") && steps.back() == "CmdDraw" && nvk.counters[binding] == Named(late.chunks[0].buffer, 0x40, 4));
         late.forget();
         for (View *none : {&view, static_cast<View *>(nullptr)}) {
            const uint32_t updates = nvk.updates;
            view.counter = {};
            f.dev.graphicsUav[1] = none;
            f.dev.dirty |= DIRTY_GRAPHICS_UAVS;
            Late::fails = why;
            record();
            CHECK(nvk.run().back() == "CmdDraw" && nvk.updates == updates + 1 && nvk.counters[binding] == Named() && SUCCEEDED(f.dev.lost));
         }
         Late::fails = 0;
      }
   }

   /* The same and constants for a dispatch, which may have its size in a buffer. */
   {
      Fixture f(Late::names);
      Driver &nvk = f.nvk;
      Device &dev = f.dev;
      Late late(dev);
      auto &caps = f.adapter.vk.caps;
      caps.compute = true;
      std::fill_n(caps.maxWorkgroups, 3, 100u);
      Shader cs;
      cs.dev = &dev; cs.stage = STAGE_CS;
      cs.variants.push_back({0, handle<VkShaderEXT>(0x77)});
      cs.bindings = {{5, 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0}, {6, 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0},
                     {7, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0}};
      StageBindings &stage = dev.stage[STAGE_CS];
      stage.shader = &cs;
      View view;
      view.dev = &dev; view.res = &f.buffers[2]; view.type = ViewType::UAV;
      late.buffers[3].misc = D3D11_DDI_RESOURCE_MISC_DRAWINDIRECT_ARGS;
      TestQuery statistics(f, D3D11DDI_QUERY_PIPELINESTATS);
      statistics.begin();
      for (const bool indirect : {false, true}) {
         const std::string dispatch = indirect ? "CmdDispatchIndirect" : "CmdDispatch";
         const auto record = [&] {
            if (indirect) DispatchIndirect11(f.h, {&late.buffers[3]}, 0);
            else Dispatch11(f.h, 1, 2, 3);
         };
         for (unsigned missing = 1; missing < (indirect ? 16 : 8); ++missing) for (const unsigned why : {1, 2}) {
            late.forget();
            const auto constants = [&](unsigned slot, Resource &b) { stage.cb[slot] = &b; stage.cbOffset[slot] = 0x100; stage.cbBytes[slot] = 0x200; };
            constants(2, missing & 1 ? late.buffers[0] : f.buffers[1]);
            constants(3, missing & 2 ? late.buffers[1] : f.buffers[1]);
            view.counter = {missing & 4 ? &late.chunks[2] : &f.chunk, 0x40, 4};
            dev.computeUav[1] = &view;
            if (indirect && !(missing & 8)) late.chunks[3].buffer = handle<VkBuffer>(0x800);
            /* What is there can be bound before it turns out that there are no arguments. */
            const bool sets = missing & 7;
            const Steps steps = late.without(why, missing, record, sets ?
               Steps{"CmdBindDescriptorSets", "CmdBindShadersEXT", "CmdBeginQuery", "CmdEndQuery", dispatch} : Steps{"CmdBeginQuery", "CmdEndQuery", dispatch});
            CHECK(contains(steps, "CmdBindDescriptorSets") && contains(steps, "CmdBindShadersEXT") && contains(steps, dispatch));
            CHECK(nvk.uniforms[5] == (missing & 1 ? late.named(0, 0x100, 0x200) : Named(f.chunk.buffer, 0x2100, 0x200)));
            CHECK(nvk.uniforms[6] == (missing & 2 ? late.named(1, 0x100, 0x200) : Named(f.chunk.buffer, 0x2100, 0x200)));
            CHECK(nvk.counters[7] == Named(missing & 4 ? late.chunks[2].buffer : f.chunk.buffer, 0x40, 4));
         }
         late.forget();
         late.chunks[3].buffer = handle<VkBuffer>(0x800);
         for (unsigned empty = 0; empty < 4; ++empty) { /* No buffer, nothing behind the offset, no bytes of it; no counter, no view. */
            Late::fails = 1;
            stage.cb[2] = empty ? &late.buffers[0] : nullptr;
            stage.cbOffset[2] = empty == 1 ? 0x800 : 0;
            stage.cbBytes[2] = empty == 2 ? 0 : 0x200;
            if (empty == 3) stage.cb[2] = nullptr;
            stage.cb[3] = nullptr;
            view.counter = {};
            dev.computeUav[1] = empty & 1 ? &view : nullptr;
            const uint32_t updates = nvk.updates;
            record();
            CHECK(contains(nvk.run(), dispatch) && nvk.updates == updates + 1 && SUCCEEDED(dev.lost) && !late.chunks[0].buffer);
            CHECK(nvk.uniforms[5] == Named() && nvk.uniforms[6] == Named() && nvk.counters[7] == Named());
         }
         Late::fails = 0;
      }
      statistics.end();
      dev.stage[STAGE_CS] = {};
   }

   /* Constants in a descriptor set, as with other drivers. */
   {
      Fixture f([](Device &dev) {
         dev.vk.Binding = {}; dev.vk.Gm20bDraw = {}; dev.vk.Native = {};
         Late::names(dev);
      });
      Driver &nvk = f.nvk;
      Late late(f.dev);
      const auto record = [&] { f.table.pfnDraw(f.h, 3, 0); };
      const uint32_t binding = STAGE_PS * D3D_CB_SLOTS + 3, other = 13;
      for (const unsigned missing : {1, 2, 3}) for (const unsigned why : {1, 2}) {
         late.forget();
         f.constants(STAGE_VS, 13, missing & 1 ? &late.buffers[0] : &f.buffers[1]);
         f.constants(STAGE_PS, 3, missing & 2 ? &late.buffers[1] : &f.buffers[1]);
         const Steps steps = late.without(why, missing, record, {"CmdBindDescriptorSets", "CmdDraw"});
         CHECK(contains(steps, "CmdBindDescriptorSets") && steps.back() == "CmdDraw");
         CHECK(nvk.uniforms[other] == (missing & 1 ? late.named(0, 0, 0x800) : Named(f.chunk.buffer, 0x2000, 0x1000)));
         CHECK(nvk.uniforms[binding] == (missing & 2 ? late.named(1, 0, 0x800) : Named(f.chunk.buffer, 0x2000, 0x1000)));
         f.constants(STAGE_VS, 13, nullptr);
         f.constants(STAGE_PS, 3, nullptr);
         Late::fails = why;
         CHECK(f.draws().back() == "CmdDraw" && nvk.uniforms[other] == Named() && nvk.uniforms[binding] == Named() && SUCCEEDED(f.dev.lost));
         Late::fails = 0;
      }
   }
}

/* What goes wrong elsewhere stays an error, and does no harm here. */
void failures()
{
   if (own_memory) {
      static unsigned submitted;
      submitted = 0;
      constexpr auto count = [](Device &dev) {
         dev.vk.QueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) VKAPI_CALL { ++submitted; return VK_SUCCESS; };
      };
      /* What NVK does for the submission can fail. */
      for (const bool begins : {true, false}) {
         Fixture f(count);
         if (begins)
            f.dev.vk.BeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo *) VKAPI_CALL { return VK_ERROR_OUT_OF_HOST_MEMORY; };
         else
            f.dev.vk.EndCommandBuffer = [](VkCommandBuffer) VKAPI_CALL { return VK_ERROR_OUT_OF_HOST_MEMORY; };
         CHECK(f.draws().back() == draw(3) && f.native() && SUCCEEDED(f.dev.lost));
         CHECK(FAILED(flush(&f.dev, false)) && FAILED(f.dev.lost) && !submitted && !f.dev.native.next && !f.dev.gmWriter.cursor);
         f.table.pfnDraw(f.h, 3, 0);
         CHECK(!f.dev.native.next && FAILED(flush(&f.dev, false)) && !submitted);
      }
      /* There may be no memory for more, in a pass or between two. */
      for (const bool between : {false, true}) {
         const Length length(700);
         Fixture f(count);
         f.draws();
         if (between) f.ends();
         program_fail_new_after(0);
         for (unsigned i = 0; i < 200 && SUCCEEDED(f.dev.lost); ++i) {
            CHECK(f.piece() == 0);
            if (between) native_words(&f.dev, NOTHING, NOTHING, NOTHING, NOTHING);
            else f.table.pfnDraw(f.h, 3, i);
         }
         program_fail_new_after(-1);
         CHECK(f.dev.lost == D3DDDIERR_DEVICEREMOVED && f.piece() == 0 && f.place() <= 8);
         f.table.pfnDraw(f.h, 3, 0);
         CHECK(FAILED(flush(&f.dev, false)) && !submitted && !f.dev.cmd);
      }
   } else {
      Fixture f; /* NVK is out of memory: it goes on in memory which nobody looks at. */
      f.draws();
      f.nvk.result = VK_ERROR_OUT_OF_HOST_MEMORY;
      CHECK(same(f.draws(), {draw(3)}) && f.native() && f.ends().empty());
      CHECK(f.draws().back() == "CmdDraw" && f.ordinary() && FAILED(flush(&f.dev, false)) && FAILED(f.dev.lost) && !f.dev.native.next);
   }
   {
      Fixture f; /* A shader which cannot be used draws nothing. */
      Shader broken;
      broken.dev = &f.dev; broken.stage = STAGE_PS; broken.error = E_NOTIMPL;
      f.draws();
      f.pixel_shader(&broken);
      f.table.pfnDraw(f.h, 3, 0);
      for (const std::string &step : f.nvk.run()) CHECK(step != draw(3) && step != "CmdDraw");
      f.pixel_shader(&f.ps[0]);
      CHECK(f.draws().back() == draw(3));
   }
   /* Somebody else has written where the words from here go, or these have gone
    * too far. None of them is executed, and what NVK has stays as it is. */
   for (const bool too_far : {false, true}) {
      if (own_memory && !too_far) /* There is nobody else. */
         continue;
      static unsigned submitted;
      submitted = 0;
      Fixture f([](Device &dev) {
         dev.vk.QueueSubmit2 = [](VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence) VKAPI_CALL { ++submitted; return VK_SUCCESS; };
      });
      f.draws();
      CHECK(SUCCEEDED(flush(&f.dev, false)) && submitted == 1);
      f.table.pfnDraw(f.h, 3, 0);
      f.nvk.last = f.nvk.cursor;
      if (too_far)
         f.dev.native.end = f.dev.native.next - 1;
      else
         f.nvk.limit = ++f.nvk.cursor;
      const uint32_t *const cursor = f.nvk.cursor, *const limit = f.nvk.limit, *const last = f.nvk.last, *const own = f.dev.commands.next;
      end_rendering(&f.dev);
      CHECK(f.dev.lost == D3DDDIERR_DEVICEREMOVED && !f.dev.native.next && !f.dev.native.end && f.dev.commands.next == own);
      CHECK(f.nvk.cursor == cursor && f.nvk.limit == limit && f.nvk.last == last);
      f.table.pfnDraw(f.h, 3, 0);
      CHECK(f.nvk.cursor == cursor && FAILED(flush(&f.dev, false)) && submitted == 1);
   }
}
}

void native_contracts()
{
   ordinary_passes();
   for (const bool own : {false, true}) {
      own_memory = own;
      availability();
      passes();
      feedback();
      refusals();
      state();
      shaders();
      constants();
      handles();
      vertices();
      clears();
      rectangles();
      blits();
      levels();
      levels_without_memory();
      state_after_blits();
      refused_blits();
      queries();
      room();
      last_words();
      reservations();
      batches();
      copies();
      missing_buffers();
      failures();
   }
   command_memory();
   own_recordings();
   copies_by_nvk();
   counters();
   own_memory = false;
   std::puts("PASS: passes recorded without NVK: when, what is left out, who has the 3D engine and the memory, refused draws, shaders found "
             "unfit late, constants, handles, vertices, clears, queries, draws of one word, macros in NVK's passes, buffers which NVK cannot name "
             "and errors, with their "
             "words in NVK's memory and in that of tgd3d; what goes to NVK from there, in which order and when; copies and fills, what "
             "they wait for and what waits for them; blits and levels of a texture as draws, the state behind them, and which are NVK's "
             "(CPU control)");
}
