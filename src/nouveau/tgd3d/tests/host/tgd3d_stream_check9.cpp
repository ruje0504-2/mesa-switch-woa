/* SPDX-License-Identifier: MIT
 *
 * Does the GPU see what Direct3D 9 asked for?
 *
 * Usage: tgd3d-stream-check9 <libvulkan_nouveau.so> <log> [seeds] [operations]
 *                            [with-queue|with-worker] [bind:N|constant:N|state:N]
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
 * stays as it is. Buffers which were made for that may stay locked while the
 * program draws from them and writes more.
 *
 * The Direct3D 9 runtime can call the driver from a thread of its own. The
 * application's calls then wait in a queue, with the exception of locks which
 * the driver grants at once. That happens here with `with-queue`, where the
 * calls get to the driver sooner or later, and with `with-worker`, where such
 * a thread makes them. The log has to be the same as without.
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
#include "../call_queue.h"
#include "host_d3d9.h"
#include "host_stream.h"

#include "tgd3d_legacy9.h"

#include "ir/passes/ir_pass_lower_io.h"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>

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
   bool drawn_locked = false; /* made for draws while it is locked */
   bool async = false;        /* its lock comes from LockAsync */
   bool written = false;      /* maybe by a copy which is still in the queue */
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
struct TargetRef { HANDLE handle = nullptr; TextureRef *texture = nullptr; UINT width = 0, height = 0; };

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
   UINT instances = 1, divisor = 0;
   UINT rates[2] = {1, 1}; /* as last given to SetStreamSourceFreq */
};

/* What Direct3D has when the application draws. By the time the driver gets
 * the call much of that may have changed. */
struct Drawn {
   struct Element {
      UINT usage = 0, index = 0;
      unsigned bytes = 0;
      bool instance = false;
      Store data;             /* of every vertex as drawn, or of every instance */
   };
   unsigned number = 0, count = 0, instances = 1;
   std::vector<Element> elements;
   ShaderRef shader[2];       /* without a handle: the driver makes one */
   Registers registers;
   struct { HANDLE handle = nullptr; Levels levels; } texture[16];
   HANDLE target = nullptr;
   UINT width = 0, height = 0;
};

/* The vertices which a draw cannot use: those from `first` on or, if there are
 * elements, from where the streams do not hold all that the shader reads. */
struct Reach {
   struct Element { UINT usage, index, vertices; };
   UINT first = 0;
   std::vector<Element> elements;
};

/* ------------------------------------------------------------------ */
/* What one draw should find                                            */

struct ExpectAttribute {
   unsigned location = 0, bytes = 0;
   bool empty = false;      /* the declaration does not have it */
   bool instance = false;
   Store data;              /* of every vertex as drawn, or of every instance */
};
struct ExpectConstants {
   unsigned slot = 0, first = 0;    /* byte offset */
   std::vector<uint32_t> values;    /* empty: write down what is there */
   unsigned bytes = 0;
};
struct ExpectTexture { unsigned sampler; uint64_t address; Levels levels; };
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
   ExpectStage stage[STAGE_PS + 1];
   uint64_t target = 0;
   UINT width = 0, height = 0;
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
   Check9(const char *log_path, StreamFault fault) : StreamCheck(log_path, fault) {}
   bool option(const char *name) override;
   void run(host::Adapter &adapter, unsigned seed, unsigned operations) override;
   void report() const override;

