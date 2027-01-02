/* SPDX-License-Identifier: MIT
 *
 * Does the GPU see what Direct3D 9 asked for?
 *
 * Usage: tgd3d-stream-check9 <libvulkan_nouveau.so> <log> [seeds] [operations]
 *                            [with-worker] [with-removal[:N]] [with-shortage[:N]]
 *                            [from-shortage:NUMBER] [bind:N|constant:N|state:N]
 *
 * Runs randomized but reproducible Direct3D 9 workloads through the device
 * function table of the shipped tgd3d sources and the NVK build of the same
 * tree. The program keeps its own copy of everything it gives to the driver.
 * The command streams go through the KMD's admission code and a model of the
 * GPU front end, either when they are submitted or as late as their fences
 * allow, and at every draw the check compares with that copy
 *
 *  - every attribute of every vertex, followed through index buffer, base
 *    vertex, stream bindings and instance divisors as the hardware would,
 *  - the constants which the shaders read,
 *  - the texels of every texture they sample and where the draw renders to.
 *
 * Vertex and index buffers are written with every kind of lock while the GPU
 * still works. The program keeps the promise of D3DLOCK_NOOVERWRITE and not
 * more: only what draws really referred to since the last lock without it
 * stays as it is. After D3DLOCK_DISCARD it counts on nothing but what it has
 * written since. Buffers which were made for that may stay locked while the
 * program draws from them and writes more.
 *
 * The driver can let calls wait in a queue, for a thread of its own. That is
 * so `with-worker`. What a draw should find is always written down when the
 * application makes it, and compared with the state of the driver when that
 * gets to it. The log has to be the same as without. In some phases the
 * program does only what a queue has not to be emptied for.
 *
 * With removal the GPU goes away in the middle of the same workload first, and
 * with shortage the memory, as in the check for Direct3D 11.
 *
 * A pixel shader may follow its vertex shader as it was created or as a version
 * for that vertex shader. The check finds out whether the first is allowed and
 * whether NVK makes the same machine code of both.
 *
 * What the driver derives, like generated shaders and their constants, sampler
 * headers and the state of the 3D engine, goes to <log>; it has to be the same
 * for two trees which should behave alike, and for the second run of every
 * seed with a flush before each draw (<log>.flushed). Where vertices and
 * indices are read from may differ and is not logged. Lines starting with '~'
 * may legitimately change with the compiler.
 */
#include "host_d3d9.h"
#include "host_stream.h"

#include "tgd3d_legacy9.h"
#include "tgd3d_trace.h"

#include "ir/passes/ir_pass_lower_io.h"

#include <algorithm>
#include <array>
#include <map>
#include <utility>

using namespace host;
using namespace tgd3d;

namespace {

/* ------------------------------------------------------------------ */
/* What the application has                                             */

using Store = std::vector<uint8_t>;

struct BufferRef {
   HANDLE handle = nullptr;
   Store data;
   UINT index_size = 0;
   UINT valid = 0;            /* bytes from the beginning which the application knows */
   bool dynamic = false;
   bool drawn_locked = false; /* made for draws while it is locked */
   /* What draws have referred to since the last lock without a promise. */
   std::vector<std::pair<UINT, UINT>> referred;
   bool refers(UINT first, UINT end) const
   {
      for (const auto &r : referred)
         if (first < r.second && r.first < end) return true;
      return false;
   }
};
using Levels = std::vector<std::shared_ptr<const Level>>;
struct TextureRef {
   HANDLE handle = nullptr;
   bool target = false;
   bool alpha = true;
   Levels levels;
};
struct ShaderRef { HANDLE handle = nullptr; Shader9Desc desc; std::shared_ptr<const std::vector<UINT>> code; };
struct DeclarationRef {
   std::vector<D3DDDIVERTEXELEMENT> elements;
   HANDLE handle = nullptr;
   bool transformed = false;
   UINT extent[3] = {};     /* bytes of a vertex in each stream */
   int instanced = -1;      /* this stream steps with the instance */
};
struct TargetRef {
   HANDLE handle = nullptr;
   TextureRef *texture = nullptr;
   UINT width = 0, height = 0;
   bool alpha = false;
   SurfaceHistory history;
};

/* The first of each two are those of the vertex shader. */
struct Registers {
   std::array<std::array<uint32_t, 4>, 256> floats[2] = {};
   std::array<uint32_t, 4> integer = {};
   uint32_t boolean = 0;
};

struct State : Registers {
   struct { BufferRef *buffer = nullptr; UINT offset = 0, stride = 0; } stream[3];
   BufferRef *indices = nullptr;
   DeclarationRef *declaration = nullptr;
   ShaderRef *vertex = nullptr, *pixel = nullptr;
   TextureRef *texture[16] = {};
   TargetRef *target = nullptr;
   bool depth = false, scissored = false;
   RECT viewport = {}, scissor = {};
   UINT instances = 1, divisor = 0;
   UINT rates[2] = {1, 1}; /* as last given to SetStreamSourceFreq */
};

/* What Direct3D has when the application draws. By the time the driver gets
 * to the call much of that may have changed. */
struct Drawn {
   struct Element : D3DDDIVERTEXELEMENT {
      Store data;             /* of every vertex as drawn, or of every instance */
   };
   unsigned number = 0, count = 0, instances = 1;
   int instanced = -1;        /* the stream which goes on once for some instances */
   UINT strides[3] = {};
   std::vector<Element> elements;
   ShaderRef shader[2];       /* without a handle: the driver makes one */
   Registers registers;
   struct { HANDLE handle = nullptr; Levels levels; } texture[16];
   HANDLE target = nullptr, depth = nullptr;
   UINT width = 0, height = 0;
   SurfaceHistory history, depth_history; /* of the two */
};

/* ------------------------------------------------------------------ */
/* What one draw should find                                            */

struct ExpectAttribute {
   static constexpr unsigned synthetic = ~0u;
   unsigned location = 0, bytes = 0, stream = synthetic, stride = 0;
   bool empty = false;      /* the declaration does not have it */
   bool instance = false;
   Store data;              /* of every vertex as drawn, or of every instance */
};
struct ExpectConstants {
   unsigned slot = 0, first = 0;    /* byte offset */
   std::vector<uint32_t> values;    /* empty: write down what is there */
   unsigned bytes = 0;
};
struct ExpectTexture { unsigned sampler; uint64_t address; Levels levels; bool astray; };
struct ExpectStage {
   bool present = false;
   nvk_probe_shader shader = {};
   uint32_t identity = 0;
   std::vector<ExpectConstants> constants;
   std::vector<ExpectTexture> textures;
};
struct ExpectDraw {
   unsigned number = 0, count = 0, instances = 1;
   std::vector<ExpectAttribute> attributes;
   unsigned uploadStride[3] = {};
   ExpectStage stage[STAGE_PS + 1];
   uint64_t target = 0, depth = 0;
   UINT width = 0, height = 0;
   SurfaceHistory history, depth_history;
   bool astray = false; /* see Device9::astray() */
};

uint32_t hash(const void *data, size_t bytes)
{
   uint32_t h = 2166136261u;
   for (const auto *p = static_cast<const uint8_t *>(data), *end = p + bytes; p < end; p++) h = (h ^ *p) * 16777619u;
   return h;
}

/* One more than the highest float register which Shader Model 2 or 3 code
 * reads, all of them if one is addressed relatively. */
unsigned registers_read(const std::vector<uint32_t> &code, unsigned limit)
{
   std::vector<bool> defined(limit);
   unsigned high = 0;
   for (size_t at = 1; at < code.size() && (code[at] & 0xffff) != 0xffff;) {
      const uint32_t op = code[at] & 0xffff;
      if (op == 0xfffe) { at += 1 + (code[at] >> 16 & 0x7fff); continue; }
      const unsigned length = code[at] >> 24 & 15;
      if (op == 81 /* def */) defined[code[at + 1] & 0x7ff] = true;
      else if (op != 31 /* dcl */ && op != 47 && op != 48 /* defb, defi */) {
         for (unsigned i = 1; i <= length; i++) {
            const uint32_t token = code[at + i];
            const unsigned type = (token >> 28 & 7) | (token >> 8 & 0x18), number = token & 0x7ff;
            if (type != 2) continue;
            if (token & 0x2000) return limit;
            if (!defined[number]) high = std::max(high, number + 1);
         }
      }
      at += 1 + length;
   }
   return high;
}

const unsigned stage_slot[] = {1, 4, 5}; /* hardware pipeline slot of STAGE_VS, GS, PS */
const char *const stage_name[] = {"vs", "gs", "ps"};

class Check9 : public StreamCheck {
public:
   Check9(const char *log_path, StreamFault fault) : StreamCheck(log_path, fault)
   {
      trace_seen = [this](unsigned number, const void *data, size_t bytes) { traced(number, data, bytes); };
   }
   ~Check9() override { trace_seen = nullptr; }
   void run(host::Adapter &adapter, unsigned seed, unsigned operations) override;
   void report() const override;

private:
   void pass(host::Adapter &adapter, unsigned seed, unsigned operations);
   void work(unsigned seed, unsigned operations);
   void afterwards();
   void flush()
   {
      if (!d3d_->queued()) fill_piece(state(), 0);
      d3d_->flush();
   }
   bool told() const override { return d3d_ && d3d_->removed(); }
   bool passing_on() const override { return Device9::passing_on; }
   bool denied() const override { return d3d_ && d3d_->denied(); }
   const Device *driver() const override { return d3d_ ? state() : nullptr; }

   /* Observation */
   void draw_seen(const StreamDraw &d) override;
   void clear_seen(uint32_t value) override;
   /* The driver chooses where a draw finds its vertices and indices, and
    * Direct3D 9 shaders cannot see their numbers. */
   bool comparable(uint32_t method) const override
   {
      // A flush can make the original storage available instead of an
      // upload of only the attributes used. Check stride with the data.
      const uint32_t base = NVB197_SET_VERTEX_STREAM_A_FORMAT(0);
      const uint32_t step = NVB197_SET_VERTEX_STREAM_A_FORMAT(1) - base;
      if (method >= base && method <= NVB197_SET_VERTEX_STREAM_A_FORMAT(31) && (method - base) % step == 0)
         return false;
      return method != NVB197_SET_VERTEX_ID_BASE && method != NVB197_SET_GLOBAL_BASE_VERTEX_INDEX &&
             method != NVB197_SET_INDEX_BUFFER_E && method != NVB197_SET_INDEX_BUFFER_F;
   }
   void check_attribute(const StreamDraw &d, const ExpectAttribute &a, uint32_t &streams);
   void check_stage(const ExpectStage &e, unsigned stage);

   /* Objects */
   uint32_t word()
   {
      const uint32_t n = ++serial_;
      return (n << 12) | (n & 0xfff);
   }
   void fill(Store &data, UINT first, UINT bytes, UINT index_size);
   std::unique_ptr<BufferRef> new_buffer(UINT index_size);
   std::unique_ptr<TextureRef> new_texture(bool target);
   std::unique_ptr<TextureRef> new_picture(bool alpha);
   void paint(TextureRef &picture, UINT x, UINT y, UINT width, UINT height);
   std::unique_ptr<ShaderRef> new_shader(bool pixel);
   std::unique_ptr<DeclarationRef> new_declaration(unsigned kind);
   void create();
   void replace();
   void destroy();
   void forget();

   /* Workload */
   void step();
   void write(BufferRef &b);
   void release();
   void write_texture(TextureRef &t);
   void stretch();
   void bind_stream(unsigned slot);
   void bind_declaration();
   void bind_shaders();
   void bind_texture();
   void bind_target();
   void clear();
   void set_constants();
   void set_state();
   void set_stage();
   void query();
   void present();
   void traced(unsigned number, const void *data, size_t bytes);
   void draw();
   void series();
   void pieces();
   void draw_buffers(D3DPRIMITIVETYPE type, UINT primitives, UINT count);
   /* One which nothing allows to read: behind the buffer, or behind what the
    * vertex shader of the last draw reads of it. */
   enum Reach { Beyond, Readable };
   void refused(const D3DDDIARG_DRAWINDEXEDPRIMITIVE &good, uint32_t low, uint32_t high, UINT count, Reach reach);
   void refused(const D3DDDIARG_DRAWPRIMITIVE &good, Reach reach);
   UINT limit(Reach reach);
   void draw_user(D3DPRIMITIVETYPE type, UINT primitives, UINT count);
   using Source = std::array<const uint8_t *, 3>;
   std::shared_ptr<const Drawn> drawn(UINT count, const std::vector<uint32_t> &vertices, const Source &streams,
                                      const UINT (&strides)[3]);
   void expect(const Drawn &d);
   /* The driver was asked for a draw, and has or will have an answer to that. */
   void answered(HRESULT hr, HRESULT expected, const char *what, unsigned kind = 0);
   uint32_t pixel_identity(const Shader &pixel, const Shader &vertex);
   std::vector<uint8_t> machine_code(const Shader &shader);
   UINT available() const;
   Device *state() const { return d3d_->driver()->slot.state; }
   static uint64_t address(HANDLE surface)
   {
      return nvk_probe_image_address(R(static_cast<legacy9::Surface *>(surface)->resource())->storage.image);
   }

   struct {
      uint64_t draws, vertices, attributes, constants, promoted, unread, textures, samplers, indexed, user, moved, promises,
         discards, instanced, fixed, refused, queries, created, linked, compared, locked, by_others, presents, later, clears, parts,
         stretches, conversions;
   } seen = {};

   Device9 *d3d_ = nullptr;
   State now_;
   uint32_t serial_ = 0, extents_ = 0;
   unsigned calm_ = 0;       /* so many draws still to come of such a phase */
   bool again_ = false;      /* draws the next piece of the same buffers */
   int64_t base_ = 0;        /* added to the last indices */
   D3DPRIMITIVETYPE type_ = D3DPT_TRIANGLELIST;
   bool traces_ = false;     /* somebody listens to the events of the driver */
   unsigned emptied_ = 0;    /* times that one has told what a Present had to do before */
   /* What the driver has drawn, in the order of the calls which it gets. One
    * that waits in its queue may fail for want of memory there, and the
    * application only hears of that later. */
   struct Made { uint64_t draws, vertices; } made_ = {};
   std::deque<ExpectDraw> expected_;
   bool whole_ = false;      /* is there everything that the operations use? */
   std::vector<std::unique_ptr<BufferRef>> vertices_, indices_;
   std::vector<std::unique_ptr<TextureRef>> textures_;
   std::vector<std::unique_ptr<ShaderRef>> shaders_[2];
   std::map<std::vector<uint8_t>, uint32_t> follows_; /* pixel shaders drawn as created */
   std::vector<std::unique_ptr<DeclarationRef>> declarations_;
   std::vector<std::unique_ptr<TargetRef>> targets_;
   HANDLE depth_ = nullptr;
   SurfaceHistory depth_history_;
   struct QueryRef {
      HANDLE handle = nullptr;
      bool active = false, ended = false;
      std::shared_ptr<std::array<Made, 2>> at; /* its Begin and its End */
   };
   void issue(QueryRef &q, bool begin);
   bool look_at(const QueryRef &q);
   std::vector<QueryRef> queries_;
   /* A lock which the application keeps for some time. */
   struct { BufferRef *buffer; uint8_t *mapped; UINT first, bytes; bool writes; } held_ = {};
};

enum : UINT { DEPTH_WIDTH = 200, DEPTH_HEIGHT = 200 };

/* ------------------------------------------------------------------ */
/* Observation                                                          */

void
Check9::clear_seen(uint32_t v)
{
   const bool all = clears_all(v);
   if (all) log("clear %x\n", v);
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, R_ENABLE))
      write_surface(model_->address3d(NVB197_SET_COLOR_TARGET_A(NVVAL_GET(v, NVB197, CLEAR_SURFACE, MRT_SELECT))), "a clear");
   if (all) state_seen(nullptr, v);
   (all ? seen.clears : seen.parts)++;
}

/* Follows one attribute of all vertices the way the vertex fetch unit does. */
void
Check9::check_attribute(const StreamDraw &d, const ExpectAttribute &a, uint32_t &streams)
{
   const uint32_t attribute = reg(NVB197_SET_VERTEX_ATTRIBUTE_A(a.location));
   const unsigned stream = NVVAL_GET(attribute, NVB197, SET_VERTEX_ATTRIBUTE_A, STREAM);
   const unsigned offset = NVVAL_GET(attribute, NVB197, SET_VERTEX_ATTRIBUTE_A, OFFSET);
   const uint32_t format = reg(NVB197_SET_VERTEX_STREAM_A_FORMAT(stream));
   const unsigned stride = NVVAL_GET(format, NVB197, SET_VERTEX_STREAM_A_FORMAT, STRIDE);
   const bool enabled = NVVAL_GET(format, NVB197, SET_VERTEX_STREAM_A_FORMAT, ENABLE) &&
                        !NVVAL_GET(attribute, NVB197, SET_VERTEX_ATTRIBUTE_A, SOURCE);
   const uint64_t begin = model_->address3d(NVB197_SET_VERTEX_STREAM_A_LOCATION_A(stream));
   const uint64_t limit = model_->address3d(NVB197_SET_VERTEX_STREAM_LIMIT_A_A(stream));
   seen.attributes++;
   if (a.empty) {
      if (enabled && limit >= begin && begin > 0xffff)
         error("attribute %u reads %" PRIx64 "..%" PRIx64 ", but the declaration does not have it", a.location, begin, limit);
      return;
   }
   if (!enabled || limit < begin) {
      error("attribute %u: stream %u is off", a.location, stream);
      return;
   }
   const uint64_t size = limit + 1 - begin;
   // A synthesized white diffuse color is a single constant vertex.
   const unsigned upload = a.stream == ExpectAttribute::synthetic ? 0 : expected_.front().uploadStride[a.stream];
   if (stride != a.stride && stride != upload) {
      error("attribute %u: stride %u, expected original %u or uploaded %u", a.location, stride, a.stride, upload);
      return;
   }
   streams |= 1u << stream;
   const bool instanced = reg(NVB197_SET_VERTEX_STREAM_INSTANCE_A(stream)) != 0;
   const uint32_t divisor = reg(NVB197_SET_VERTEX_STREAM_A_FREQUENCY(stream));
   if (a.instance != instanced || (instanced && !divisor)) {
      error("attribute %u steps by %s with frequency %u", a.location, instanced ? "instance" : "vertex", divisor);
      return;
   }
   const unsigned records = a.data.size() / a.bytes;
   const uint8_t *indices = nullptr;
   const unsigned index_size = reg(NVB197_SET_INDEX_BUFFER_E) == NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_FOUR_BYTES ? 4 : 2;
   if (d.indexed && !a.instance) {
      const uint64_t first = model_->address3d(NVB197_SET_INDEX_BUFFER_A) + uint64_t(d.first) * index_size;
      const uint64_t bytes = uint64_t(d.count) * index_size;
      if (first + bytes - 1 > model_->address3d(NVB197_SET_INDEX_BUFFER_C)) {
         error("the draw reads beyond its index buffer");
         return;
      }
      indices = static_cast<const uint8_t *>(nvk_stream_map(first, bytes));
      if (!indices) {
         error("the index buffer at %" PRIx64 " is not mapped", first);
         return;
      }
   }
   const auto vertex_of = [&](unsigned k) -> uint32_t {
      if (a.instance) return reg(NVB197_SET_GLOBAL_BASE_INSTANCE_INDEX) + k / divisor;
      if (!indices) return d.first + k;
      uint32_t index = 0;
      memcpy(&index, indices + k * index_size, index_size);
      return index + reg(NVB197_SET_GLOBAL_BASE_VERTEX_INDEX);
   };
   uint32_t low = UINT32_MAX, high = 0;
   for (unsigned k = 0; k < records; k++) {
      const uint32_t v = vertex_of(k);
      low = std::min(low, v);
      high = std::max(high, v);
   }
   const uint64_t last = uint64_t(high) * stride + offset + a.bytes;
   if (last > size) {
      error("attribute %u of vertex %u ends at byte %" PRIu64 " of a stream of %" PRIu64, a.location, high, last, size);
      return;
   }
   const uint64_t base = uint64_t(low) * stride + offset;
   const auto *data = static_cast<const uint8_t *>(nvk_stream_map(begin + base, last - base));
   if (!data) {
      error("attribute %u: %" PRIx64 " is not mapped", a.location, begin + base);
      return;
   }
   for (unsigned k = 0; k < records; k++) {
      const uint32_t v = vertex_of(k);
      const uint8_t *gpu = data + uint64_t(v - low) * stride, *want = &a.data[k * a.bytes];
      if (!memcmp(gpu, want, a.bytes)) continue;
      uint32_t is, should;
      memcpy(&is, gpu, 4);
      memcpy(&should, want, 4);
      error("attribute %u of %s %u of %u, element %u of stream %u, starts with %08x; Direct3D has %08x", a.location,
            a.instance ? "instance" : "vertex", k, records, v, stream, is, should);
      return;
   }
   read_linear(begin + base, last - base, "a vertex stream");
   seen.vertices += records;
}

void
Check9::check_stage(const ExpectStage &e, unsigned s)
{
   const Device *dev = state();
   char what[64];
   if (reg(NVB197_SET_PIPELINE_PROGRAM(stage_slot[s])) != e.shader.program)
      error("%s is not the one bound", stage_name[s]);
   if (reg(NVB197_SET_PIPELINE_REGISTER_COUNT(stage_slot[s])) != e.shader.registers)
      error("%s does not have %u registers", stage_name[s], e.shader.registers);
   log("%s %08x\n", stage_name[s], e.identity);
   bindings_->check_data(e.shader);
   for (const ExpectConstants &c : e.constants) {
      const StreamUbo u = bindings_->ubo(e.shader, dev->setLayouts[SET_CB], SET_CB, s * dev->caps->cbSlots + c.slot);
      seen.constants++;
      seen.promoted += u.promoted;
      if (!u.read) {
         /* Reflection describes the shader before optimization. */
         seen.unread++;
         log("  constants %u unread\n", c.slot);
         continue;
      }
      snprintf(what, sizeof(what), "%s constant buffer", stage_name[s]);
      const unsigned end = c.first + (c.values.empty() ? c.bytes : unsigned(c.values.size() * 4));
      if (u.size < end) {
         error("%s %u: %u bytes, the shader reads %u", what, c.slot, u.size, end);
         return;
      }
      const auto *gpu = static_cast<const uint32_t *>(nvk_stream_map(u.address + c.first, end - c.first));
      if (!gpu) {
         error("%s %u: %" PRIx64 " is not mapped", what, c.slot, u.address);
         return;
      }
      if (c.values.empty())
         log("  constants %u %08x\n", c.slot, hash(gpu, end - c.first));
      for (size_t i = 0; i < c.values.size(); i++) {
         if (gpu[i] == c.values[i]) continue;
         error("%s %u: byte %zu is %08x, Direct3D has %08x", what, c.slot, c.first + i * 4, gpu[i], c.values[i]);
         return;
      }
      read_linear(u.address, end, what);
      /* Shaders read different parts of a buffer; the first word is in all. */
      auto &cached = cached_constants_[u.address];
      const uint32_t contents = gpu[0];
      if (cached.first > constants_invalidated_ && cached.second != contents)
         error("%s %u: the constant cache may still hold older contents", what, c.slot);
      cached = {clock_, contents};
   }
   for (const ExpectTexture &t : e.textures) {
      const auto image = slot_word(dev, e.shader, s, Slot::Image, legacy9::shader_texture_slot(t.sampler, 0));
      const auto state = slot_word(dev, e.shader, s, Slot::Sampler, t.sampler);
      if (!image.read || !state.read) {
         log("  sampler %u unread\n", t.sampler);
         if (t.address) log("  texture %u unread\n", t.sampler);
         continue;
      }
      const uint32_t index = image.index;
      const uint32_t *sampler = sampler_header(state.index);
      if (!sampler)
         return;
      seen.samplers++;
      log("  sampler %u %08x\n", t.sampler, hash(sampler, 32));
      seen.textures++;
      snprintf(what, sizeof(what), "%s texture %u", stage_name[s], t.sampler);
      if (!t.address || !index) {
         if (t.address || index)
            error("%s: header %u, should be %s", what, index, t.address ? "a texture" : "empty");
         continue;
      }
      const uint32_t *h = texture_header(index, what);
      if (!h)
         return;
      const UINT width = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, WIDTH_MINUS_ONE) + 1;
      const UINT height = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, HEIGHT_MINUS_ONE) + 1;
      const UINT last = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, RES_VIEW_MAX_MIP_LEVEL);
      const uint64_t address = (uint64_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, ADDRESS_BITS47TO32) << 32 |
                               (uint64_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, ADDRESS_BITS31TO9) << 9;
      if (width != t.levels[0]->width || height != t.levels[0]->height || last + 1 != t.levels.size() || address != t.address) {
         error("%s: %ux%u, %u levels at %" PRIx64 "; Direct3D bound %ux%u, %zu levels at %" PRIx64, what, width, height,
               last + 1, address, t.levels[0]->width, t.levels[0]->height, t.levels.size(), t.address);
         return;
      }
      log("  texture %u %08x %08x\n", t.sampler, h[0], h[7]); /* format, swizzle and color space */
      read_surface(address, what);
      for (uint32_t l = 0; l < t.levels.size(); l++) {
         if (!t.astray && !t.levels[l]->texels.empty() && !same(address, l, 0, *t.levels[l], what))
            return;
      }
   }
   slots_done(dev, e.shader, stage_name[s]);
}