private:
   /* Observation */
   void draw_seen(const StreamDraw &d) override;
   void clear_seen(uint32_t value) override;
   /* The driver chooses where a draw finds its vertices and indices, and
    * Direct3D 9 shaders cannot see their numbers. */
   bool comparable(uint32_t method) const override
   {
      return method != NVB197_SET_VERTEX_ID_BASE && method != NVB197_SET_GLOBAL_BASE_VERTEX_INDEX &&
             method != NVB197_SET_INDEX_BUFFER_E && method != NVB197_SET_INDEX_BUFFER_F;
   }
   void check_attribute(const StreamDraw &d, const ExpectAttribute &a);
   void check_stage(const ExpectStage &e, unsigned stage);

   /* Calls to the driver. Those which return nothing may wait in the queue. */
   void call(std::function<void()> ddi);
   template<typename... P, typename... A> void call(void (Device9::*f)(P...), A... args)
   {
      call([=] { (d3d_->*f)(args...); });
   }
   template<typename Args> void call(HostSet<Args> D3DDDI_DEVICEFUNCS::*f, const Args &args, const char *what)
   {
      call([=] { d3d_->check((d3d_->ddi.*f)(d3d_->handle, &args), what); });
   }
   void call(HostObject D3DDDI_DEVICEFUNCS::*f, HANDLE object, const char *what)
   {
      call([=] { d3d_->check((d3d_->ddi.*f)(d3d_->handle, object), what); });
   }
   /* For the others: the driver has got everything before. */
   Device9 &driver()
   {
      calls_->finish();
      return *d3d_;
   }
   bool queued() const { return calls_->kind() != CallQueue::None; }
   uint8_t *lock(BufferRef &b, UINT first, UINT bytes, Device9::Lock kind, bool drawn);
   void unlock(BufferRef &b);

   /* Objects */
   uint32_t word() { return ++serial_ << 12 | (serial_ & 0xfff); }
   void fill(Store &data, UINT first, UINT bytes, UINT index_size);
   std::unique_ptr<BufferRef> new_buffer(UINT index_size);
   std::unique_ptr<TextureRef> new_texture(bool target);
   std::unique_ptr<ShaderRef> new_shader(bool pixel);
   std::unique_ptr<DeclarationRef> new_declaration(unsigned kind);
   void create();
   void replace();
   void forget();

   /* Workload */
   void step();
   void write(BufferRef &b);
   void release();
   void write_texture(TextureRef &t);
   void bind_stream(unsigned slot);
   void bind_declaration();
   void bind_shaders();
   void bind_texture();
   void bind_target();
   void set_constants();
   void set_state();
   void set_stage();
   void query();
   void draw();
   void series();
   void draw_buffers(D3DPRIMITIVETYPE type, UINT primitives, UINT count);
   void refused(const D3DDDIARG_DRAWINDEXEDPRIMITIVE &good, uint32_t low, uint32_t high, UINT count, const Reach &reach);
   void refused(const D3DDDIARG_DRAWPRIMITIVE &good, const Reach &reach);
   Reach beyond() const;
   Reach readable() const;
   UINT limit(const Reach &reach) const;
   void draw_user(D3DPRIMITIVETYPE type, UINT primitives, UINT count);
   using Source = std::array<const uint8_t *, 3>;
   std::shared_ptr<const Drawn> drawn(UINT count, const std::vector<uint32_t> &vertices, const Source &streams,
                                      const UINT (&strides)[3]);
   void expect(const Drawn &d);
   uint32_t pixel_identity(const Shader &pixel, const Shader &vertex);
   std::vector<uint8_t> machine_code(const Shader &shader);
   UINT available() const;
   Device *state() const { return static_cast<legacy9::LegacyDevice *>(d3d_->handle)->slot.state; }
   static uint64_t address(HANDLE surface)
   {
      return nvk_probe_image_address(R(static_cast<legacy9::Surface *>(surface)->resource())->storage.image);
   }

   struct {
      uint64_t draws, vertices, attributes, constants, promoted, unread, textures, samplers, indexed, user, moved, promises,
         discards, instanced, fixed, refused, queries, created, linked, compared, locked, granted, waited;
   } seen = {};

   Device9 *d3d_ = nullptr;
   CallQueue::Kind kind_ = CallQueue::None;
   CallQueue *calls_ = nullptr;
   std::mt19937 pace_;       /* of the queue, so that everything else is the same without */
   bool resting_ = false;
   size_t longest_ = 0;
   /* The runtime asks for the results of queries itself, whatever its thread
    * does. What this program looks at after a draw must not change then. */
   std::mutex observing_;
   State now_;
   uint32_t serial_ = 0, extents_ = 0;
   uint64_t draws_expected_ = 0;
   std::deque<ExpectDraw> expected_;
   std::vector<std::unique_ptr<BufferRef>> vertices_, indices_;
   std::vector<std::unique_ptr<TextureRef>> textures_;
   std::vector<std::unique_ptr<ShaderRef>> shaders_[2];
   std::map<std::vector<uint8_t>, uint32_t> follows_; /* pixel shaders drawn as created */
   std::vector<std::unique_ptr<DeclarationRef>> declarations_;
   std::vector<std::unique_ptr<TargetRef>> targets_;
   HANDLE depth_ = nullptr;
   struct QueryRef {
      HANDLE handle = nullptr;
      std::shared_ptr<std::atomic<unsigned>> waiting; /* so many calls to begin or end it */
      bool active = false, ended = false;
      uint64_t draws = 0;    /* until it ended */
      uint64_t vertices = 0; /* drawn while it was active */
   };
   QueryRef new_query() { return {driver().occlusion_query(), std::make_shared<std::atomic<unsigned>>(0)}; }
   void issue(const QueryRef &q, bool begin);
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
   log("clear %x\n", v);
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, R_ENABLE))
      write_surface(model_->address3d(NVB197_SET_COLOR_TARGET_A(NVVAL_GET(v, NVB197, CLEAR_SURFACE, MRT_SELECT))), "a clear");
   state_seen(nullptr);
}

/* Follows one attribute of all vertices the way the vertex fetch unit does. */
void
Check9::check_attribute(const StreamDraw &d, const ExpectAttribute &a)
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
   const uint32_t divisor = reg(NVB197_SET_VERTEX_STREAM_INSTANCE_A(stream)) ?
                               reg(NVB197_SET_VERTEX_STREAM_A_FREQUENCY(stream)) : 0;
   if (a.instance != (divisor != 0)) {
      error("attribute %u steps by %s", a.location, divisor ? "instance" : "vertex");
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
         if (!t.levels[l]->texels.empty() && !same(address, l, 0, *t.levels[l], what))
            return;
      }
   }
   slots_done(e.shader, stage_name[s]);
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
   if (d.count != e.count || d.instances != e.instances)
      error("%u vertices and %u instances, Direct3D drew %u and %u", d.count, d.instances, e.count, e.instances);
   seen.indexed += d.indexed;
   for (const ExpectAttribute &a : e.attributes)
      check_attribute(d, a);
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
   write_surface(target, "the render target");
   if (!bindings_->error.empty())
      error("%s", bindings_->error.c_str());
   state_seen(&d);
   expected_.pop_front();
   executed_++;
   seen.draws++;
}

/* ------------------------------------------------------------------ */
/* Calls                                                                */

bool
Check9::option(const char *name)
{
   if (!strcmp(name, "with-queue")) kind_ = CallQueue::Later;
   else if (!strcmp(name, "with-worker")) kind_ = CallQueue::Thread;
   else return false;
   return true;
}

void
Check9::call(std::function<void()> ddi)
{
   calls_->call(std::move(ddi));
   if (calls_->kind() != CallQueue::Later) return;
   if (!(pace_() % 50)) resting_ = !resting_;
   for (unsigned n = resting_ ? 0 : pace_() % 4; n; n--) calls_->step();
}

/* What Lock() of a buffer returns. The runtime asks for one which does not have
 * to wait for its queue, and empties that if there is none. */
uint8_t *
Check9::lock(BufferRef &b, UINT first, UINT bytes, Device9::Lock kind, bool drawn)
{
   const bool discard = kind == Device9::Discard;
   if (!queued() || !d3d_->ddi.pfnLockAsync)
      return static_cast<uint8_t *>(driver().lock(b.handle, first, bytes, kind, drawn));
   /* It knows of copies, too. */
   if (b.written && !discard) calls_->finish();
   b.written = false;
   D3DDDIARG_LOCKASYNC args = {};
   args.hResource = b.handle;
   args.Range = {first, bytes};
   args.Flags.RangeValid = 1;
   args.Flags.NoOverwrite = kind == Device9::NoOverwrite;
   args.Flags.Discard = discard;
   b.async = SUCCEEDED(d3d_->ddi.pfnLockAsync(d3d_->handle, &args));
   (b.async ? seen.granted : seen.waited)++;
   if (!b.async) return static_cast<uint8_t *>(driver().lock(b.handle, first, bytes, kind, drawn));
   if (kind != Device9::NoOverwrite && !discard) error("LockAsync grants a lock which has to wait");
   if ((args.hCookie != nullptr) != discard) error("LockAsync returns %s", discard ? "no cookie" : "a cookie for nothing");
   auto *mapped = static_cast<uint8_t *>(args.pSurfData);
   if (discard) {
      /* Other memory, in which there can be anything. Here it is what Lock()
       * would have left, for the sake of the log. */
      memcpy(mapped - first, b.data.data(), b.data.size());
      const D3DDDIARG_RENAME rename = {b.handle, 0, args.hCookie};
      call(&D3DDDI_DEVICEFUNCS::pfnRename, rename, "Rename");
   }
   return mapped;
}