void
Check9::draw_seen(const StreamDraw &d)
{
   if (expected_.empty()) {
      error("the GPU draws something Direct3D did not ask for");
      return;
   }
   const ExpectDraw &e = expected_.front();
   log("draw %u count %u instances %u topology %x\n", e.number, d.count, d.instances, d.topology);
   if (d.count != e.count || d.instances != e.instances) {
      error("%u vertices and %u instances, Direct3D drew %u and %u", d.count, d.instances, e.count, e.instances);
      return;
   }
   if (d.indexed) {
      const uint32_t format = reg(NVB197_SET_INDEX_BUFFER_E);
      if (format != NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_TWO_BYTES &&
          format != NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_FOUR_BYTES) {
         error("unexpected index format %u", format);
         return;
      }
      const unsigned bytes = format == NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_FOUR_BYTES ? 4 : 2;
      const uint64_t first = model_->address3d(NVB197_SET_INDEX_BUFFER_A) + uint64_t(d.first) * bytes;
      read_linear(first, uint64_t(d.count) * bytes, "index buffer");
      seen.indexed++;
   }
   uint32_t streams = 0;
   for (const ExpectAttribute &a : e.attributes)
      check_attribute(d, a, streams);
   for (const unsigned s : {STAGE_VS, STAGE_GS, STAGE_PS}) {
      if (e.stage[s].present)
         check_stage(e.stage[s], s);
      else if (NVVAL_GET(reg(NVB197_SET_PIPELINE_SHADER(stage_slot[s])), NVB197, SET_PIPELINE_SHADER, ENABLE))
         error("%s should be off", stage_name[s]);
   }
   const uint64_t target = model_->address3d(NVB197_SET_COLOR_TARGET_A(0));
   if (target != e.target || reg(NVB197_SET_SURFACE_CLIP_HORIZONTAL) != e.width << 16 ||
       reg(NVB197_SET_SURFACE_CLIP_VERTICAL) != e.height << 16)
      error("renders to %" PRIx64 " clipped to %x %x, Direct3D bound %" PRIx64 " of %ux%u", target,
            reg(NVB197_SET_SURFACE_CLIP_HORIZONTAL), reg(NVB197_SET_SURFACE_CLIP_VERTICAL), e.target, e.width, e.height);
   if (!e.astray) same_history(target, e.history, "render target", 0);
   drawn_to(target, e.number);
   if (e.depth) {
      const uint64_t depth = NVVAL_GET(reg(NVB197_SET_ZT_SELECT), NVB197, SET_ZT_SELECT, TARGET_COUNT) ? model_->address3d(NVB197_SET_ZT_A) : 0;
      if (depth != e.depth)
         error("the depth buffer is at %" PRIx64 ", Direct3D bound %" PRIx64, depth, e.depth);
      if (!e.astray) same_history(e.depth, e.depth_history, "depth buffer", 0);
      drawn_to(e.depth, e.number);
   }
   write_surface(target, "the render target");
   if (!bindings_->error.empty())
      error("%s", bindings_->error.c_str());
   state_seen(&d, streams);
   expected_.pop_front();
   executed_++;
   seen.draws++;
}

/* ------------------------------------------------------------------ */
/* Objects                                                              */

/* Vertices are numbered words. Indices of one write lie in a small range, at
 * times at the end of what 16 bits hold. */
void
Check9::fill(Store &data, UINT first, UINT bytes, UINT index_size)
{
   if (!index_size) {
      for (UINT i = first & ~3u; i < first + bytes; i += 4) {
         const uint32_t w = word();
         for (UINT b = 0; b < 4; b++)
            if (i + b >= first && i + b < first + bytes) data[i + b] = uint8_t(w >> 8 * b);
      }
      return;
   }
   const UINT span = 1 + pick(60), low = chance(10) ? 65536 - span : pick(100);
   for (UINT i = first; i + index_size <= first + bytes; i += index_size) {
      const uint32_t index = low + pick(span);
      memcpy(&data[i], &index, index_size);
   }
}

std::unique_ptr<BufferRef>
Check9::new_buffer(UINT index_size)
{
   static const UINT sizes[] = {2000, 6000, 16000, 100000, 600000};
   auto b = std::make_unique<BufferRef>();
   b->index_size = index_size;
   b->data.resize(sizes[pick(index_size ? 4 : 5)] & ~3u);
   const bool dynamic = b->dynamic = chance(60);
   if (!dynamic || chance(30)) fill(b->data, 0, b->data.size(), index_size);
   const void *initial = chance(80) ? b->data.data() : nullptr;
   if (!initial) std::fill(b->data.begin(), b->data.end(), 0);
   b->valid = b->data.size();
   b->drawn_locked = chance(50);
   b->handle = index_size ? d3d_->index_buffer(b->data.size(), dynamic, initial, index_size, b->drawn_locked) :
                            d3d_->vertex_buffer(b->data.size(), dynamic, initial, b->drawn_locked);
   return b;
}

std::unique_ptr<TextureRef>
Check9::new_texture(bool target)
{
   auto t = std::make_unique<TextureRef>();
   t->target = target;
   const UINT width = 32 + extents_ % 90, height = 32 + (extents_ * 7) % 90;
   extents_++;
   if (target) {
      D3DDDI_SURFACEINFO info = {width, height, 1};
      D3DDDIARG_CREATERESOURCE2 d = {};
      d.Format = D3DDDIFMT_A8R8G8B8;
      d.Pool = D3DDDIPOOL_VIDEOMEMORY;
      d.pSurfList = &info;
      d.SurfCount = d.MipLevels = 1;
      d.Flags.Texture = d.Flags.RenderTarget = 1;
      d3d_->created(d3d_->ddi.pfnCreateResource2(d3d_->handle, &d), "CreateResource(texture target)");
      t->handle = d.hResource;
      t->levels.push_back(std::make_shared<Level>(Level{width, height, {}}));
      return t;
   }
   const UINT levels = 1 + pick(4);
   std::vector<D3DDDI_SURFACEINFO> info;
   for (UINT l = 0; l < levels; l++) {
      const auto level = std::make_shared<Level>(Level{std::max(1u, width >> l), std::max(1u, height >> l), {}});
      level->texels.resize(level->width * level->height);
      for (auto &w : level->texels) w = word();
      t->levels.push_back(level);
   }
   for (const auto &l : t->levels) info.push_back({l->width, l->height, 1, l->texels.data(), l->width * 4, 0});
   D3DDDIARG_CREATERESOURCE2 d = {};
   d.Format = chance(70) ? D3DDDIFMT_A8R8G8B8 : D3DDDIFMT_X8R8G8B8;
   d.Pool = D3DDDIPOOL_VIDEOMEMORY;
   d.pSurfList = info.data();
   d.SurfCount = d.MipLevels = levels;
   d.Flags.Texture = 1;
   d3d_->created(d3d_->ddi.pfnCreateResource2(d3d_->handle, &d), "CreateResource(texture)");
   t->handle = d.hResource;
   return t;
}

/* A target which StretchRect reads and writes, and which no draw writes to. */
std::unique_ptr<TextureRef>
Check9::new_picture(bool alpha)
{
   auto t = std::make_unique<TextureRef>();
   const auto level = std::make_shared<Level>(Level{32 + extents_ % 90, 32 + (extents_ * 7) % 90, {}});
   extents_++;
   level->texels.resize(level->width * level->height);
   t->alpha = alpha;
   t->levels.push_back(level);
   const D3DDDI_SURFACEINFO info = {level->width, level->height, 1};
   D3DDDIARG_CREATERESOURCE2 d = {};
   d.Format = alpha ? D3DDDIFMT_A8R8G8B8 : D3DDDIFMT_X8R8G8B8;
   d.Pool = D3DDDIPOOL_VIDEOMEMORY;
   d.pSurfList = &info;
   d.SurfCount = d.MipLevels = 1;
   d.Flags.Texture = d.Flags.RenderTarget = 1;
   d3d_->check(d3d_->ddi.pfnCreateResource2(d3d_->handle, &d), "CreateResource(picture)");
   t->handle = d.hResource;
   paint(*t, 0, 0, level->width, level->height);
   return t;
}

/* An update of a part from memory */
void
Check9::paint(TextureRef &picture, UINT x, UINT y, UINT width, UINT height)
{
   const auto changed = std::make_shared<Level>(*picture.levels[0]);
   std::vector<uint32_t> rows(width * height);
   for (UINT i = 0; i < rows.size(); i++) changed->texels[(y + i / width) * changed->width + x + i % width] = rows[i] = word();
   D3DDDIARG_UPDATESUBRESOURCEUP u = {};
   u.hResource = picture.handle;
   u.DstBox = {x, y, x + width, y + height, 0, 1};
   u.Flags.BoxValid = 1;
   u.pSysMemUP = rows.data();
   u.RowPitch = width * 4;
   d3d_->check(d3d_->ddi.pfnUpdateSubresourceUP(d3d_->handle, &u), "UpdateSubresourceUP(picture)");
   picture.levels[0] = changed;
}

std::unique_ptr<ShaderRef>
Check9::new_shader(bool pixel)
{
   auto s = std::make_unique<ShaderRef>();
   s->desc.salt = ++serial_ & 0xffff;
   s->desc.second = chance(pixel ? 30 : 60);
   if (pixel) {
      s->desc.constants = pick(24);
      s->desc.textures = pick(5);
      s->code = std::make_shared<std::vector<UINT>>(assemble9_pixel(s->desc));
      s->handle = d3d_->pixel_shader(*s->code);
   } else {
      static const UINT constants[] = {4, 5, 12, 40, 200};
      s->desc.constants = constants[pick(5)];
      s->desc.color = chance(80);
      s->desc.coordinates = chance(80);
      s->desc.relative = chance(20);
      s->desc.loop = chance(30);
      s->code = std::make_shared<std::vector<UINT>>(assemble9_vertex(s->desc));
      s->handle = d3d_->vertex_shader(*s->code);
   }
   return s;
}

UINT bytes_of(UINT type)
{
   switch (type) {
   case D3DDECLTYPE_FLOAT1: return 4;
   case D3DDECLTYPE_FLOAT2: return 8;
   case D3DDECLTYPE_FLOAT3: return 12;
   case D3DDECLTYPE_FLOAT4: return 16;
   case D3DDECLTYPE_D3DCOLOR: case D3DDECLTYPE_UBYTE4N: case D3DDECLTYPE_SHORT2: case D3DDECLTYPE_SHORT2N: return 4;
   case D3DDECLTYPE_SHORT4N: return 8;
   default: abort();
   }
}

std::unique_ptr<DeclarationRef>
Check9::new_declaration(unsigned kind)
{
   const auto e = [](WORD stream, WORD offset, UINT type, UINT usage) {
      D3DDDIVERTEXELEMENT d = {};
      d.Stream = stream; d.Offset = offset; d.Type = type; d.Method = D3DDECLMETHOD_DEFAULT; d.Usage = usage;
      return d;
   };
   auto r = std::make_unique<DeclarationRef>();
   auto &v = r->elements;
   const UINT position = D3DDECLUSAGE_POSITION, color = D3DDECLUSAGE_COLOR, coordinates = D3DDECLUSAGE_TEXCOORD;
   switch (kind) {
   case 0: v = {e(0, 0, D3DDECLTYPE_FLOAT3, position), e(0, 12, D3DDECLTYPE_D3DCOLOR, color), e(0, 16, D3DDECLTYPE_FLOAT2, coordinates)}; break;
   case 1: v = {e(0, 4, D3DDECLTYPE_FLOAT4, position), e(1, 0, D3DDECLTYPE_UBYTE4N, color), e(1, 8, D3DDECLTYPE_SHORT2N, coordinates)}; break;
   case 2: v = {e(0, 0, D3DDECLTYPE_FLOAT3, position), e(0, 20, D3DDECLTYPE_FLOAT2, coordinates)}; break; /* white */
   case 3: v = {e(0, 0, D3DDECLTYPE_SHORT4N, position), e(1, 4, D3DDECLTYPE_D3DCOLOR, color)}; break; /* no coordinates */
   case 4: v = {e(0, 0, D3DDECLTYPE_FLOAT3, position), e(1, 0, D3DDECLTYPE_FLOAT4, coordinates), e(2, 4, D3DDECLTYPE_D3DCOLOR, color)};
      r->instanced = 1;
      break;
   default: v = {e(0, 0, D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT), e(0, 16, D3DDECLTYPE_D3DCOLOR, color), e(0, 20, D3DDECLTYPE_FLOAT2, coordinates)};
      r->transformed = true;
      break;
   }
   for (const auto &d : v) r->extent[d.Stream] = std::max(r->extent[d.Stream], d.Offset + bytes_of(d.Type));
   D3DDDIARG_CREATEVERTEXSHADERDECL args = {};
   args.NumVertexElements = v.size();
   d3d_->created(d3d_->ddi.pfnCreateVertexShaderDecl(d3d_->handle, &args, v.data()), "CreateVertexShaderDecl");
   r->handle = args.ShaderHandle;
   return r;
}

void
Check9::create()
{
   for (unsigned i = 0; i < 7; i++) vertices_.push_back(new_buffer(0));
   for (unsigned i = 0; i < 4; i++) indices_.push_back(new_buffer(i % 2 ? 4 : 2));
   for (unsigned i = 0; i < 8; i++) textures_.push_back(new_texture(i >= 6));
   for (unsigned i = 0; i < 4; i++) textures_.push_back(new_picture(i % 2));
   for (unsigned i = 0; i < 6; i++) shaders_[0].push_back(new_shader(false));
   for (unsigned i = 0; i < 6; i++) shaders_[1].push_back(new_shader(true));
   for (unsigned i = 0; i < 6; i++) declarations_.push_back(new_declaration(i));
   for (const auto &size : {std::make_pair(160u, 120u), std::make_pair(200u, 100u), std::make_pair(64u, 64u)}) {
      auto t = std::make_unique<TargetRef>();
      t->width = size.first;
      t->height = size.second;
      t->handle = d3d_->surface(t->width, t->height, D3DDDIFMT_X8R8G8B8, true);
      targets_.push_back(std::move(t));
   }
   for (const auto &texture : textures_) {
      if (!texture->target) continue;
      auto t = std::make_unique<TargetRef>();
      t->width = texture->levels[0]->width;
      t->height = texture->levels[0]->height;
      t->handle = texture->handle;
      t->texture = texture.get();
      t->alpha = true;
      targets_.push_back(std::move(t));
   }
   depth_ = d3d_->surface(DEPTH_WIDTH, DEPTH_HEIGHT, D3DDDIFMT_D24S8, false);
   depth_history_ = {};
   d3d_->then([this] {
      for (const auto &t : targets_) surface_size(address(t->handle), t->width, t->height);
      surface_size(address(depth_), DEPTH_WIDTH, DEPTH_HEIGHT);
   });
   for (unsigned i = 0; with_queries_ && i < 4; i++) queries_.push_back({d3d_->occlusion_query()});
   whole_ = true;
}

/* Destroys an object, usually while the GPU still needs it. */
void
Check9::replace()
{
   const auto destroy = [this](HANDLE &h) {
      const HRESULT hr = d3d_->ddi.pfnDestroyResource(d3d_->handle, h);
      h = nullptr;
      d3d_->check(hr, "DestroyResource");
   };
   whole_ = false;
   switch (pick(6)) {
   case 0: case 1: {
      auto &b = vertices_[pick(vertices_.size())];
      if (held_.buffer == b.get()) release();
      for (auto &s : now_.stream) if (s.buffer == b.get()) s.buffer = nullptr;
      destroy(b->handle);
      b = new_buffer(0);
      break;
   }
   case 2: {
      auto &b = indices_[pick(indices_.size())];
      if (held_.buffer == b.get()) release();
      if (now_.indices == b.get()) now_.indices = nullptr;
      destroy(b->handle);
      b = new_buffer(b->index_size);
      break;
   }
   case 3: {
      const unsigned which = pick(10);
      auto &t = textures_[which < 6 ? which : which + 2];
      for (auto &bound : now_.texture) if (bound == t.get()) bound = nullptr;
      destroy(t->handle);
      t = which < 6 ? new_texture(false) : new_picture(t->alpha);
      break;
   }
   case 4: {
      const bool pixel = chance(50);
      auto &s = shaders_[pixel][pick(shaders_[pixel].size())];
      ShaderRef *&bound = pixel ? now_.pixel : now_.vertex;
      if (bound == s.get()) bound = nullptr;
      const HRESULT hr = (pixel ? d3d_->ddi.pfnDeletePixelShader : d3d_->ddi.pfnDeleteVertexShaderFunc)(d3d_->handle, s->handle);
      s->handle = nullptr;
      d3d_->check(hr, "DeleteShader");
      s = new_shader(pixel);
      break;
   }
   default: {
      const unsigned kind = pick(declarations_.size());
      auto &d = declarations_[kind];
      if (now_.declaration == d.get()) now_.declaration = nullptr;
      const HRESULT hr = d3d_->ddi.pfnDeleteVertexShaderDecl(d3d_->handle, d->handle);
      d->handle = nullptr;
      d3d_->check(hr, "DeleteVertexShaderDecl");
      d = new_declaration(kind);
      break;
   }
   }
   whole_ = true;
}

/* What an application gives back before it asks for another device. */
void
Check9::destroy()
{
   auto &ddi = d3d_->ddi;
   const auto gone = [this](auto function, HANDLE &h, const char *what) {
      if (h && FAILED(function(d3d_->handle, h)))
         wrong("the driver does not take back %s", what);
      h = nullptr;
   };
   for (QueryRef &q : queries_) gone(ddi.pfnDestroyQuery, q.handle, "a query");
   for (auto &t : targets_)
      if (!t->texture) gone(ddi.pfnDestroyResource, t->handle, "a target");
   gone(ddi.pfnDestroyResource, depth_, "a depth buffer");
   for (auto *list : {&vertices_, &indices_})
      for (auto &b : *list) gone(ddi.pfnDestroyResource, b->handle, "a buffer");
   for (auto &t : textures_) gone(ddi.pfnDestroyResource, t->handle, "a texture");
   for (auto &s : shaders_[0]) gone(ddi.pfnDeleteVertexShaderFunc, s->handle, "a vertex shader");
   for (auto &s : shaders_[1]) gone(ddi.pfnDeletePixelShader, s->handle, "a pixel shader");
   for (auto &d : declarations_) gone(ddi.pfnDeleteVertexShaderDecl, d->handle, "a declaration");
}

void
Check9::forget()
{
   vertices_.clear();
   indices_.clear();
   textures_.clear();
   shaders_[0].clear();
   shaders_[1].clear();
   declarations_.clear();
   targets_.clear();
   depth_ = nullptr;
   queries_.clear();
   expected_.clear();
   held_ = {};
}

/* ------------------------------------------------------------------ */
/* Workload                                                             */

void
Check9::release()
{
   if (const BufferRef *b = std::exchange(held_, {}).buffer) d3d_->unlock(b->handle);
}

void
Check9::write(BufferRef &b)
{
   auto &ddi = d3d_->ddi;
   const UINT size = b.data.size(), unit = b.index_size ? b.index_size : 4;
   /* Leaves no hole in what the application knows of the buffer. */
   const auto range = [&](UINT limit) {
      const UINT bytes = std::min(size, unit * (1 + pick(std::min(limit, size) / unit)));
      return std::make_pair(std::min(b.valid, pick((size - bytes) / unit + 1) * unit), bytes);
   };
   const auto known = [&](UINT end) { b.valid = std::max(b.valid, end); };
   const auto put = [&](uint8_t *mapped, UINT base, UINT first, UINT bytes) {
      fill(b.data, first, bytes, b.index_size);
      memcpy(mapped + (first - base), &b.data[first], bytes);
      known(first + bytes);
   };
   const auto locked = [&](UINT first, UINT bytes, Device9::Lock kind) {
      auto *mapped = static_cast<uint8_t *>(d3d_->lock(b.handle, first, bytes, kind, b.drawn_locked));
      if (kind != Device9::Discard && memcmp(mapped, &b.data[first], std::min(bytes, b.valid - std::min(b.valid, first))))
         error("a lock of a buffer does not return its contents");
      return mapped;
   };
   /* Most locks end at once. */
   const auto done = [&](const std::pair<UINT, UINT> &lock, uint8_t *mapped, bool writes) {
      if (!held_.buffer && b.drawn_locked && !calm_ && chance(30)) held_ = {&b, mapped, lock.first, lock.second, writes};
      else d3d_->unlock(b.handle);
   };
   if (calm_ && !b.dynamic) return;
   seen.moved++;
   if (held_.buffer == &b) {
      /* Draws may go on reading what they were given. */
      const UINT bytes = unit * (1 + pick(held_.bytes / unit));
      const UINT first = std::min(b.valid, held_.first + pick((held_.bytes - bytes) / unit + 1) * unit);
      if (held_.writes && !b.refers(first, first + bytes)) put(held_.mapped, held_.first, first, bytes);
      if (chance(40)) release();
      return;
   }
   switch (pick(calm_ ? 6 : 10)) {
   case 0: case 1: case 2: case 3: {
      /* Append: keep what draws may still read, whatever the lock covers. */
      auto lock = range(chance(80) ? 4000 : size);
      if (b.valid < size && chance(70)) lock = {b.valid, std::min(lock.second, size - b.valid)};
      auto *mapped = locked(lock.first, lock.second, Device9::NoOverwrite);
      for (unsigned i = 0; i < 4; i++) {
         const UINT bytes = unit * (1 + pick(lock.second / unit));
         const UINT first = std::min(b.valid, lock.first + pick((lock.second - bytes) / unit + 1) * unit);
         if (!b.refers(first, first + bytes)) {
            put(mapped, lock.first, first, bytes);
            seen.promises++;
         }
      }
      done(lock, mapped, true);
      return;
   }
   case 4: case 5: {
      /* The contents are undefined now, everywhere in the buffer. The
       * application begins anew, as most do, or writes all of it again. */
      seen.discards++;
      if (chance(50)) {
         const auto lock = std::make_pair(0u, unit * (1 + pick(size / unit)));
         auto *mapped = locked(lock.first, lock.second, Device9::Discard);
         b.valid = 0;
         put(mapped, 0, 0, unit * (1 + pick(lock.second / unit)));
         done(lock, mapped, true);
         break;
      }
      const auto lock = chance(50) ? std::make_pair(0u, size) : range(size);
      const UINT end = lock.first + lock.second;
      put(locked(lock.first, lock.second, Device9::Discard), lock.first, lock.first, lock.second);
      d3d_->unlock(b.handle);
      for (const auto &[from, to] : {std::make_pair(0u, lock.first), std::make_pair(end, size)}) {
         if (from == to) continue;
         if (to > b.valid) fill(b.data, from, to - from, b.index_size);
         memcpy(d3d_->lock(b.handle, from, to - from, Device9::NoOverwrite), &b.data[from], to - from);
         d3d_->unlock(b.handle);
      }
      known(size);
      break;
   }
   case 6: case 7: {
      const auto lock = range(chance(70) ? 2000 : size);
      auto *mapped = locked(lock.first, lock.second, Device9::Plain);
      if (chance(90)) put(mapped, lock.first, lock.first, lock.second);
      done(lock, mapped, true);
      break;
   }
   case 8:
      if (chance(50)) {
         const auto lock = range(size);
         done(lock, locked(lock.first, lock.second, Device9::ReadOnly), false);
         break;
      } else {
         D3DDDIARG_UPDATESUBRESOURCEUP u = {};
         const auto lock = range(3000);
         fill(b.data, lock.first, lock.second, b.index_size);
         known(lock.first + lock.second);
         const Store source(&b.data[lock.first], &b.data[lock.first] + lock.second);
         u.hResource = b.handle;
         u.DstBox = {lock.first, 0, lock.first + lock.second, 1, 0, 1};
         u.Flags.BoxValid = 1;
         u.pSysMemUP = source.data();
         d3d_->check(ddi.pfnUpdateSubresourceUP(d3d_->handle, &u), "UpdateSubresourceUP");
         return; /* not a lock */
      }
   default: {
      BufferRef &from = b.index_size ? *any(indices_) : *any(vertices_);
      if (from.index_size != b.index_size || &from == held_.buffer) return;
      const UINT bytes = unit * (1 + pick(std::min(4000u, std::min(size, from.valid)) / unit));
      const UINT src = pick((from.valid - bytes) / unit + 1) * unit;
      const UINT dst = std::min(b.valid, pick((size - bytes) / unit + 1) * unit);
      const D3DDDIARG_BUFFERBLT1 c = {b.handle, from.handle, dst, {src, bytes}, 0};
      d3d_->check(ddi.pfnBufBlt1(d3d_->handle, &c), "BufBlt1");
      memmove(&b.data[dst], &from.data[src], bytes);
      known(dst + bytes);
      return;
   }
   }
   b.referred.clear();
}

void
Check9::write_texture(TextureRef &t)
{
   const unsigned l = pick(t.levels.size());
   const auto changed = std::make_shared<Level>(*t.levels[l]);
   Level &level = *changed;
   RECT r = {0, 0, LONG(level.width), LONG(level.height)};
   if (chance(50)) {
      r.left = pick(level.width);
      r.top = pick(level.height);
      r.right = r.left + 1 + pick(level.width - r.left);
      r.bottom = r.top + 1 + pick(level.height - r.top);
   }
   D3DDDIARG_LOCK d = {};
   d.hResource = t.handle;
   d.SubResourceIndex = l;
   d.Area = r;
   d.Flags.AreaValid = 1;
   d.Flags.Discard = chance(20) && r.right == LONG(level.width) && r.bottom == LONG(level.height) && !r.left && !r.top;
   d3d_->check(d3d_->ddi.pfnLock(d3d_->handle, &d), "Lock(texture)");
   for (LONG y = r.top; y < r.bottom; y++) {
      auto *row = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(d.pSurfData) + (y - r.top) * d.Pitch);
      for (LONG x = r.left; x < r.right; x++)
         row[x - r.left] = level.texels[y * level.width + x] = word();
   }
   D3DDDIARG_UNLOCK u = {};
   u.hResource = t.handle;
   u.SubResourceIndex = l;
   d3d_->check(d3d_->ddi.pfnUnlock(d3d_->handle, &u), "Unlock(texture)");
   t.levels[l] = changed;
}

/* StretchRect between two pictures, with and without alpha. What the source
 * does not have stays as it is in the target, also if that is a byte of which
 * the format makes no use. */
void
Check9::stretch()
{
   TextureRef &src = *textures_[8 + pick(4)], &dst = *textures_[8 + pick(4)];
   const auto changed = std::make_shared<Level>(*dst.levels[0]);
   Level &level = *changed;
   const Level &from = *src.levels[0];
   const UINT width = chance(30) ? std::min(level.width, from.width) : 1 + pick(std::min(level.width, from.width));
   const UINT height = chance(30) ? std::min(level.height, from.height) : 1 + pick(std::min(level.height, from.height));
   const UINT x = pick(level.width - width + 1), y = pick(level.height - height + 1);
   if (&src == &dst) {
      paint(dst, x, y, width, height);
      return;
   }
   const UINT left = pick(from.width - width + 1), top = pick(from.height - height + 1);
   const uint32_t kept = src.alpha && !dst.alpha ? 0xff000000 : 0, ones = dst.alpha && !src.alpha ? 0xff000000 : 0;
   for (UINT row = 0; row < height; row++) {
      for (UINT column = 0; column < width; column++) {
         uint32_t &texel = level.texels[(y + row) * level.width + x + column];
         texel = (texel & kept) | (from.texels[(top + row) * from.width + left + column] & ~kept) | ones;
      }
   }
   D3DDDIARG_BLT b = {};
   b.hSrcResource = src.handle;
   b.hDstResource = dst.handle;
   b.SrcRect = {LONG(left), LONG(top), LONG(left + width), LONG(top + height)};
   b.DstRect = {LONG(x), LONG(y), LONG(x + width), LONG(y + height)};
   b.Flags.Point = chance(50);
   d3d_->check(d3d_->without_late(d3d_->ddi.pfnBlt(d3d_->handle, &b)), "Blt");
   dst.levels[0] = changed;
   seen.stretches++;
   seen.conversions += src.alpha != dst.alpha;
}