void
Check9::unlock(BufferRef &b)
{
   if (b.async) {
      const D3DDDIARG_UNLOCKASYNC args = {b.handle};
      d3d_->check(d3d_->ddi.pfnUnlockAsync(d3d_->handle, &args), "UnlockAsync");
   } else {
      call(&Device9::unlock, b.handle);
   }
   b.async = false;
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
   const bool dynamic = chance(60);
   if (!dynamic || chance(30)) fill(b->data, 0, b->data.size(), index_size);
   const void *initial = chance(80) ? b->data.data() : nullptr;
   if (!initial) std::fill(b->data.begin(), b->data.end(), 0);
   b->drawn_locked = chance(50);
   b->handle = index_size ? driver().index_buffer(b->data.size(), dynamic, initial, index_size, b->drawn_locked) :
                            driver().vertex_buffer(b->data.size(), dynamic, initial, b->drawn_locked);
   return b;
}

std::unique_ptr<TextureRef>
Check9::new_texture(bool target)
{
   Device9 &d3d = driver();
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
      d3d.check(d3d.ddi.pfnCreateResource2(d3d.handle, &d), "CreateResource(texture target)");
      t->handle = d.hResource;
      t->levels.push_back(std::make_shared<Level>(Level{width, height, {}}));
      return t;
   }
   const UINT levels = 1 + pick(4);
   std::vector<D3DDDI_SURFACEINFO> info;
   for (UINT l = 0; l < levels; l++) {
      auto level = std::make_shared<Level>(Level{std::max(1u, width >> l), std::max(1u, height >> l), {}});
      level->texels.resize(level->width * level->height);
      for (auto &w : level->texels) w = word();
      t->levels.push_back(std::move(level));
   }
   for (const auto &l : t->levels) info.push_back({l->width, l->height, 1, l->texels.data(), l->width * 4, 0});
   D3DDDIARG_CREATERESOURCE2 d = {};
   d.Format = chance(70) ? D3DDDIFMT_A8R8G8B8 : D3DDDIFMT_X8R8G8B8;
   d.Pool = D3DDDIPOOL_VIDEOMEMORY;
   d.pSurfList = info.data();
   d.SurfCount = d.MipLevels = levels;
   d.Flags.Texture = 1;
   d3d.check(d3d.ddi.pfnCreateResource2(d3d.handle, &d), "CreateResource(texture)");
   t->handle = d.hResource;
   return t;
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
      s->handle = driver().pixel_shader(*s->code);
   } else {
      static const UINT constants[] = {4, 5, 12, 40, 200};
      s->desc.constants = constants[pick(5)];
      s->desc.color = chance(80);
      s->desc.coordinates = chance(80);
      s->desc.relative = chance(20);
      s->desc.loop = chance(30);
      s->code = std::make_shared<std::vector<UINT>>(assemble9_vertex(s->desc));
      s->handle = driver().vertex_shader(*s->code);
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
   Device9 &d3d = driver();
   d3d.check(d3d.ddi.pfnCreateVertexShaderDecl(d3d.handle, &args, v.data()), "CreateVertexShaderDecl");
   r->handle = args.ShaderHandle;
   return r;
}

void
Check9::create()
{
   for (unsigned i = 0; i < 7; i++) vertices_.push_back(new_buffer(0));
   for (unsigned i = 0; i < 4; i++) indices_.push_back(new_buffer(i % 2 ? 4 : 2));
   for (unsigned i = 0; i < 8; i++) textures_.push_back(new_texture(i >= 6));
   for (unsigned i = 0; i < 6; i++) shaders_[0].push_back(new_shader(false));
   for (unsigned i = 0; i < 6; i++) shaders_[1].push_back(new_shader(true));
   for (unsigned i = 0; i < 6; i++) declarations_.push_back(new_declaration(i));
   for (const auto &size : {std::make_pair(160u, 120u), std::make_pair(200u, 100u), std::make_pair(64u, 64u)}) {
      auto t = std::make_unique<TargetRef>();
      t->width = size.first;
      t->height = size.second;
      t->handle = driver().surface(t->width, t->height, D3DDDIFMT_X8R8G8B8, true);
      targets_.push_back(std::move(t));
   }
   for (const auto &texture : textures_) {
      if (!texture->target) continue;
      auto t = std::make_unique<TargetRef>();
      t->width = texture->levels[0]->width;
      t->height = texture->levels[0]->height;
      t->handle = texture->handle;
      t->texture = texture.get();
      targets_.push_back(std::move(t));
   }
   depth_ = driver().surface(DEPTH_WIDTH, DEPTH_HEIGHT, D3DDDIFMT_D24S8, false);
   for (unsigned i = 0; with_queries_ && i < 4; i++) queries_.push_back(new_query());
}

/* Destroys an object, usually while the GPU still needs it. */
void
Check9::replace()
{
   const auto destroy = [this](HANDLE h) { call(&D3DDDI_DEVICEFUNCS::pfnDestroyResource, h, "DestroyResource"); };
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
      auto &t = textures_[pick(6)];
      for (auto &bound : now_.texture) if (bound == t.get()) bound = nullptr;
      destroy(t->handle);
      t = new_texture(false);
      break;
   }
   case 4: {
      const bool pixel = chance(50);
      auto &s = shaders_[pixel][pick(shaders_[pixel].size())];
      ShaderRef *&bound = pixel ? now_.pixel : now_.vertex;
      if (bound == s.get()) bound = nullptr;
      call(pixel ? &D3DDDI_DEVICEFUNCS::pfnDeletePixelShader : &D3DDDI_DEVICEFUNCS::pfnDeleteVertexShaderFunc, s->handle, "DeleteShader");
      s = new_shader(pixel);
      break;
   }
   default: {
      const unsigned kind = pick(declarations_.size());
      auto &d = declarations_[kind];
      if (now_.declaration == d.get()) now_.declaration = nullptr;
      call(&D3DDDI_DEVICEFUNCS::pfnDeleteVertexShaderDecl, d->handle, "DeleteVertexShaderDecl");
      d = new_declaration(kind);
      break;
   }
   }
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
   queries_.clear();
   expected_.clear();
   held_ = {};
}