void
Check9::bind_stream(unsigned slot)
{
   auto &s = now_.stream[slot];
   /* At times the same buffer as another stream. */
   s.buffer = chance(25) && now_.stream[(slot + 1) % 3].buffer ? now_.stream[(slot + 1) % 3].buffer : any(vertices_);
   s.stride = 4 * (7 + pick(6));
   s.offset = chance(50) ? 0 : 4 * pick(std::min<UINT>(500, s.buffer->data.size() / 8));
   d3d_->stream(slot, s.buffer->handle, s.offset, s.stride);
}

void
Check9::bind_declaration()
{
   now_.declaration = any(declarations_);
   d3d_->check(d3d_->ddi.pfnSetVertexShaderDecl(d3d_->handle, now_.declaration->handle), "SetVertexShaderDecl");
}

void
Check9::bind_shaders()
{
   if (chance(50)) {
      now_.vertex = chance(90) ? any(shaders_[0]) : nullptr;
      d3d_->check(d3d_->ddi.pfnSetVertexShaderFunc(d3d_->handle, now_.vertex ? now_.vertex->handle : nullptr), "SetVertexShaderFunc");
   } else {
      now_.pixel = chance(75) ? any(shaders_[1]) : nullptr;
      d3d_->check(d3d_->ddi.pfnSetPixelShader(d3d_->handle, now_.pixel ? now_.pixel->handle : nullptr), "SetPixelShader");
   }
}

void
Check9::bind_texture()
{
   const unsigned stage = chance(90) ? pick(5) : pick(16);
   TextureRef *t = chance(90) ? any(textures_) : nullptr;
   if (t && now_.target && now_.target->texture == t) return;
   now_.texture[stage] = t;
   d3d_->bind_texture(stage, t ? t->handle : nullptr);
}

void
Check9::bind_target()
{
   now_.target = any(targets_);
   for (unsigned i = 0; i < 16; i++) {
      if (now_.target->texture && now_.texture[i] == now_.target->texture) {
         now_.texture[i] = nullptr;
         d3d_->bind_texture(i, nullptr);
      }
   }
   now_.depth = chance(80);
   d3d_->target(now_.target->handle, now_.depth ? depth_ : nullptr);
   d3d_->viewport(now_.target->width, now_.target->height);
   now_.viewport = now_.scissor = {0, 0, LONG(now_.target->width), LONG(now_.target->height)};
   d3d_->check(d3d_->ddi.pfnSetScissorRect(d3d_->handle, &now_.scissor), "SetScissorRect");
}

/* Clears what the viewport and the scissor let through, or rectangles: also of
 * the depth buffer, which is larger than every target. */
void
Check9::clear()
{
   static const UINT kinds[] = {D3DCLEAR_TARGET, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL,
                                D3DCLEAR_ZBUFFER, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, D3DCLEAR_STENCIL};
   constexpr UINT computes = 8; /* the driver finds out what the viewport and the scissor leave of the rectangles */
   const UINT planes = now_.depth ? kinds[pick(std::size(kinds))] : UINT(D3DCLEAR_TARGET);
   const UINT color = ++serial_ * 0x9e3779b1u, stencil = serial_ & 0xff;
   const float depth = (serial_ & 0xfffff) / 1048576.0f;
   const LONG width = now_.target->width, height = now_.target->height;
   const bool bounded = chance(60);
   std::vector<RECT> rects;
   if (!bounded || chance(30)) {
      const bool beyond = !(planes & D3DCLEAR_TARGET); /* what the target shows is not all of the depth buffer */
      const LONG right = beyond ? LONG(DEPTH_WIDTH) : width, bottom = beyond ? LONG(DEPTH_HEIGHT) : height;
      rects.resize(chance(95) ? 1 + pick(3) : 30 + pick(40));
      for (RECT &r : rects) {
         r.left = pick(right);
         r.top = pick(bottom);
         r.right = r.left + pick(right - r.left + 1);
         r.bottom = r.top + pick(bottom - r.top + 1);
         if (chance(rects.size() < 4 ? 25 : 1)) r = {0, 0, right, bottom};
         /* Drivers put clears of everything off for different times. */
         if (!with_queries_ && !r.left && !r.top && r.right >= width && r.bottom >= height) r.left = 1;
      }
   }
   const D3DDDIARG_CLEAR args = {planes | (bounded ? computes : 0u), color, depth, stencil};
   d3d_->check(d3d_->without_late(d3d_->ddi.pfnClear(d3d_->handle, &args, UINT(rects.size()), rects.data())), "Clear");

   const auto cut = [](const RECT &a, const RECT &b) {
      return RECT{std::max(a.left, b.left), std::max(a.top, b.top), std::min(a.right, b.right), std::min(a.bottom, b.bottom)};
   };
   if (bounded) {
      const RECT bounds = now_.scissored ? cut(now_.viewport, now_.scissor) : now_.viewport;
      if (rects.empty()) rects.push_back(bounds);
      for (RECT &r : rects) r = cut(r, bounds);
   }
   const auto note = [&](SurfaceHistory &history, LONG right, LONG bottom, unsigned plane, const uint32_t *words, unsigned count) {
      std::vector<SurfaceHistory::Part> parts;
      bool all = false;
      for (const RECT &r : rects) {
         const RECT p = cut(r, {0, 0, right, bottom});
         if (p.left >= p.right || p.top >= p.bottom) continue;
         if (!p.left && !p.top && p.right == right && p.bottom == bottom) {
            all = true;
            parts.clear();
            /* These come one by one, and what comes behind this one is seen again. */
            if (!bounded) break;
         } else if (!all || bounded) {
            parts.push_back({UINT(p.left), UINT(p.top), UINT(p.right), UINT(p.bottom)});
         }
      }
      if (all) history.clear(plane, words, count, nullptr);
      for (const SurfaceHistory::Part &part : parts) history.clear(plane, words, count, &part);
   };
   const FLOAT channels[4] = {FLOAT(color >> 16 & 255) / 255, FLOAT(color >> 8 & 255) / 255, FLOAT(color & 255) / 255,
                              now_.target->alpha ? FLOAT(color >> 24) / 255 : 1.0f};
   uint32_t words[4], z;
   memcpy(words, channels, sizeof(words));
   memcpy(&z, &depth, sizeof(z));
   if (planes & D3DCLEAR_TARGET) note(now_.target->history, width, height, 0, words, 4);
   if (planes & D3DCLEAR_ZBUFFER) note(depth_history_, DEPTH_WIDTH, DEPTH_HEIGHT, 0, &z, 1);
   if (planes & D3DCLEAR_STENCIL) note(depth_history_, DEPTH_WIDTH, DEPTH_HEIGHT, 1, &stencil, 1);
}

void
Check9::set_constants()
{
   if (chance(10)) {
      const INT value[4] = {INT(pick(4)), INT(pick(4)), INT(pick(4)), INT(++serial_)};
      const D3DDDIARG_SETVERTEXSHADERCONSTI d = {0, 1};
      memcpy(now_.integer.data(), value, 16);
      d3d_->check(d3d_->ddi.pfnSetVertexShaderConstI(d3d_->handle, &d, value), "SetVertexShaderConstI");
      return;
   }
   if (chance(10)) {
      const BOOL value = pick(3); /* any value but zero is true */
      const D3DDDIARG_SETVERTEXSHADERCONSTB d = {0, 1};
      now_.boolean = value != 0;
      d3d_->check(d3d_->ddi.pfnSetVertexShaderConstB(d3d_->handle, &d, &value), "SetVertexShaderConstB");
      return;
   }
   const unsigned stage = chance(40);
   const UINT limit = stage ? 32 : 256;
   const UINT count = 1 + pick(chance(80) ? 8 : limit), first = pick(chance(70) ? std::min(24u, limit - count + 1) : limit - count + 1);
   std::vector<uint32_t> values(count * 4);
   for (UINT i = 0; i < count * 4; i++)
      values[i] = chance(20) ? now_.floats[stage][first + i / 4][i % 4] : 0x3f000000u | (++serial_ & 0x7fffff);
   memcpy(now_.floats[stage][first].data(), values.data(), values.size() * 4);
   if (stage) d3d_->ps_constants(first, count, values.data());
   else d3d_->vs_constants(first, count, values.data());
}

void
Check9::set_state()
{
   const auto real = [](float f) { UINT u; memcpy(&u, &f, 4); return u; };
   struct Choice { UINT state; std::vector<UINT> values; };
   static const std::vector<Choice> choices = {
      {D3DRS_ALPHABLENDENABLE, {0, 1}}, {D3DRS_SRCBLEND, {D3DBLEND_ONE, D3DBLEND_SRCALPHA, D3DBLEND_DESTCOLOR}},
      {D3DRS_DESTBLEND, {D3DBLEND_ZERO, D3DBLEND_INVSRCALPHA, D3DBLEND_ONE}}, {D3DRS_BLENDOP, {1, 2, 5}},
      {D3DRS_ZENABLE, {0, 1}}, {D3DRS_ZWRITEENABLE, {0, 1}}, {D3DRS_ZFUNC, {2, 4, 5, 8}},
      {D3DRS_CULLMODE, {1, 2, 3}}, {D3DRS_ALPHATESTENABLE, {0, 1}}, {D3DRS_ALPHAREF, {0, 128, 200}},
      {D3DRS_ALPHAFUNC, {5, 7, 8}}, {D3DRS_COLORWRITEENABLE, {15, 7, 0, 8}}, {D3DRS_SCISSORTESTENABLE, {0, 1}},
      {D3DRS_STENCILENABLE, {0, 1}}, {D3DRS_STENCILFUNC, {8, 3, 5}}, {D3DRS_STENCILPASS, {1, 3, 7}},
      {D3DRS_STENCILREF, {0, 1, 77}}, {D3DRS_STENCILMASK, {255, 15}}, {D3DRS_STENCILWRITEMASK, {255, 240}},
      {D3DRS_TWOSIDEDSTENCILMODE, {0, 1}}, {D3DRS_CCW_STENCILPASS, {1, 4}},
      {D3DRS_FOGENABLE, {0, 1}}, {D3DRS_FOGCOLOR, {0, 0x804020}}, {D3DRS_FOGTABLEMODE, {0, 1, 3}},
      {D3DDDIRS_FOGSTART, {real(0), real(0.25f)}}, {D3DDDIRS_FOGEND, {real(1), real(0.75f)}}, {D3DDDIRS_FOGDENSITY, {real(1), real(0.5f)}},
      {D3DRS_TEXTUREFACTOR, {0xffffffff, 0x80402010}}, {D3DRS_SPECULARENABLE, {0, 1}},
      {D3DRS_DEPTHBIAS, {real(0), real(0.001f)}}, {D3DRS_SLOPESCALEDEPTHBIAS, {real(0), real(1.5f)}},
      {D3DRS_CLIPPLANEENABLE, {0, 0, 0, 1, 5}}, {D3DDDIRS_POINTSIZE, {real(1), real(4)}}, {D3DDDIRS_POINTSPRITEENABLE, {0, 1}},
      {D3DDDIRS_POINTSIZE_MAX, {real(64), real(8)}}, {D3DRS_LASTPIXEL, {0, 1}}, {D3DRS_ANTIALIASEDLINEENABLE, {0, 0, 1}},
      {D3DRS_BLENDFACTOR, {0xffffffff, 0x10203040}}, {D3DRS_SEPARATEALPHABLENDENABLE, {0, 1}},
      {D3DRS_SRCBLENDALPHA, {D3DBLEND_ONE, D3DBLEND_SRCALPHA}}, {D3DRS_DESTBLENDALPHA, {D3DBLEND_ZERO, D3DBLEND_ONE}},
   };
   const Choice &c = choices[pick(choices.size())];
   const UINT value = c.values[pick(c.values.size())];
   d3d_->state(D3DRENDERSTATETYPE(c.state), value);
   if (c.state == D3DRS_SCISSORTESTENABLE) now_.scissored = value;
   if (chance(10)) {
      const UINT w = now_.target->width, h = now_.target->height, x = pick(w / 2), y = pick(h / 2);
      const UINT width = w - x - pick(w / 4), height = h - y - pick(h / 4);
      d3d_->viewport(width, height, x, y);
      now_.viewport = {LONG(x), LONG(y), LONG(x + width), LONG(y + height)};
   }
   if (chance(10)) {
      const RECT r = {LONG(pick(20)), LONG(pick(20)), LONG(20 + pick(44)), LONG(20 + pick(44))};
      if (now_.target->width >= 64 && now_.target->height >= 64) {
         d3d_->check(d3d_->ddi.pfnSetScissorRect(d3d_->handle, &r), "SetScissorRect");
         now_.scissor = r;
      }
   }
   if (chance(10)) {
      const D3DDDIARG_SETCLIPPLANE p = {pick(3), {1, 0, 0, float(pick(4))}};
      d3d_->check(d3d_->ddi.pfnSetClipPlane(d3d_->handle, &p), "SetClipPlane");
   }
}