/* ------------------------------------------------------------------ */
/* Workload                                                             */

void
Check9::release()
{
   if (held_.buffer) unlock(*held_.buffer);
   held_ = {};
}

void
Check9::write(BufferRef &b)
{
   const UINT size = b.data.size(), unit = b.index_size ? b.index_size : 4;
   const auto range = [&](UINT limit) {
      const UINT bytes = std::min(size, unit * (1 + pick(std::min(limit, size) / unit)));
      return std::make_pair(pick((size - bytes) / unit + 1) * unit, bytes);
   };
   const auto put = [&](uint8_t *mapped, UINT base, UINT first, UINT bytes) {
      fill(b.data, first, bytes, b.index_size);
      memcpy(mapped + (first - base), &b.data[first], bytes);
   };
   const auto locked = [&](UINT first, UINT bytes, Device9::Lock kind) {
      auto *mapped = lock(b, first, bytes, kind, b.drawn_locked);
      if (memcmp(mapped, &b.data[first], bytes))
         error("a lock of a buffer does not return its contents");
      return mapped;
   };
   /* Most locks end at once. */
   const auto done = [&](const std::pair<UINT, UINT> &lock, uint8_t *mapped, bool writes) {
      if (!held_.buffer && b.drawn_locked && chance(30)) held_ = {&b, mapped, lock.first, lock.second, writes};
      else unlock(b);
   };
   seen.moved++;
   if (held_.buffer == &b) {
      /* Draws may go on reading what they were given. */
      const UINT bytes = unit * (1 + pick(held_.bytes / unit));
      const UINT first = held_.first + pick((held_.bytes - bytes) / unit + 1) * unit;
      if (held_.writes && !b.refers(first, first + bytes)) put(held_.mapped, held_.first, first, bytes);
      if (chance(40)) release();
      return;
   }
   switch (pick(10)) {
   case 0: case 1: case 2: case 3: {
      /* Append: keep what draws may still read, whatever the lock covers. */
      const auto lock = range(chance(80) ? 4000 : size);
      auto *mapped = locked(lock.first, lock.second, Device9::NoOverwrite);
      for (unsigned i = 0; i < 4; i++) {
         const UINT bytes = unit * (1 + pick(lock.second / unit));
         const UINT first = lock.first + pick((lock.second - bytes) / unit + 1) * unit;
         if (!b.refers(first, first + bytes)) {
            put(mapped, lock.first, first, bytes);
            seen.promises++;
         }
      }
      done(lock, mapped, true);
      return;
   }
   case 4: case 5: {
      /* Contents become undefined; this driver keeps them. */
      const auto lock = chance(50) ? std::make_pair(0u, size) : range(size);
      auto *mapped = locked(lock.first, lock.second, Device9::Discard);
      const UINT bytes = unit * (1 + pick(lock.second / unit));
      put(mapped, lock.first, lock.first, bytes);
      done(lock, mapped, true);
      seen.discards++;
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
         u.hResource = b.handle;
         u.DstBox = {lock.first, 0, lock.first + lock.second, 1, 0, 1};
         u.Flags.BoxValid = 1;
         call([this, u, source = Store(&b.data[lock.first], &b.data[lock.first] + lock.second)]() mutable {
            u.pSysMemUP = source.data();
            d3d_->check(d3d_->ddi.pfnUpdateSubresourceUP(d3d_->handle, &u), "UpdateSubresourceUP");
         });
         b.written = true;
         return; /* not a lock */
      }
   default: {
      BufferRef &from = b.index_size ? *any(indices_) : *any(vertices_);
      if (from.index_size != b.index_size || &from == held_.buffer) return;
      const UINT bytes = unit * (1 + pick(std::min<UINT>(4000, std::min(size, UINT(from.data.size()))) / unit));
      const UINT src = pick((from.data.size() - bytes) / unit + 1) * unit, dst = pick((size - bytes) / unit + 1) * unit;
      const D3DDDIARG_BUFFERBLT1 c = {b.handle, from.handle, dst, {src, bytes}, 0};
      call(&D3DDDI_DEVICEFUNCS::pfnBufBlt1, c, "BufBlt1");
      memmove(&b.data[dst], &from.data[src], bytes);
      from.referred.push_back({src, src + bytes});
      b.written = true;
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
   if (queued() && d3d_->ddi.pfnLockAsync) {
      D3DDDIARG_LOCKASYNC args = {};
      args.hResource = t.handle;
      args.SubResourceIndex = l;
      args.Area = r;
      args.Flags.AreaValid = 1;
      args.Flags.Discard = d.Flags.Discard;
      if (d3d_->ddi.pfnLockAsync(d3d_->handle, &args) != E_NOTIMPL) error("LockAsync grants a lock of a texture");
   }
   Device9 &d3d = driver();
   d3d.check(d3d.ddi.pfnLock(d3d.handle, &d), "Lock(texture)");
   for (LONG y = r.top; y < r.bottom; y++) {
      auto *row = reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(d.pSurfData) + (y - r.top) * d.Pitch);
      for (LONG x = r.left; x < r.right; x++)
         row[x - r.left] = level.texels[y * level.width + x] = word();
   }
   D3DDDIARG_UNLOCK u = {};
   u.hResource = t.handle;
   u.SubResourceIndex = l;
   call(&D3DDDI_DEVICEFUNCS::pfnUnlock, u, "Unlock(texture)");
   t.levels[l] = changed;
}

void
Check9::bind_stream(unsigned slot)
{
   auto &s = now_.stream[slot];
   /* At times the same buffer as another stream. */
   s.buffer = chance(25) && now_.stream[(slot + 1) % 3].buffer ? now_.stream[(slot + 1) % 3].buffer : any(vertices_);
   s.stride = 4 * (7 + pick(6));
   s.offset = chance(50) ? 0 : 4 * pick(std::min<UINT>(500, s.buffer->data.size() / 8));
   call(&Device9::stream, slot, s.buffer->handle, s.offset, s.stride);
}

void
Check9::bind_declaration()
{
   now_.declaration = any(declarations_);
   call(&D3DDDI_DEVICEFUNCS::pfnSetVertexShaderDecl, now_.declaration->handle, "SetVertexShaderDecl");
}

void
Check9::bind_shaders()
{
   if (chance(50)) {
      now_.vertex = chance(90) ? any(shaders_[0]) : nullptr;
      call(&D3DDDI_DEVICEFUNCS::pfnSetVertexShaderFunc, now_.vertex ? now_.vertex->handle : nullptr, "SetVertexShaderFunc");
   } else {
      now_.pixel = chance(75) ? any(shaders_[1]) : nullptr;
      call(&D3DDDI_DEVICEFUNCS::pfnSetPixelShader, now_.pixel ? now_.pixel->handle : nullptr, "SetPixelShader");
   }
}

void
Check9::bind_texture()
{
   const unsigned stage = chance(90) ? pick(5) : pick(16);
   TextureRef *t = chance(90) ? any(textures_) : nullptr;
   if (t && now_.target && now_.target->texture == t) return;
   now_.texture[stage] = t;
   call(&Device9::bind_texture, stage, t ? t->handle : nullptr);
}

void
Check9::bind_target()
{
   now_.target = any(targets_);
   for (unsigned i = 0; i < 16; i++) {
      if (now_.target->texture && now_.texture[i] == now_.target->texture) {
         now_.texture[i] = nullptr;
         call(&Device9::bind_texture, i, nullptr);
      }
   }
   call(&Device9::target, now_.target->handle, chance(80) ? depth_ : nullptr);
   call(&Device9::viewport, now_.target->width, now_.target->height, 0, 0);
}

void
Check9::set_constants()
{
   if (chance(10)) {
      now_.integer = {pick(4), pick(4), pick(4), ++serial_};
      call([this, value = now_.integer] {
         const D3DDDIARG_SETVERTEXSHADERCONSTI d = {0, 1};
         d3d_->check(d3d_->ddi.pfnSetVertexShaderConstI(d3d_->handle, &d, reinterpret_cast<const INT *>(value.data())),
                     "SetVertexShaderConstI");
      });
      return;
   }
   if (chance(10)) {
      const BOOL value = pick(3); /* any value but zero is true */
      now_.boolean = value != 0;
      call([=] {
         const D3DDDIARG_SETVERTEXSHADERCONSTB d = {0, 1};
         d3d_->check(d3d_->ddi.pfnSetVertexShaderConstB(d3d_->handle, &d, &value), "SetVertexShaderConstB");
      });
      return;
   }
   const unsigned stage = chance(40);
   const UINT limit = stage ? 32 : 256;
   const UINT count = 1 + pick(chance(80) ? 8 : limit), first = pick(chance(70) ? std::min(24u, limit - count + 1) : limit - count + 1);
   std::vector<uint32_t> values(count * 4);
   for (UINT i = 0; i < count * 4; i++)
      values[i] = chance(20) ? now_.floats[stage][first + i / 4][i % 4] : 0x3f000000u | (++serial_ & 0x7fffff);
   memcpy(now_.floats[stage][first].data(), values.data(), values.size() * 4);
   call([=] {
      if (stage) d3d_->ps_constants(first, count, values.data());
      else d3d_->vs_constants(first, count, values.data());
   });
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
   call(&Device9::state, D3DRENDERSTATETYPE(c.state), c.values[pick(c.values.size())]);
   if (chance(10)) {
      const UINT w = now_.target->width, h = now_.target->height, x = pick(w / 2), y = pick(h / 2);
      const UINT width = w - x - pick(w / 4), height = h - y - pick(h / 4);
      call(&Device9::viewport, width, height, x, y);
   }
   if (chance(10)) {
      const RECT r = {LONG(pick(20)), LONG(pick(20)), LONG(20 + pick(44)), LONG(20 + pick(44))};
      if (now_.target->width >= 64 && now_.target->height >= 64)
         call(&D3DDDI_DEVICEFUNCS::pfnSetScissorRect, r, "SetScissorRect");
   }
   if (chance(10)) {
      const D3DDDIARG_SETCLIPPLANE p = {pick(3), {1, 0, 0, float(pick(4))}};
      call(&D3DDDI_DEVICEFUNCS::pfnSetClipPlane, p, "SetClipPlane");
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
   const UINT stage = pick(3);
   call(&Device9::stage, stage, c.state, c.values[pick(c.values.size())]);
}

void
Check9::issue(const QueryRef &q, bool begin)
{
   ++*q.waiting;
   call([this, begin, handle = q.handle, waiting = q.waiting] {
      d3d_->issue(handle, begin);
      --*waiting;
   });
}

/* Compares the result, if there is one, which only a query that has ended can
 * have, and not before the GPU has done all that came before its end. The model
 * of the GPU counts a sample for each vertex. The application may ask as often
 * as it likes. While the driver has not even been told of the end it may have
 * the result of the time before, or none. */
bool
Check9::look_at(const QueryRef &q)
{
   const bool known = !*q.waiting;
   DWORD samples = 0xcdcdcdcd;
   const D3DDDIARG_GETQUERYDATA args = {q.handle, &samples};
   HRESULT hr;
   {
      std::lock_guard<std::mutex> between(observing_);
      hr = d3d_->ddi.pfnGetQueryData(d3d_->handle, &args);
   }
   if (hr != S_FALSE && (hr != S_OK || (known && q.active)))
      error("a query which %s reported 0x%08x", q.active ? "is active" : "has ended", unsigned(hr));
   if (hr != S_OK || !known) return false;
   if (executed_ < q.draws)
      error("a query was ready after %" PRIu64 " of %" PRIu64 " draws", executed_.load(), q.draws);
   if (samples != DWORD(q.vertices))
      error("a query counted %u of %" PRIu64 " samples", unsigned(samples), q.vertices);
   seen.queries++;
   return !failed();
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
      if (!q.active) q.vertices = 0;
      q.active = false;
      q.ended = true;
      q.draws = draws_expected_;
   } else if (action < 95) {
      issue(q, true);
      q = {q.handle, q.waiting, true};
   } else {
      call(&D3DDDI_DEVICEFUNCS::pfnDestroyQuery, q.handle, "DestroyQuery");
      q = new_query();
   }
}

/* One change to what the next draw should see. */
void
Check9::step()
{
   switch (pick(24)) {
   case 0: case 1: case 2: case 3: set_constants(); break;
   case 4: case 5: bind_texture(); break;
   case 6: case 7: bind_stream(pick(3)); break;
   case 8:
      now_.indices = any(indices_);
      call(&Device9::indices, now_.indices->handle, now_.indices->index_size);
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
   case 19: write_texture(*textures_[pick(6)]); break;
   case 20: if (chance(40)) call(&Device9::clear, ++serial_, false); break;
   case 21: if (chance(30)) replace(); break;
   case 22: if (chance(30)) call(&Device9::flush); break;
   default:
      if (chance(25)) {
         const unsigned submissions = pick(4);
         const bool late = chance(80);
         call([=] {
            set_latency(submissions);
            late_ = late;
         });
      }
      break;
   }
}

/* Vertices from the start of the bound streams which all of them have. */
UINT
Check9::available() const
{
   UINT64 count = 100000;
   for (unsigned i = 0; i < 3; i++) {
      const UINT extent = now_.declaration->extent[i];
      const auto &s = now_.stream[i];
      if (!extent) continue;
      if (!s.buffer || s.offset + extent > s.buffer->data.size()) return 0;
      const UINT64 have = (s.buffer->data.size() - s.offset - extent) / s.stride + 1;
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
      auto *dev = static_cast<legacy9::LegacyDevice *>(d3d_->handle);
      alignas(Shader) char storage[sizeof(Shader)];
      d3d_->check(create_legacy9_shader(state(), version, reinterpret_cast<Shader *>(storage)), "a linked pixel shader");
      if (machine_code(pixel) != machine_code(*reinterpret_cast<Shader *>(storage)))
         error("linking changes the machine code of a pixel shader");
      dev->graphics.pfnDestroyShader(dev->handle(), {storage});
      seen.compared++;
   }
   return known.first->second;
}

/* For a draw the application makes now. `vertices` has the number of every
 * vertex in the order they are drawn. */
std::shared_ptr<const Drawn>
Check9::drawn(UINT count, const std::vector<uint32_t> &vertices, const Source &streams, const UINT (&strides)[3])
{
   const auto d = std::make_shared<Drawn>();
   d->number = draws_++;
   d->count = count;
   d->instances = now_.instances;
   const DeclarationRef &declaration = *now_.declaration;
   for (const auto &c : declaration.elements) {
      Drawn::Element e;
      e.usage = c.Usage;
      e.index = c.UsageIndex;
      e.bytes = bytes_of(c.Type);
      e.instance = declaration.instanced == int(c.Stream);
      const unsigned records = e.instance ? now_.instances : count;
      e.data.resize(size_t(e.bytes) * records);
      for (unsigned k = 0; k < records; k++) {
         const uint64_t vertex = e.instance ? k / now_.divisor : vertices[k];
         memcpy(&e.data[k * e.bytes], streams[c.Stream] + vertex * strides[c.Stream] + c.Offset, e.bytes);
      }
      d->elements.push_back(std::move(e));
   }
   if (now_.vertex && !declaration.transformed) d->shader[0] = *now_.vertex;
   if (now_.pixel) d->shader[1] = *now_.pixel;
   d->registers = now_;
   for (unsigned i = 0; i < 16; i++)
      if (const TextureRef *t = now_.texture[i]) d->texture[i] = {t->handle, t->levels};
   d->target = now_.target->handle;
   d->width = now_.target->width;
   d->height = now_.target->height;
   for (QueryRef &q : queries_)
      if (q.active) q.vertices += uint64_t(count) * now_.instances;
   seen.fixed += !d->shader[0].handle || !d->shader[1].handle;
   seen.instanced += now_.instances > 1;
   draws_expected_++;
   return d;
}

/* Keeps what the GPU should find of the draw which the driver has just made. */
void
Check9::expect(const Drawn &d)
{
   std::lock_guard<std::mutex> between(observing_);
   Device *dev = state();
   ExpectDraw e;
   e.number = d.number;
   e.count = d.count;
   e.instances = d.instances;
   const auto &signature = *dev->stage[STAGE_VS].shader->legacy->reflection();
   for (uint32_t i = 0; i < signature.attributeCount; i++) {
      const auto &input = signature.attributes[i];
      if (!(dev->stage[STAGE_VS].shader->inputRegisters & 1u << input.location)) continue;
      ExpectAttribute a;
      a.location = input.location;
      const Drawn::Element *element = nullptr;
      for (const auto &c : d.elements)
         if (c.usage == input.usage && c.index == input.index) element = &c;
      if (element) {
         a.bytes = element->bytes;
         a.instance = element->instance;
         a.data = element->data;
      } else if (input.usage == D3DDECLUSAGE_COLOR && !input.index) {
         a.bytes = 4;
         a.data.assign(4 * d.count, 0xff);
      } else {
         a.empty = true;
      }
      e.attributes.push_back(std::move(a));
   }

   const ShaderRef *application[STAGE_PS + 1] = {};
   if (d.shader[0].handle) application[STAGE_VS] = &d.shader[0];
   if (d.shader[1].handle) application[STAGE_PS] = &d.shader[1];
   for (const Stage s : {STAGE_VS, STAGE_GS, STAGE_PS}) {
      const Shader *shader = dev->stage[s].shader;
      ExpectStage &out = e.stage[s];
      if (!shader) continue;
      const VkShaderStageFlagBits bit = s == STAGE_VS ? VK_SHADER_STAGE_VERTEX_BIT : s == STAGE_GS ? VK_SHADER_STAGE_GEOMETRY_BIT :
                                                                                                    VK_SHADER_STAGE_FRAGMENT_BIT;
      out.present = true;
      out.shader = nvk_probe_bound_shader(dev->cmd, bit);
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
         }
         out.textures.push_back(std::move(t));
      }
   }
   e.target = address(d.target);
   e.width = d.width;
   e.height = d.height;
   expected_.push_back(std::move(e));
}

/* From the first vertex which begins behind the end of stream 0. All
 * declarations have the position there, so no draw can use it. */
Reach
Check9::beyond() const
{
   const auto &s = now_.stream[0];
   return {(UINT(s.buffer->data.size()) - s.offset + s.stride - 1) / s.stride, {}};
}

/* The streams hold so many vertices of each element. */
Reach
Check9::readable() const
{
   const DeclarationRef &d = *now_.declaration;
   Reach r;
   for (const auto &e : d.elements) {
      if (d.instanced == int(e.Stream)) continue;
      const auto &s = now_.stream[e.Stream];
      r.elements.push_back({e.Usage, e.UsageIndex, (UINT(s.buffer->data.size()) - s.offset - e.Offset - bytes_of(e.Type)) / s.stride + 1});
   }
   return r;
}

/* What that means for the vertex shader of the driver's last draw. */
UINT
Check9::limit(const Reach &reach) const
{
   if (reach.elements.empty()) return reach.first;
   const Shader &shader = *state()->stage[STAGE_VS].shader;
   const auto &signature = *shader.legacy->reflection();
   UINT count = UINT32_MAX;
   for (const auto &e : reach.elements) {
      for (uint32_t i = 0; i < signature.attributeCount; i++) {
         const auto &input = signature.attributes[i];
         if (e.usage == input.usage && e.index == input.index && (shader.inputRegisters >> input.location & 1)) count = std::min(count, e.vertices);
      }
   }
   return count;
}