void
Check9::set_stage()
{
   const auto real = [](float f) { UINT u; memcpy(&u, &f, 4); return u; };
   struct Choice { D3DDDITEXTURESTAGESTATETYPE state; std::vector<UINT> values; };
   static const std::vector<Choice> choices = {
      {D3DDDITSS_ADDRESSU, {1, 2, 3, 4}}, {D3DDDITSS_ADDRESSV, {1, 3}}, {D3DDDITSS_MINFILTER, {1, 2, 3}},
      {D3DDDITSS_MAGFILTER, {1, 2}}, {D3DDDITSS_MIPFILTER, {0, 1, 2}}, {D3DDDITSS_BORDERCOLOR, {0, 0xff00ff00}},
      {D3DDDITSS_MAXANISOTROPY, {1, 4}}, {D3DDDITSS_MAXMIPLEVEL, {0, 1}}, {D3DDDITSS_MIPMAPLODBIAS, {real(0), real(-0.5f)}},
      {D3DDDITSS_SRGBTEXTURE, {0, 1}},
      {D3DDDITSS_COLOROP, {D3DTOP_MODULATE, D3DTOP_SELECTARG1, D3DTOP_ADD, D3DTOP_SELECTARG2}},
      {D3DDDITSS_COLORARG1, {D3DTA_TEXTURE, D3DTA_DIFFUSE, D3DTA_TFACTOR}}, {D3DDDITSS_COLORARG2, {D3DTA_CURRENT, D3DTA_DIFFUSE}},
      {D3DDDITSS_ALPHAOP, {D3DTOP_MODULATE, D3DTOP_SELECTARG1}}, {D3DDDITSS_ALPHAARG1, {D3DTA_TEXTURE, D3DTA_TFACTOR}},
      {D3DDDITSS_TEXCOORDINDEX, {0}}, {D3DDDITSS_TEXTURETRANSFORMFLAGS, {0, 2, 2 | 256}},
      {D3DDDITSS_CONSTANT, {0, 0x55667788}}, {D3DDDITSS_BUMPENVMAT00, {real(0), real(0.5f)}},
   };
   const Choice &c = choices[pick(choices.size())];
   d3d_->stage(pick(3), c.state, c.values[pick(c.values.size())]);
}

/* Compares the result, if there is one, which only a query that has ended can
 * have, and not before the GPU has done all that came before its end. The model
 * of the GPU counts a sample for each vertex. The application may ask as often
 * as it likes. */
bool
Check9::look_at(const QueryRef &q)
{
   DWORD samples = 0xcdcdcdcd;
   const D3DDDIARG_GETQUERYDATA args = {q.handle, &samples};
   const HRESULT hr = d3d_->heard(d3d_->ddi.pfnGetQueryData(d3d_->handle, &args));
   if (hr != S_FALSE && (q.active || hr != S_OK))
      error("a query which %s reported 0x%08x", q.active ? "is active" : "has ended", unsigned(hr));
   if (hr != S_OK) return false;
   const Made none = {}, &begin = q.at ? (*q.at)[0] : none, &end = q.at ? (*q.at)[1] : none;
   if (executed_ < end.draws)
      error("a query was ready after %" PRIu64 " of %" PRIu64 " draws", executed_.load(), end.draws);
   if (samples != DWORD(end.vertices - begin.vertices))
      error("a query counted %u of %" PRIu64 " samples", unsigned(samples), end.vertices - begin.vertices);
   seen.queries++;
   return !failed();
}

/* The application may not look at what is kept here before there is a result. */
void
Check9::issue(QueryRef &q, bool begin)
{
   const bool first = begin || !q.active; /* an End without a Begin counts nothing */
   if (first) q.at = std::make_shared<std::array<Made, 2>>();
   d3d_->then([this, at = q.at, first] {
      if (first) (*at)[0] = made_;
      (*at)[1] = made_;
   });
   d3d_->issue(q.handle, begin);
   q.active = begin;
   q.ended = !begin;
}

/* Queries overlap, begin again before they have ended or before anybody has
 * looked at their result, end without having begun, or go away. */
void
Check9::query()
{
   if (queries_.empty()) return;
   QueryRef &q = queries_[pick(queries_.size())];
   const unsigned action = pick(100);
   if (action < 45) {
      look_at(q);
   } else if (action < (q.active ? 88 : 48)) {
      issue(q, false);
   } else if (action < 95) {
      issue(q, true);
   } else {
      const HRESULT hr = d3d_->ddi.pfnDestroyQuery(d3d_->handle, q.handle);
      q = {};
      whole_ = false;
      d3d_->check(hr, "DestroyQuery");
      q = {d3d_->occlusion_query()};
      whole_ = true;
   }
}

/* The end of a frame. The runtime may come back before it is through, even
 * with the next one. */
void
Check9::present()
{
   const bool nested = chance(30);
   unsigned inside = 0;
   d3d_->showing = [&] {
      if (inside++ || !nested) return;
      try {
         d3d_->state(D3DRS_LASTPIXEL, TRUE); /* as it is */
         d3d_->flush();
         d3d_->present();
      } catch (const Gone &) { /* so does the other one */
      }
   };
   emptied_ = 0;
   if (!d3d_->queued()) fill_piece(state(), 0);
   const uint64_t uploads = d3d_->later();
   try {
      d3d_->present();
   } catch (const Gone &) {
      d3d_->showing = nullptr;
      throw;
   }
   d3d_->showing = nullptr;
   if (inside != 1u + nested) error("Present called the runtime %u times", inside);
   if (emptied_ != (traces_ && d3d_->queued())) error("%u events about the calls before a Present", emptied_);
   seen.later += d3d_->later() - uploads;
   seen.presents++;
}

/* Of the events of the driver only the one which belongs to its queue. */
void
Check9::traced(unsigned number, const void *data, size_t bytes)
{
   constexpr uint32_t LEGACY9_QUEUE = 8; /* TGD3D_TIMING_LEGACY9_QUEUE, which not every tree has */
   tgd3d_trace_timing t = {};
   if (number != TGD3D_TRACE_TIMING || bytes != sizeof(t)) return;
   memcpy(&t, data, sizeof(t));
   if (t.kind != LEGACY9_QUEUE) return;
   HOST_CHECK(!driver_thread && t.result == S_OK && t.completed <= t.sequence);
   emptied_++;
   const bool told = t.qpc[1];
   const uint64_t stopped = told ? t.qpc[1] : t.qpc[0], knows = told ? t.qpc[2] : t.qpc[0];
   HOST_CHECK(t.qpc[0] && t.qpc[0] <= stopped && stopped <= knows && knows <= t.qpc[3] && told == bool(t.qpc[2]));
   HOST_CHECK(t.value[0] <= t.value[2] && t.value[2] <= t.value[1]);
   const uint32_t offers = t.value[3] >> 32, waits = t.value[4] >> 32, sleeps = uint32_t(t.value[4]);
   HOST_CHECK(t.value[5] <= 3 && t.value[5] != 2 && offers >= unsigned(told) && offers >= waits && waits >= sleeps);
   HOST_CHECK(waits >= (t.value[5] & 1) && sleeps >= t.value[5] >> 1 && (told || !t.value[5]));
}

/* One change to what the next draw should see. */
void
Check9::step()
{
   switch (pick(calm_ ? 19 : 24)) {
   case 0: case 1: case 2: case 3: set_constants(); break;
   case 4: case 5: bind_texture(); break;
   case 6: case 7: bind_stream(pick(3)); break;
   case 8:
      now_.indices = any(indices_);
      d3d_->indices(now_.indices->handle, now_.indices->index_size);
      break;
   case 9: bind_declaration(); break;
   case 10: case 11: bind_shaders(); break;
   case 12: case 13: set_state(); break;
   case 14: set_stage(); break;
   case 15: if (chance(40)) bind_target(); break;
   case 16: case 17: case 18: {
      /* Mostly a buffer which is bound. */
      BufferRef *b = chance(30) ? now_.indices : now_.stream[pick(3)].buffer;
      write(b && chance(85) ? *b : chance(30) ? *any(indices_) : *any(vertices_));
      break;
   }
   case 19: if (chance(60)) write_texture(*textures_[pick(6)]); else stretch(); break;
   case 20: if (chance(40)) clear(); break;
   case 21: if (chance(30)) replace(); break;
   case 22: if (chance(60)) chance(50) ? flush() : present(); break;
   default:
      if (chance(25)) {
         const unsigned submissions = pick(4);
         const bool late = chance(80);
         d3d_->then([this, submissions, late] {
            set_latency(submissions);
            late_ = late;
         });
      }
      break;
   }
}

/* Vertices from the start of the bound streams which all of them have, as far
 * as the application knows what is there. */
UINT
Check9::available() const
{
   UINT64 count = 100000;
   for (unsigned i = 0; i < 3; i++) {
      const UINT extent = now_.declaration->extent[i];
      const auto &s = now_.stream[i];
      if (!extent) continue;
      if (!s.buffer || s.offset + extent > s.buffer->valid) return 0;
      const UINT64 have = (s.buffer->valid - s.offset - extent) / s.stride + 1;
      if (now_.declaration->instanced == int(i)) {
         if (have < 16) return 0;
      } else count = std::min(count, have);
   }
   return count;
}

/* All that NVK has made of a shader: what it tells the hardware about it, its
 * code, constants and listings, but not the hashes of what it comes from. */
std::vector<uint8_t>
Check9::machine_code(const Shader &shader)
{
   Device *dev = state();
   /* Its code may still be on its way. */
   const VkShaderEXT handle = shader_variant(const_cast<Shader *>(&shader), shader.variants.at(0).key);
   size_t size = 0;
   std::vector<uint8_t> data;
   if (dev->vk.GetShaderBinaryDataEXT(dev->vkdev, handle, &size, nullptr) == VK_SUCCESS) data.resize(size);
   if (!size || dev->vk.GetShaderBinaryDataEXT(dev->vkdev, handle, &size, data.data()) != VK_SUCCESS)
      error("a pixel shader has no code");
   constexpr size_t digest = 48, digest_size = 32; /* in Mesa's header, over everything behind it */
   if (data.size() > digest + digest_size) std::fill_n(data.begin() + digest, digest_size, 0);
   static const char source[] = "source_blake3: {";
   const auto at = std::search(data.begin(), data.end(), source, source + sizeof(source) - 1);
   std::fill(at, std::find(at, data.end(), '}'), 0);
   return data;
}

/* The name of a pixel shader in the log is that of its version for the vertex
 * shader, although the driver may draw it as it was created if it takes over
 * just what that one writes. */
uint32_t
Check9::pixel_identity(const Shader &pixel, const Shader &vertex)
{
   const auto producer = vertex.legacy->reflection();
   const auto version = legacy9::ShaderSource::link_pixel(pixel.legacy, producer->outputs);
   const auto own = pixel.legacy->identity(), linked = version->identity();
   if (own.size() >= linked.size()) {
      seen.linked++;
      return hash(own.data(), own.size());
   }
   seen.created++;
   const auto known = follows_.emplace(linked, hash(linked.data(), linked.size()));
   if (known.second) {
      using dxbc_spv::ir::IoMap;
      using dxbc_spv::ir::ShaderStage;
      if (!IoMap::checkCompatibility(ShaderStage::eVertex, *producer->outputs, ShaderStage::ePixel,
                                     *pixel.legacy->reflection()->inputs, true))
         error("the pixel shader reads something else than the vertex shader writes");
      auto *dev = d3d_->driver();
      alignas(Shader) char storage[sizeof(Shader)];
      d3d_->check(create_legacy9_shader(state(), version, reinterpret_cast<Shader *>(storage)), "a linked pixel shader");
      if (machine_code(pixel) != machine_code(*reinterpret_cast<Shader *>(storage)))
         error("linking changes the machine code of a pixel shader");
      dev->graphics.pfnDestroyShader(dev->handle(), {storage});
      seen.compared++;
   }
   return known.first->second;
}

/* For a draw which the application makes now. `vertices` has the number of
 * every vertex in the order they are drawn. */
std::shared_ptr<const Drawn>
Check9::drawn(UINT count, const std::vector<uint32_t> &vertices, const Source &streams, const UINT (&strides)[3])
{
   const auto d = std::make_shared<Drawn>();
   d->number = draws_++;
   d->count = count;
   d->instances = now_.instances;
   std::copy(std::begin(strides), std::end(strides), d->strides);
   const DeclarationRef &declaration = *now_.declaration;
   d->instanced = declaration.instanced;
   for (const auto &c : declaration.elements) {
      Drawn::Element e = {c, {}};
      const unsigned bytes = bytes_of(c.Type);
      const bool instance = declaration.instanced == int(c.Stream);
      const unsigned records = instance ? now_.instances : count;
      e.data.resize(size_t(bytes) * records);
      for (unsigned k = 0; k < records; k++) {
         const uint64_t vertex = instance ? k / now_.divisor : vertices[k];
         memcpy(&e.data[k * bytes], streams[c.Stream] + vertex * strides[c.Stream] + c.Offset, bytes);
      }
      d->elements.push_back(std::move(e));
   }
   if (now_.vertex && !declaration.transformed) d->shader[0] = *now_.vertex;
   if (now_.pixel) d->shader[1] = *now_.pixel;
   d->registers = now_;
   for (unsigned i = 0; i < 16; i++)
      if (const TextureRef *t = now_.texture[i]) d->texture[i] = {t->handle, t->levels};
   d->target = now_.target->handle;
   d->depth = now_.depth ? depth_ : nullptr;
   d->width = now_.target->width;
   d->height = now_.target->height;
   d->history = now_.target->history;
   d->depth_history = depth_history_;
   now_.target->history.draw(d->number);
   if (now_.depth) depth_history_.draw(d->number);
   seen.fixed += !d->shader[0].handle || !d->shader[1].handle;
   seen.instanced += now_.instances > 1;
   return d;
}