/* Draws like one which is allowed but for one thing. Each of them has to be
 * refused for the right reason or to do nothing; the draws which follow show
 * whether one left something behind. */
void
Check9::refused(const D3DDDIARG_DRAWINDEXEDPRIMITIVE &good, uint32_t low, uint32_t high, UINT count, const Reach &reach)
{
   constexpr UINT most = 0xfffff; /* vertices and primitives, as the caps say */
   const BufferRef &b = *now_.indices;
   auto d = good;
   HRESULT expected = E_INVALIDARG;
   BufferRef *locked = nullptr;
   const unsigned kind = pick(14);
   switch (kind) {
   case 0: d.PrimitiveCount = 0; expected = S_OK; break;
   case 1: d.PrimitiveCount = most + 1 + pick(1000); expected = D3DERR_INVALIDCALL; break;
   case 2: d.PrimitiveType = D3DPRIMITIVETYPE(chance(50) ? 0 : 7); expected = D3DERR_NOTAVAILABLE; break;
   case 3: d.NumVertices = 0; break;
   case 4: d.NumVertices = most + 2 - d.MinIndex; break;
   case 5: d.StartIndex = UINT(b.data.size()) / b.index_size - count + 1 + pick(3); break;
   case 6: d.StartIndex = UINT32_MAX - pick(200); break;
   case 7: break; /* reads the first vertex out of reach */
   case 8: d.BaseVertexIndex = -INT(d.MinIndex) - 1 - INT(pick(3)); break;
   case 9: /* The range misses the lowest of the indices, or the highest one. */
      if (high == low) return;
      d.MinIndex = chance(50) ? low + 1 : low;
      d.NumVertices = high - low;
      break;
   case 10: d.MinIndex = most + 1 + pick(10); d.NumVertices = 1; break;
   case 11: case 12:
      locked = kind == 11 ? now_.stream[0].buffer : now_.indices;
      if (locked == held_.buffer) return;
      expected = D3DERR_INVALIDCALL;
      break;
   case 13: call(&Device9::indices, nullptr, 0); expected = D3DERR_INVALIDCALL; break;
   }
   if (locked) lock(*locked, 0, 4, Device9::ReadOnly, false);
   call([=]() mutable {
      if (kind == 7) d.BaseVertexIndex = INT(limit(reach) - d.NumVertices + 1) - INT(d.MinIndex);
      const HRESULT hr = d3d_->ddi.pfnDrawIndexedPrimitive(d3d_->handle, &d);
      if (hr != expected) error("a wrong indexed draw (%u) returned %08x instead of %08x", kind, unsigned(hr), unsigned(expected));
   });
   if (locked) unlock(*locked);
   if (kind == 13) call(&Device9::indices, b.handle, b.index_size);
   seen.refused++;
}

void
Check9::refused(const D3DDDIARG_DRAWPRIMITIVE &good, const Reach &reach)
{
   constexpr UINT most = 0xfffff;
   auto d = good;
   HRESULT expected = E_INVALIDARG;
   const unsigned kind = pick(6);
   switch (kind) {
   case 0: d.PrimitiveCount = 0; expected = S_OK; break;
   case 1: d.PrimitiveCount = most + 1 + pick(1000); expected = D3DERR_INVALIDCALL; break;
   case 2: d.PrimitiveType = D3DPRIMITIVETYPE(chance(50) ? 0 : 7); expected = D3DERR_NOTAVAILABLE; break;
   case 3: d.PrimitiveCount = 1; break; /* reads the first vertex out of reach */
   case 4: d.VStart = UINT32_MAX - pick(200); break;
   case 5:
      if (now_.stream[0].buffer == held_.buffer) return;
      expected = D3DERR_INVALIDCALL;
      break;
   }
   if (kind == 5) lock(*now_.stream[0].buffer, 0, 4, Device9::ReadOnly, false);
   call([=]() mutable {
      if (kind == 3)
         d.VStart = limit(reach) + 1 -
                    (d.PrimitiveType == D3DPT_POINTLIST ? 1 : d.PrimitiveType == D3DPT_LINELIST || d.PrimitiveType == D3DPT_LINESTRIP ? 2 : 3);
      const HRESULT hr = d3d_->ddi.pfnDrawPrimitive(d3d_->handle, &d, nullptr);
      if (hr != expected) error("a wrong draw (%u) returned %08x instead of %08x", kind, unsigned(hr), unsigned(expected));
   });
   if (kind == 5) unlock(*now_.stream[0].buffer);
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
      if (uint64_t(count) * size > b.data.size()) return;
      const UINT start = pick(b.data.size() / size - count + 1);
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
      const UINT minimum = low - below, range = high - minimum + 1 + (more - below);
      base = int64_t(pick(have - range + 1)) - minimum;
      indexed_draw = {type, INT(base), minimum, range, start, primitives};
      if (chance(10)) refused(indexed_draw, low, high, count, beyond());
      now_.indices->referred.push_back({start * size, (start + count) * size});
   } else {
      if (count > have) return;
      base = pick(have - count + 1);
      plain_draw = {type, UINT(base), primitives};
      if (chance(10)) refused(plain_draw, beyond());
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
   call([=, expected = drawn(count, vertices, streams, strides)] {
      if (indexed)
         d3d_->check(d3d_->ddi.pfnDrawIndexedPrimitive(d3d_->handle, &indexed_draw), "DrawIndexedPrimitive");
      else
         d3d_->check(d3d_->ddi.pfnDrawPrimitive(d3d_->handle, &plain_draw, nullptr), "DrawPrimitive");
      expect(*expected);
   });
   if (chance(10)) {
      if (indexed)
         refused(indexed_draw, low, high, count, readable());
      else
         refused(plain_draw, readable());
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
   call([=]() mutable {
      d3d_->user_stream(0, data.data(), stride);
      if (indexed) {
         const D3DDDIARG_DRAWINDEXEDPRIMITIVE2 a = {type, 0, low, high - low + 1, 0, primitives};
         d3d_->check(d3d_->ddi.pfnDrawIndexedPrimitive2(d3d_->handle, &a, 2, indices.data(), nullptr), "DrawIndexedPrimitive2");
      } else {
         const D3DDDIARG_DRAWPRIMITIVE2 a = {type, 0, primitives};
         d3d_->check(d3d_->ddi.pfnDrawPrimitive2(d3d_->handle, &a), "DrawPrimitive2");
      }
      expect(*expected);
      std::fill(data.begin(), data.end(), 0xee);
      std::fill(indices.begin(), indices.end(), 0xeeee);
   });
   seen.user++;
   const auto &s = now_.stream[0];
   if (s.buffer) call(&Device9::stream, 0, s.buffer->handle, s.offset, s.stride);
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
      call(&Device9::indices, now_.indices->handle, now_.indices->index_size);
   }
   const bool instanced = now_.declaration->instanced >= 0;
   now_.instances = instanced ? 1 + pick(4) : 1;
   now_.divisor = instanced ? 1 + pick(2) : 0;
   /* Repeating the frequency calls on every draw can hide stale state.
    * A new device starts with both stream frequencies set to one. */
   const UINT rates[2] = {
      instanced ? UINT(D3DSTREAMSOURCE_INDEXEDDATA) | now_.instances : 1,
      instanced ? UINT(D3DSTREAMSOURCE_INSTANCEDATA) | now_.divisor : 1,
   };
   for (unsigned i = 0; i < 2; i++) {
      if (now_.rates[i] == rates[i]) continue;
      call(&Device9::frequency, i, rates[i]);
      now_.rates[i] = rates[i];
   }
   if (flushing_) call(&Device9::flush);
   static const D3DPRIMITIVETYPE types[] = {D3DPT_TRIANGLELIST, D3DPT_TRIANGLELIST, D3DPT_TRIANGLELIST, D3DPT_TRIANGLESTRIP,
                                            D3DPT_TRIANGLEFAN, D3DPT_LINELIST, D3DPT_LINESTRIP, D3DPT_POINTLIST};
   const D3DPRIMITIVETYPE type = types[chance(70) ? 0 : pick(8)];
   const UINT primitives = 1 + pick(type == D3DPT_TRIANGLELIST ? 33 : 90);
   const UINT count = type == D3DPT_TRIANGLELIST ? primitives * 3 : type == D3DPT_LINELIST ? primitives * 2 :
                      type == D3DPT_LINESTRIP ? primitives + 1 : type == D3DPT_POINTLIST ? primitives : primitives + 2;
   if (count > 100) return;
   if (!instanced && chance(10)) draw_user(type, primitives, count);
   else draw_buffers(type, primitives, count);
}