/* Keeps what the GPU should find of the draw which the driver has just made. */
void
Check9::expect(const Drawn &d)
{
   if (failed()) return; /* answered() may have refused it, and then there are no shaders */
   if (Device9::passing_on && FAILED(d3d_->drawn())) return; /* answered() is about that */
   made_.draws++;
   made_.vertices += uint64_t(d.count) * d.instances;
   Device *dev = state();
   recorded_by(dev);
   ExpectDraw e;
   const UINT count = d.count;
   [[maybe_unused]] const UINT (&strides)[3] = d.strides;
   e.number = d.number;
   e.count = count;
   e.instances = d.instances;
   const auto &signature = *dev->stage[STAGE_VS].shader->legacy->reflection();
   for (uint32_t i = 0; i < signature.attributeCount; i++) {
      const auto &input = signature.attributes[i];
      if (!(dev->stage[STAGE_VS].shader->inputRegisters & 1u << input.location)) continue;
      ExpectAttribute a;
      a.location = input.location;
      const Drawn::Element *element = nullptr;
      for (const auto &c : d.elements)
         if (UINT(c.Usage) == input.usage && c.UsageIndex == input.index) element = &c;
      if (!element) {
         if (input.usage == D3DDECLUSAGE_COLOR && !input.index) {
            a.bytes = 4;
            a.data.assign(4 * count, 0xff);
         } else a.empty = true;
         e.attributes.push_back(std::move(a));
         continue;
      }
      a.bytes = bytes_of(element->Type);
      a.stream = element->Stream;
      a.stride = strides[a.stream];
      e.uploadStride[a.stream] = std::max(e.uploadStride[a.stream], element->Offset + a.bytes);
      a.instance = d.instanced == int(element->Stream);
      a.data = element->data;
      e.attributes.push_back(std::move(a));
   }

   const ShaderRef *application[STAGE_PS + 1] = {};
   if (d.shader[0].handle) application[STAGE_VS] = &d.shader[0];
   if (d.shader[1].handle) application[STAGE_PS] = &d.shader[1];
   for (const Stage s : {STAGE_VS, STAGE_GS, STAGE_PS}) {
      const Shader *shader = dev->stage[s].shader;
      ExpectStage &out = e.stage[s];
      if (!shader) continue;
      out.present = true;
      out.shader = nvk_probe_shader_object(dev->stage[s].bound);
      const ShaderRef *a = application[s];
      if (s != STAGE_GS) {
         const auto identity = shader->legacy->identity();
         out.identity = s == STAGE_PS ? pixel_identity(*shader, *dev->stage[STAGE_VS].shader) :
                                        hash(identity.data(), identity.size());
         if (a && shader->legacy->code() != *a->code)
            error("%s is not the application's shader", stage_name[s]);
      }
      const auto reflection = s == STAGE_GS ? nullptr : shader->legacy->reflection();
      for (uint32_t mask = shader->cbMask; mask; mask &= mask - 1) {
         const unsigned slot = __builtin_ctz(mask);
         ExpectConstants c;
         c.slot = slot;
         if (s == STAGE_GS) {
            c.bytes = 32;
         } else if (slot == unsigned(legacy9::ShaderBuffer::Float) && a) {
            const unsigned side = s == STAGE_PS;
            const unsigned end = a->desc.relative ? 256 : a->desc.constants;
            const auto *values = d.registers.floats[side][0].data();
            c.values.assign(values, values + end * 4);
         } else if (slot == unsigned(legacy9::ShaderBuffer::Float)) {
            c.bytes = 16 * registers_read(shader->legacy->code(), 256);
         } else if (slot == unsigned(legacy9::ShaderBuffer::Int) && a) {
            c.values.assign(d.registers.integer.begin(), d.registers.integer.end());
         } else if (slot == unsigned(legacy9::ShaderBuffer::Bool) && a) {
            c.values.assign(1, d.registers.boolean);
         } else {
            c.bytes = reflection->bufferBytes[slot];
         }
         if (c.bytes || !c.values.empty()) out.constants.push_back(std::move(c));
      }
      if (s != STAGE_PS) continue;
      for (uint32_t mask = shader->samplerMask; mask; mask &= mask - 1) {
         ExpectTexture t = {};
         t.sampler = __builtin_ctz(mask);
         if (!(shader->srvMask[legacy9::shader_texture_slot(t.sampler, 0) / 32] >> legacy9::shader_texture_slot(t.sampler, 0) % 32 & 1))
            continue;
         if (const auto &texture = d.texture[t.sampler]; texture.handle) {
            t.address = address(texture.handle);
            t.levels = texture.levels;
            t.astray = d3d_->astray();
         }
         out.textures.push_back(std::move(t));
      }
   }
   e.target = address(d.target);
   e.depth = d.depth ? address(d.depth) : 0;
   e.width = d.width;
   e.height = d.height;
   e.history = d.history;
   e.depth_history = d.depth_history;
   e.astray = d3d_->astray();
   expected_.push_back(std::move(e));
}

void
Check9::answered(HRESULT hr, HRESULT expected, const char *what, unsigned kind)
{
   const bool waits = d3d_->queued();
   d3d_->heard(hr);
   if (waits && FAILED(d3d_->without_late(hr)))
      error("%s (%u) returned %08x, which is no answer to any draw", what, kind, unsigned(hr));
   d3d_->then([=] {
      const HRESULT answer = waits ? d3d_->drawn() : hr;
      if (waits && memory_failed() && not_made(answer)) return; /* the application will hear of it */
      if (answer != expected) error("%s (%u) returned %08x instead of %08x", what, kind, unsigned(answer), unsigned(expected));
   });
}

/* The first vertex which begins behind the end of stream 0: all declarations
 * have the position there, so no draw can use it. Or the first one of which
 * the streams do not hold everything that the vertex shader of the last draw
 * reads, for which the driver has to get to that. */
UINT
Check9::limit(Reach reach)
{
   if (reach == Beyond) {
      const auto &s = now_.stream[0];
      return (UINT(s.buffer->data.size()) - s.offset + s.stride - 1) / s.stride;
   }
   d3d_->finish();
   const DeclarationRef &d = *now_.declaration;
   const Shader &shader = *state()->stage[STAGE_VS].shader;
   const auto &signature = *shader.legacy->reflection();
   UINT count = UINT32_MAX;
   for (const auto &e : d.elements) {
      if (d.instanced == int(e.Stream)) continue;
      for (uint32_t i = 0; i < signature.attributeCount; i++) {
         const auto &input = signature.attributes[i];
         if (UINT(e.Usage) != input.usage || e.UsageIndex != input.index || !(shader.inputRegisters >> input.location & 1)) continue;
         const auto &s = now_.stream[e.Stream];
         count = std::min(count, (UINT(s.buffer->data.size()) - s.offset - e.Offset - bytes_of(e.Type)) / s.stride + 1);
      }
   }
   return count;
}

/* Draws like one which is allowed but for one thing. Each of them has to be
 * refused for the right reason or to do nothing; the draws which follow show
 * whether one left something behind. */
void
Check9::refused(const D3DDDIARG_DRAWINDEXEDPRIMITIVE &good, uint32_t low, uint32_t high, UINT count, Reach reach)
{
   constexpr UINT most = 0xfffff; /* vertices and primitives, as the caps say */
   const BufferRef &b = *now_.indices;
   auto d = good;
   HRESULT expected = E_INVALIDARG;
   const BufferRef *locked = nullptr;
   const unsigned kind = pick(14);
   if (calm_ && (kind == 7 || kind == 11 || kind == 12)) return;
   switch (kind) {
   case 0: d.PrimitiveCount = 0; expected = S_OK; break;
   case 1: d.PrimitiveCount = most + 1 + pick(1000); expected = D3DERR_INVALIDCALL; break;
   case 2: d.PrimitiveType = D3DPRIMITIVETYPE(chance(50) ? 0 : 7); expected = D3DERR_NOTAVAILABLE; break;
   case 3: d.NumVertices = 0; break;
   case 4: d.NumVertices = most + 2 - d.MinIndex; break;
   case 5: d.StartIndex = UINT(b.data.size()) / b.index_size - count + 1 + pick(3); break;
   case 6: d.StartIndex = UINT32_MAX - pick(200); break;
   case 7: d.BaseVertexIndex = INT(limit(reach) - d.NumVertices + 1) - INT(d.MinIndex); break;
   case 8: d.BaseVertexIndex = -INT(d.MinIndex) - 1 - INT(pick(3)); break;
   case 9: /* The range misses the lowest of the indices, or the highest one. */
      if (high == low) return;
      d.MinIndex = chance(50) ? low + 1 : low;
      d.NumVertices = high - low;
      break;
   case 10: d.MinIndex = most + 1 + pick(10); d.NumVertices = 1; break;
   case 11: case 12:
      locked = kind == 11 ? now_.stream[0].buffer : &b;
      if (locked == held_.buffer) return;
      expected = D3DERR_INVALIDCALL;
      break;
   case 13: d3d_->indices(nullptr, 0); expected = D3DERR_INVALIDCALL; break;
   }
   if (locked) d3d_->lock(locked->handle, 0, 4, Device9::ReadOnly);
   answered(d3d_->ddi.pfnDrawIndexedPrimitive(d3d_->handle, &d), expected, "a wrong indexed draw", kind);
   if (locked) d3d_->unlock(locked->handle);
   if (kind == 13) d3d_->indices(b.handle, b.index_size);
   seen.refused++;
}

void
Check9::refused(const D3DDDIARG_DRAWPRIMITIVE &good, Reach reach)
{
   constexpr UINT most = 0xfffff;
   auto d = good;
   HRESULT expected = E_INVALIDARG;
   const unsigned kind = pick(6);
   if (calm_ && (kind == 3 || kind == 5)) return;
   switch (kind) {
   case 0: d.PrimitiveCount = 0; expected = S_OK; break;
   case 1: d.PrimitiveCount = most + 1 + pick(1000); expected = D3DERR_INVALIDCALL; break;
   case 2: d.PrimitiveType = D3DPRIMITIVETYPE(chance(50) ? 0 : 7); expected = D3DERR_NOTAVAILABLE; break;
   case 3: {
      const UINT count = d.PrimitiveType == D3DPT_POINTLIST ? 1 : d.PrimitiveType == D3DPT_LINELIST || d.PrimitiveType == D3DPT_LINESTRIP ? 2 : 3;
      d.PrimitiveCount = 1;
      d.VStart = limit(reach) - count + 1;
      break;
   }
   case 4: d.VStart = UINT32_MAX - pick(200); break;
   case 5:
      if (now_.stream[0].buffer == held_.buffer) return;
      expected = D3DERR_INVALIDCALL;
      break;
   }
   if (kind == 5) d3d_->lock(now_.stream[0].buffer->handle, 0, 4, Device9::ReadOnly);
   answered(d3d_->ddi.pfnDrawPrimitive(d3d_->handle, &d, nullptr), expected, "a wrong draw", kind);
   if (kind == 5) d3d_->unlock(now_.stream[0].buffer->handle);
   seen.refused++;
}

void
Check9::draw_buffers(D3DPRIMITIVETYPE type, UINT primitives, UINT count)
{
   const bool indexed = now_.indices && type != D3DPT_POINTLIST && (chance(60) || now_.declaration->instanced >= 0);
   if (now_.declaration->instanced >= 0 && !indexed) return;
   const UINT have = available();
   std::vector<uint32_t> vertices(count);
   int64_t base = 0;
   uint32_t low = 0, high = count - 1;
   D3DDDIARG_DRAWINDEXEDPRIMITIVE indexed_draw = {};
   D3DDDIARG_DRAWPRIMITIVE plain_draw = {};
   if (indexed) {
      const BufferRef &b = *now_.indices;
      const UINT size = b.index_size;
      if (uint64_t(count) * size > b.valid) return;
      const UINT start = pick(b.valid / size - count + 1);
      low = UINT32_MAX;
      high = 0;
      for (UINT k = 0; k < count; k++) {
         uint32_t index = 0;
         memcpy(&index, &b.data[(start + k) * size], size);
         low = std::min(low, index);
         high = std::max(high, index);
         vertices[k] = index;
      }
      if (high - low + 1 > have) return;
      /* The range the application declares may be wider than what it uses. */
      const UINT more = pick(have - (high - low)), below = std::min(low, pick(more + 1));
      UINT minimum = low - below, range = high - minimum + 1 + (more - below);
      base = int64_t(pick(have - range + 1)) - minimum;
      if (again_ && base_ + low >= 0 && base_ + high < have) {
         base = base_;
         minimum = low;
         range = high - low + 1;
      }
      base_ = base;
      indexed_draw = {type, INT(base), minimum, range, start, primitives};
      if (chance(10)) refused(indexed_draw, low, high, count, Beyond);
      now_.indices->referred.push_back({start * size, (start + count) * size});
   } else {
      if (count > have) return;
      base = pick(have - count + 1);
      plain_draw = {type, UINT(base), primitives};
      if (chance(10)) refused(plain_draw, Beyond);
      for (UINT k = 0; k < count; k++) vertices[k] = k;
   }
   for (auto &v : vertices) v = uint32_t(v + base);
   Source streams = {};
   UINT strides[3] = {};
   bool locked = held_.buffer && indexed && held_.buffer == now_.indices;
   for (unsigned i = 0; i < 3; i++) {
      const auto &s = now_.stream[i];
      const UINT extent = now_.declaration->extent[i];
      if (!extent) continue;
      locked |= s.buffer == held_.buffer;
      streams[i] = s.buffer->data.data() + s.offset;
      strides[i] = s.stride;
      const bool instance = now_.declaration->instanced == int(i);
      const UINT from = instance ? 0 : UINT(low + base), to = instance ? (now_.instances - 1) / now_.divisor : UINT(high + base);
      s.buffer->referred.push_back({s.offset + from * s.stride, s.offset + to * s.stride + extent});
   }
   seen.locked += locked;
   const auto expected = drawn(count, vertices, streams, strides);
   if (indexed)
      answered(d3d_->ddi.pfnDrawIndexedPrimitive(d3d_->handle, &indexed_draw), S_OK, "DrawIndexedPrimitive");
   else
      answered(d3d_->ddi.pfnDrawPrimitive(d3d_->handle, &plain_draw, nullptr), S_OK, "DrawPrimitive");
   d3d_->then([this, expected] { expect(*expected); });
   if (chance(10)) {
      if (indexed)
         refused(indexed_draw, low, high, count, Readable);
      else
         refused(plain_draw, Readable);
   }
}

/* DrawPrimitiveUP and DrawIndexedPrimitiveUP: the memory belongs to the
 * application again as soon as the call returns. */
void
Check9::draw_user(D3DPRIMITIVETYPE type, UINT primitives, UINT count)
{
   const DeclarationRef &d = *now_.declaration;
   if (d.extent[1] || d.extent[2]) return;
   const UINT stride = (d.extent[0] + 3 + 4 * pick(3)) & ~3u;
   Store data(size_t(stride) * std::max(count, 80u));
   fill(data, 0, data.size(), 0);
   std::vector<uint32_t> vertices(count);
   std::vector<uint16_t> indices(count);
   const bool indexed = type != D3DPT_POINTLIST && chance(50);
   uint32_t low = 80, high = 0;
   for (UINT k = 0; k < count; k++) {
      vertices[k] = indices[k] = indexed ? pick(80) : k;
      low = std::min(low, vertices[k]);
      high = std::max(high, vertices[k]);
   }
   const auto expected = drawn(count, vertices, {data.data(), nullptr, nullptr}, {stride, 0, 0});
   d3d_->user_stream(0, data.data(), stride);
   if (indexed) {
      const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 a = {type, 0, low, high - low + 1, 0, primitives};
      answered(d3d_->ddi.pfnDrawIndexedPrimitive2(d3d_->handle, &a, 2, indices.data(), nullptr), S_OK, "DrawIndexedPrimitive2");
   } else {
      const D3DDDIARG_DRAWPRIMITIVE2 a = {type, 0, primitives};
      answered(d3d_->ddi.pfnDrawPrimitive2(d3d_->handle, &a), S_OK, "DrawPrimitive2");
   }
   d3d_->then([this, expected] { expect(*expected); });
   seen.user++;
   std::fill(data.begin(), data.end(), 0xee);
   std::fill(indices.begin(), indices.end(), 0xeeee);
   const auto &s = now_.stream[0];
   if (s.buffer) d3d_->stream(0, s.buffer->handle, s.offset, s.stride);
}

void
Check9::draw()
{
   /* What a draw needs at least. */
   if (!now_.declaration) bind_declaration();
   while (!now_.declaration->transformed && !now_.vertex) bind_shaders();
   for (unsigned tries = 0; available() < 100; tries++) {
      if (tries == 20) return;
      for (unsigned i = 0; i < 3; i++) if (now_.declaration->extent[i]) bind_stream(i);
   }
   if (!now_.indices) {
      now_.indices = any(indices_);
      d3d_->indices(now_.indices->handle, now_.indices->index_size);
   }
   const bool instanced = now_.declaration->instanced >= 0;
   if (!again_) {
      now_.instances = instanced ? 1 + pick(4) : 1;
      now_.divisor = instanced ? 1 + pick(2) : 0;
   }
   /* Repeating the frequency calls on every draw can hide stale state.
    * A new device starts with both stream frequencies set to one. */
   const UINT rates[2] = {
      instanced ? UINT(D3DSTREAMSOURCE_INDEXEDDATA) | now_.instances : 1,
      instanced ? UINT(D3DSTREAMSOURCE_INSTANCEDATA) | now_.divisor : 1,
   };
   for (unsigned i = 0; i < 2; i++) {
      if (now_.rates[i] == rates[i]) continue;
      d3d_->frequency(i, rates[i]);
      now_.rates[i] = rates[i];
   }
   if (flushing_) flush();
   static const D3DPRIMITIVETYPE types[] = {D3DPT_TRIANGLELIST, D3DPT_TRIANGLELIST, D3DPT_TRIANGLELIST, D3DPT_TRIANGLESTRIP,
                                            D3DPT_TRIANGLEFAN, D3DPT_LINELIST, D3DPT_LINESTRIP, D3DPT_POINTLIST};
   if (!again_ || chance(10)) type_ = types[chance(70) ? 0 : pick(8)];
   const D3DPRIMITIVETYPE type = type_;
   const UINT primitives = 1 + pick(type == D3DPT_TRIANGLELIST ? 33 : 90);
   const UINT count = type == D3DPT_TRIANGLELIST ? primitives * 3 : type == D3DPT_LINELIST ? primitives * 2 :
                      type == D3DPT_LINESTRIP ? primitives + 1 : type == D3DPT_POINTLIST ? primitives : primitives + 2;
   if (count > 100) return;
   if (!instanced && chance(again_ ? 2 : 10)) draw_user(type, primitives, count);
   else draw_buffers(type, primitives, count);
}

/* One draw after the other without any change in between, which a driver can
 * put together. */
void
Check9::pieces()
{
   again_ = true;
   for (unsigned n = 1 + pick(chance(1) ? 1500 : 30); n && !failed(); n--) draw();
   again_ = false;
}

/* Two streams in one buffer. Before every draw the application rewrites a part
 * of one of them without any promise, mostly of the second. */
void
Check9::series()
{
   BufferRef &b = *any(vertices_);
   if (held_.buffer == &b) release();
   if (const UINT first = b.valid, rest = b.data.size() - first; rest) {
      fill(b.data, first, rest, 0);
      memcpy(d3d_->lock(b.handle, first, rest, Device9::Plain), &b.data[first], rest);
      d3d_->unlock(b.handle);
      b.valid = b.data.size();
      b.referred.clear();
   }
   now_.declaration = declarations_[chance(50) ? 1 : 3].get();
   d3d_->check(d3d_->ddi.pfnSetVertexShaderDecl(d3d_->handle, now_.declaration->handle), "SetVertexShaderDecl");
   const UINT half = UINT(b.data.size() / 2) & ~3u;
   for (unsigned i = 0; i < 2; i++) {
      now_.stream[i] = {&b, i * half, 28};
      d3d_->stream(i, b.handle, i * half, 28);
   }
   if (available() < 100) return;
   for (unsigned n = 5 + pick(20); n && !failed(); n--) {
      const UINT first = chance(80) ? half : 0, size = std::min<UINT>(half, 4 * (100 + pick(2000)));
      auto *mapped = static_cast<uint8_t *>(d3d_->lock(b.handle, first, size, Device9::Plain));
      fill(b.data, first, size, 0);
      memcpy(mapped, &b.data[first], size);
      d3d_->unlock(b.handle);
      b.referred.clear();
      seen.moved++;
      draw();
   }
}

void
Check9::work(unsigned seed, unsigned operations)
{
   create();
   bind_target();
   for (unsigned i = 0; i < 3; i++) bind_stream(i);
   for (unsigned i = 0; i < operations && !failed(); i++) {
      if (calm_) {
         calm_--;
      } else if (chance(2)) {
         release();
         calm_ = 10 + pick(150);
      }
      for (unsigned n = pick(4); n; n--) step();
      if (chance(calm_ ? 4 : 20)) query();
      draw();
      if (chance(5)) pieces();
      if (!calm_ && chance(1)) series();
   }
   release();
   d3d_->finish();
   seen.by_others += d3d_->drawn_by_others();
   /* Every other run destroys the device while the last commands are not even
    * submitted. */
   if (!failed() && seed % 2) {
      flush();
      complete_submissions(0);
      for (const QueryRef &q : queries_)
         if (q.ended && !look_at(q)) error("a query has no result, but the GPU is idle");
      if (d3d_->astray()) return; /* and nobody knows what is in the surfaces */
      for (unsigned i = 0; i < targets_.size(); i++)
         same_history(address(targets_[i]->handle), targets_[i]->history, "target", i);
      same_history(address(depth_), depth_history_, "depth buffer", 0);
   }
}

/* The GPU has gone, and the application knows that or not. It may go on for a
 * while. None of that does anything, but all of it has to return, and a Flush
 * and a Present have to tell. */
void
Check9::afterwards()
{
   auto &ddi = d3d_->ddi;
   again_ = false;
   for (unsigned n = pick(40); n && whole_ && !failed(); n--) {
      try {
         step();
         draw();
      } catch (const Gone &) {
      }
   }
   try {
      release();
   } catch (const Gone &) {
   }
   D3DDDIARG_PRESENT1 nothing = {};
   nothing.Flags.ColorFill = 1;
   for (unsigned n = 0; n < 2 && !failed(); n++) {
      const HRESULT flushed = ddi.pfnFlush1(d3d_->handle, 0), presented = ddi.pfnPresent1(d3d_->handle, &nothing);
      if (flushed != D3DDDIERR_DEVICEREMOVED || presented != D3DDDIERR_DEVICEREMOVED)
         wrong("a flush returned 0x%08x and a Present 0x%08x", (unsigned)flushed, (unsigned)presented);
   }
   if (chance(70)) destroy();
}

/* One device with all its objects, whatever becomes of it. */
void
Check9::pass(host::Adapter &adapter, unsigned seed, unsigned operations)
{
   static const Device9::Watch paces[] = {{512, 4096, 30, 0}, {1, 1, 30, 0}, {64, 256, 0, 8}, {1, 64, 200, 40}};
   serial_ = extents_ = 0;
   made_ = {};
   now_ = {};
   calm_ = 0;
   base_ = 0;
   type_ = D3DPT_TRIANGLELIST;
   again_ = whole_ = false;
   traces_ = seed % 3 == 1;
   trace_control(traces_ ? 4 : 0, 1);
   try {
      Device9 device(adapter, threads_allowed_, &paces[seed / 2 % 4]);
      d3d_ = &device;
      made(device.state());
      try {
         work(seed, operations);
      } catch (const Gone &) {
      }
      /* What a call in the queue finds out is told by the next one which waits for it. */
      if (memory_failed() && device.queued() && !told()) {
         try {
            device.flush();
         } catch (const Gone &) {
         }
      }
      if (kernel_gone() || told()) afterwards();
      ended();
   } catch (const Gone &) { /* before there was a device */
   }
   d3d_ = nullptr;
   if (kernel_counters.refused - refused_ > 1)
      wrong("the driver still submits something: %" PRIu64 " times", kernel_counters.refused - refused_);
   if (adapter.state.undrainedDevices)
      wrong("the device could not be taken apart");
   if (!expected_.empty() && !failed() && !unfinished())
      error("%zu draws never reached the GPU", expected_.size());
   forget();
}

void
Check9::run(host::Adapter &adapter, unsigned seed, unsigned operations)
{
   set_pieces<tgd3d::Device>(seed, 0);
   lose_passes(seed, [&] { pass(adapter, seed, operations); });
   for (const bool flushing : {false, true}) {
      if (failed()) return;
      begin_pass(seed, flushing);
      pass(adapter, seed, operations);
      end_pass();
   }
   compare_passes();
}

void
Check9::report() const
{
   const auto &s = seen;
   printf("checked with and without flushes: draws %" PRIu64 " (%" PRIu64 " indexed on the GPU, %" PRIu64 " from user memory, %" PRIu64
          " instanced, %" PRIu64 " with generated shaders), attributes %" PRIu64 " of %" PRIu64 " vertices\n", s.draws, s.indexed,
          s.user, s.instanced, s.fixed, s.attributes, s.vertices);
   printf("constant buffers %" PRIu64 " (%" PRIu64 " in hardware slots, %" PRIu64 " not read), textures %" PRIu64 ", samplers %" PRIu64
          ", texture uploads %" PRIu64 "\n", s.constants, s.promoted, s.unread, s.textures, s.samplers, gpu_.uploads);
   printf("textures and samplers found through handles %" PRIu64 ", through descriptor sets %" PRIu64 "\n",
          gpu_.handles, gpu_.descriptors);
   printf("pixel shaders drawn as created %" PRIu64 ", linked to the vertex shader %" PRIu64 "; %" PRIu64
          " pairs have the same machine code either way\n", s.created, s.linked, s.compared);
   printf("buffer writes %" PRIu64 " (%" PRIu64 " with the promise not to overwrite, %" PRIu64 " discards), draws from locked buffers %" PRIu64
          ", late submissions %" PRIu64 ", rejected or empty draws checked %" PRIu64 ", query results %" PRIu64 "\n", s.moved, s.promises,
          s.discards, s.locked, gpu_.late, s.refused, s.queries);
   printf("frames ended %" PRIu64 ", clears %" PRIu64 ", of parts %" PRIu64 "\n", s.presents, s.clears, s.parts);
   printf("copies with StretchRect %" PRIu64 ", to another format %" PRIu64 "\n", s.stretches, s.conversions);
   if (s.by_others)
      printf("draws which a thread of the driver has made %" PRIu64 ", buffers completed between frames %" PRIu64 "\n",
             s.by_others, s.later);
}

}

int
main(int argc, char **argv)
{
   return StreamCheck::main(argc, argv, [](const char *log, StreamFault fault) {
      return std::unique_ptr<StreamCheck>(new Check9(log, fault));
   });
}