/* Two streams in one buffer. Before every draw the application rewrites a part
 * of one of them without any promise, mostly of the second. */
void
Check9::series()
{
   BufferRef &b = *any(vertices_);
   if (held_.buffer == &b) release();
   now_.declaration = declarations_[chance(50) ? 1 : 3].get();
   call(&D3DDDI_DEVICEFUNCS::pfnSetVertexShaderDecl, now_.declaration->handle, "SetVertexShaderDecl");
   const UINT half = UINT(b.data.size() / 2) & ~3u;
   for (unsigned i = 0; i < 2; i++) {
      now_.stream[i] = {&b, i * half, 28};
      call(&Device9::stream, i, b.handle, i * half, 28);
   }
   if (available() < 100) return;
   for (unsigned n = 5 + pick(20); n && !failed(); n--) {
      const UINT first = chance(80) ? half : 0, size = std::min<UINT>(half, 4 * (100 + pick(2000)));
      auto *mapped = lock(b, first, size, Device9::Plain, false);
      fill(b.data, first, size, 0);
      memcpy(mapped, &b.data[first], size);
      unlock(b);
      b.referred.clear();
      seen.moved++;
      draw();
   }
}

void
Check9::run(host::Adapter &adapter, unsigned seed, unsigned operations)
{
   for (const bool flushing : {false, true}) {
      if (failed()) return;
      begin_pass(seed, flushing);
      serial_ = extents_ = 0;
      draws_expected_ = 0;
      {
         Device9 device(adapter, threads_allowed_);
         CallQueue calls(kind_);
         d3d_ = &device;
         calls_ = &calls;
         pace_.seed(seed);
         resting_ = false;
         now_ = {};
         create();
         bind_target();
         for (unsigned i = 0; i < 3; i++) bind_stream(i);
         for (unsigned i = 0; i < operations && !failed(); i++) {
            for (unsigned n = pick(4); n; n--) step();
            if (chance(20)) query();
            draw();
            if (chance(1)) series();
         }
         release();
         calls.finish();
         longest_ = std::max(longest_, calls.longest());
         /* Every other run destroys the device while the last commands are not
          * even submitted. */
         if (!failed() && seed % 2) {
            device.flush();
            complete_submissions(0);
            for (const QueryRef &q : queries_)
               if (q.ended && !look_at(q)) error("a query has no result, but the GPU is idle");
         }
      }
      if (!expected_.empty() && !failed())
         error("%zu draws never reached the GPU", expected_.size());
      forget();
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
   if (kind_ != CallQueue::None)
      printf("up to %zu calls waited in the queue, %" PRIu64 " locks did not have to wait for it, %" PRIu64 " did\n", longest_, s.granted,
             s.waited);
}

}

int
main(int argc, char **argv)
{
   return StreamCheck::main(argc, argv, [](const char *log, StreamFault fault) {
      return std::unique_ptr<StreamCheck>(new Check9(log, fault));
   });
}
