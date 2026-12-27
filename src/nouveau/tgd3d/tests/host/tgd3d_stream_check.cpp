/* SPDX-License-Identifier: MIT
 *
 * Does the GPU see what Direct3D asked for?
 *
 * Usage: tgd3d-stream-check <libvulkan_nouveau.so> <log> [seeds] [operations]
 *                           [bind:N|constant:N|state:N]
 *
 * Runs randomized but reproducible Direct3D 11 workloads through the device
 * function table of the shipped tgd3d sources and the NVK build of the same
 * tree. A reference of buffers, textures and bindings is kept from the
 * Direct3D calls alone. The resulting command streams go through the KMD's
 * admission code and a model of the GPU front end, either when they are
 * submitted or as late as their fences allow, and at every draw the check
 * compares what the hardware would read with the reference:
 *
 *  - the shader variants, contents and size of every constant buffer,
 *    texture, sampler and texel buffer they use, vertex streams, the index
 *    buffer, render targets and the last clear of each;
 *  - that writes by copies and earlier draws were waited for and no stale
 *    cache line can be hit;
 *  - that no draw is lost, added or reordered, that memory in use stays
 *    mapped, resident and unchanged, and that event queries signal in time.
 *
 * Every seed runs a second time with a Flush before each draw. Everything is
 * then emitted anew, so the state at each draw has to be the same.
 *
 * Changes in effective hardware state go to <log>, those of the second runs to
 * <log>.flushed; for two trees which should behave alike the logs have to be
 * identical. Lines starting with '~' hold values which may legitimately change
 * with the compiler.
 *
 * The last argument makes the model lose the Nth write of a kind, to see
 * whether the checks would notice.
 */
#include "host_d3d.h"
#include "nouveau/vulkan/tests/host/stream_bindings.h"

#include <array>
#include <cinttypes>
#include <cstdarg>
#include <deque>
#include <random>

extern "C" {
#include "drf.h"
#include "clb06f.h"
#include "clb197.h"
#include "clb197tex.h"
#include "clb1c0.h"
#include "clb1c0qmd.h"
}

using namespace host;
using namespace tgd3d;

namespace {

enum : unsigned { STAGES = 3 /* STAGE_VS, STAGE_GS, STAGE_PS */, TARGET_GROUPS = 3 };
const char *const stage_name[STAGES] = {"vs", "gs", "ps"};
/* Hardware pipeline slot of each. */
const unsigned stage_slot[STAGES] = {1, 4, 5};

/* ------------------------------------------------------------------ */
/* The reference: what the application has and has bound                */

/* Never modified once made, so a draw can keep what it should read. Every
 * word says which update it came from and where it belongs. */
using Words = std::shared_ptr<const std::vector<uint32_t>>;
constexpr uint32_t pattern(uint32_t serial, uint32_t index) { return serial << 14 | (index & 0x3fff); }

struct BufferRef {
   Buffer object;
   UINT bytes = 0, bind = 0, usage = 0, misc = 0;
   Words data;
   UINT used = 0;       /* append-style: bytes written since the last discard */
   bool append = false, offered = false;
};
struct TextureRef {
   TextureDesc desc;
   Texture object;
   ShaderResourceView view;
   RenderTargetView target;
   DepthStencilView zeta;
   uint32_t serial = 0; /* contents of the first subresource, if known */
   unsigned group = 0;  /* targets of one group fit together */
   bool cleared = false, offered = false;
   uint32_t clear[4] = {};
};
struct BufferViewRef {
   ShaderResourceView object;
   BufferRef *buffer = nullptr;
   UINT first = 0, count = 0, element = 16;
};
struct SamplerRef { SamplerState object; uint32_t max_lod = 0; };
struct ShaderRef { ShaderObject object; ShaderDesc desc; Stage stage = STAGE_VS; std::string name; };
struct LayoutRef { LayoutObject object; std::vector<D3D10DDIARG_INPUT_ELEMENT_DESC> elements; };

struct SrvSlot { TextureRef *texture = nullptr; BufferViewRef *buffer = nullptr; };
struct StageState {
   ShaderRef *shader = nullptr;
   struct { BufferRef *buffer = nullptr; UINT offset = 0, bytes = 0; } cb[D3D_CB_SLOTS];
   SrvSlot srv[D3D_SRV_SLOTS];
   SamplerRef *sampler[D3D_SAMPLER_SLOTS] = {};
};
struct State {
   StageState stage[STAGES];
   LayoutRef *layout = nullptr;
   struct { BufferRef *buffer = nullptr; UINT stride = 0, offset = 0; } vb[4];
   BufferRef *ib = nullptr;
   UINT ib_offset = 0;
   bool ib32 = false;
   TextureRef *color[2] = {}, *zeta = nullptr;
   UINT viewports = 0;
};

/* ------------------------------------------------------------------ */
/* What one draw should read                                            */

struct Bytes {
   Words data;            /* null: reads zero */
   uint32_t offset = 0, bytes = 0;
   uint32_t total = 0;    /* size of the binding; bytes covers what is defined */
};
struct ExpectTexture { unsigned slot; bool present, array; TextureDesc desc; uint32_t serial; uint64_t address; };
struct ExpectTexels { unsigned slot; Bytes range; UINT elements; };
struct ExpectStage {
   bool present = false;
   nvk_probe_shader shader = {};
   std::string name;
   std::vector<std::pair<unsigned, Bytes>> constants;
   std::vector<ExpectTexture> textures;
   std::vector<ExpectTexels> texels;
   std::vector<std::pair<unsigned, int>> samplers; /* slot, maximum LOD or -1 */
};
struct ExpectTarget {
   bool present = false, cleared = false, integer = false;
   UINT width = 0, height = 0;
   uint32_t format = 0; /* as the hardware calls it */
   uint64_t address = 0;
   uint32_t clear[4] = {};
};
struct ExpectDraw {
   unsigned number = 0;
   StreamDraw call;
   int32_t base = 0;
   uint32_t start_instance = 0;
   ExpectStage stage[STAGES];
   struct Stream { unsigned slot; UINT stride; Bytes range; };
   std::vector<Stream> streams;
   Bytes index;
   bool index32 = false;
   ExpectTarget color[2], zeta;
};

using Change = std::pair<uint16_t, uint32_t>; /* method, value */

class Check {
public:
   Check(const char *log_path, StreamFault fault) : fault_(fault)
   {
      for (unsigned f = 0; f < 2; f++) {
         log_[f] = fopen((std::string(log_path) + (f ? ".flushed" : "")).c_str(), "w");
         HOST_CHECK(log_[f]);
      }
      nvk_stream_set_exec(exec, this);
      hooks.begin = [this](VkCommandBuffer cmd) { recorded_[cmd].clear(); };
      hooks.transfer = [this](VkCommandBuffer cmd, const Transfer &t) { record(cmd, t); };
      hooks.submitting = [this](VkCommandBuffer cmd) {
         submitted_.insert(submitted_.end(), recorded_[cmd].begin(), recorded_[cmd].end());
         recorded_[cmd].clear();
      };
      hooks.accepted = [this](uint64_t n) { accepted(n); };
      hooks.completing = [this](uint64_t n) { execute(n); };
   }
   ~Check()
   {
      nvk_stream_set_exec(nullptr, nullptr);
      hooks = {};
      for (FILE *f : log_) fclose(f);
   }
   void run(host::Adapter &adapter, unsigned seed, unsigned ops);
   bool failed() const { return !error_.empty(); }
   const std::string &message() const { return error_; }

   struct {
      uint64_t draws, constants, promoted, textures, surfaces, samplers, texels, streams, indices, clears, uploads,
         late, events, queries, readbacks, offers, dropped, transfers;
   } seen = {};
   StreamCounters total;
   uint64_t fault_points[StreamFault::KINDS] = {};
   std::string lost;

private:
   /* ---------------------------------------------------------------- */
   /* Execution                                                          */

   /* A transfer with its addresses, waiting for the dispatch which does it. */
   struct Copy {
      Transfer::Kind kind;
      uint64_t src, dst, bytes;
      uint32_t row_bytes, row_pitch, rows, value;
      bool whole; /* starts at the first texel of the image */
   };
   void record(VkCommandBuffer cmd, const Transfer &t);
   struct Exec {
      uint64_t submission;
      std::vector<nvk_stream_push> pushes;
      std::vector<std::vector<uint32_t>> words;
   };
   static void exec(void *data, uint32_t, const nvk_stream_push *pushes, uint32_t count)
   {
      auto *self = static_cast<Check *>(data);
      /* The kernel copies the stream when it is submitted. Only data the
       * driver marks for a late fetch is still read from its memory. */
      Exec e;
      e.submission = submissions + 1;
      e.pushes.assign(pushes, pushes + count);
      e.words.resize(count);
      for (uint32_t i = 0; i < count; i++) {
         if (!pushes[i].words || pushes[i].no_prefetch)
            continue;
         e.words[i].assign(pushes[i].words, pushes[i].words + pushes[i].bytes / 4);
         e.pushes[i].words = e.words[i].data();
      }
      self->pending_.push_back(std::move(e));
      self->check_residency();
   }
   void accepted(uint64_t n)
   {
      if (late_)
         seen.late++;
      else
         execute(n);
   }
   void execute(uint64_t n)
   {
      while (!pending_.empty() && pending_.front().submission <= n) {
         if (!failed()) {
            model_->exec(pending_.front().pushes.data(), pending_.front().pushes.size());
            if (!model_->error.empty())
               error("%s", model_->error.c_str());
         }
         pending_.pop_front();
      }
   }
   void check_residency()
   {
      static const char *const backing[] = {"usable", "evicted", "offered", "destroyed"};
      for (const Use &u : used_) {
         const Backing b = runtime_backing(u.runtime);
         if (b != Backing::Usable)
            error("the submission uses %s allocation of %s", b == Backing::Evicted || b == Backing::Offered ?
                  (std::string("an ") + backing[int(b)]).c_str() : "a destroyed", u.what);
      }
      used_.clear();
   }

   /* ---------------------------------------------------------------- */
   /* Observation                                                        */

   void error(const char *format, ...) __attribute__((format(printf, 2, 3)));
   void log(const char *format, ...) __attribute__((format(printf, 2, 3)))
   {
      va_list args;
      va_start(args, format);
      vfprintf(log_[flushing_], format, args);
      va_end(args);
   }
   void draw_seen(const StreamDraw &d);
   void clear_seen(uint32_t value);
   void dispatch_seen(const uint32_t *qmd);
   void barrier_seen(uint32_t method, uint32_t value);
   void check_stage(const ExpectStage &e, unsigned s);
   void check_target(const ExpectTarget &e, unsigned i, UINT width, UINT height, uint32_t format, uint64_t address);
   bool same(uint64_t address, const Bytes &want, const char *what, unsigned slot);
   void read_linear(uint64_t address, uint64_t bytes, const char *what);
   const uint32_t *header(uint32_t index, const char *what);
   const uint32_t *sampler_header(uint32_t index);
   uint32_t handle(const ExpectStage &e, unsigned s, bool sampler, unsigned slot);
   void state_seen(bool draw);
   uint32_t reg(uint32_t m) const { return model_->reg3d(m); }

   /* ---------------------------------------------------------------- */
   /* Workload                                                           */

   unsigned pick(unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng_); }
   bool chance(unsigned percent) { return pick(100) < percent; }
   template<typename T> T *any(std::vector<std::unique_ptr<T>> &v) { return v[pick(v.size())].get(); }
   Words contents(UINT bytes);
   std::unique_ptr<BufferRef> new_buffer(UINT bytes, UINT bind, UINT usage, bool initial, UINT misc = 0);
   std::unique_ptr<TextureRef> new_texture(DXGI_FORMAT format, UINT bind, UINT usage, UINT mips, UINT layers, int group = -1);
   std::unique_ptr<BufferViewRef> new_view(BufferRef *buffer);
   std::unique_ptr<ShaderRef> new_shader(Stage stage);
   std::unique_ptr<LayoutRef> new_layout();
   void create();
   void destroy();
   void forget();
   void step();
   void draw();
   void expect(ExpectDraw &e, bool indexed);
   void set_constants(unsigned stage);
   void set_resources(unsigned stage);
   void set_samplers(unsigned stage);
   void set_shader(unsigned stage, ShaderRef *shader);
   void set_vertices();
   void set_indices();
   void set_targets();
   void set_viewports();
   void unbind(const BufferRef *b);
   void unbind(const TextureRef *t);
   bool bound(const TextureRef *t) const { return now_.color[0] == t || now_.color[1] == t || now_.zeta == t; }
   void discard(BufferRef &b);
   void append(BufferRef &b);
   void update(BufferRef &b);
   void copy_buffer();
   void update_texture(TextureRef &t);
   void clear();
   void event();
   void read_back();
   void offer();
   void reclaim();
   void recreate();
   void use(const BufferRef *b, const char *what) { if (b) used_.push_back({resource_runtime(R(b->object.handle)), what}); }
   void use(const TextureRef *t, const char *what) { if (t) used_.push_back({resource_runtime(R(t->object.handle)), what}); }
   /* Of the storage which commands recorded now have to use. */
   static uint64_t address(const TextureRef *t) { return nvk_probe_image_address(R(t->object.handle)->storage.image); }
   void healthy(const char *what)
   {
      if (device_->errors)
         error("%s reported 0x%08x", what, (unsigned)device_->error);
      device_->errors = 0;
   }

   FILE *log_[2];
   std::string error_;
   StreamFault fault_;
   std::unique_ptr<StreamModel> model_;
   std::unique_ptr<StreamBindings> bindings_;
   std::deque<Exec> pending_;
   std::map<VkCommandBuffer, std::vector<Copy>> recorded_;
   std::deque<Copy> submitted_;
   struct Use { const RuntimeResource *runtime; const char *what; };
   std::vector<Use> used_; /* by the commands being recorded */
   bool late_ = false, flushing_ = false;
   unsigned seed_ = 0;

   /* Hardware side */
   uint64_t clock_ = 1, idle_ = 1, constants_invalidated_ = 1, texels_invalidated_ = 1;
   struct Write { uint64_t begin, end, clock; };
   std::vector<Write> writes_;                                 /* linear, by copies, not waited for */
   std::map<uint64_t, uint64_t> surface_written_;              /* address -> clock */
   std::map<uint64_t, uint32_t> surface_serial_;               /* address -> contents */
   std::map<uint64_t, std::array<uint32_t, 4>> hardware_clear_; /* target_key -> last value */
   std::map<uint64_t, std::pair<uint64_t, uint32_t>> cached_constants_; /* address -> clock, first word */
   struct Shown { uint32_t logged = 0, drawn = 0; };
   std::vector<Shown> shown_;                 /* by method: last logged, at the last draw */
   std::vector<std::vector<Change>> changes_[2]; /* between draws, without and with flushes */
   uint64_t executed_ = 0;
   uint32_t streams_read_ = 0; /* by the last draw */

   /* Application side */
   std::mt19937 rng_;
   Device11 *device_ = nullptr;
   D3D *d3d_ = nullptr;
   State now_;
   uint32_t serial_ = 0, extents_ = 0, sampler_lods_ = 0;
   unsigned draws_ = 0;
   uint64_t draws_expected_ = 0;
   std::deque<ExpectDraw> expected_;
   std::vector<std::unique_ptr<BufferRef>> constants_, vertices_, indices_, tables_;
   std::vector<BufferRef *> offered_buffers_;
   std::vector<TextureRef *> offered_textures_;
   std::vector<std::unique_ptr<BufferViewRef>> views_;
   std::vector<std::unique_ptr<TextureRef>> textures_, colors_, zetas_;
   std::vector<std::unique_ptr<SamplerRef>> samplers_;
   std::vector<std::unique_ptr<ShaderRef>> shaders_[STAGES];
   std::vector<std::unique_ptr<LayoutRef>> layouts_;
   std::vector<BlendObject> blends_;
   std::vector<DepthObject> depths_;
   std::vector<RasterObject> rasters_;
   Buffer staging_;
   struct Event {
      Object<D3D10DDI_HQUERY> object;
      uint64_t draws = 0, samples = 0;
      bool pending = false, active = false; /* ended, begun */
   };
   Event event_, occlusion_;
};

/* ------------------------------------------------------------------ */

void
Check::error(const char *format, ...)
{
   if (!error_.empty())
      return;
   char text[500];
   const int prefix = snprintf(text, sizeof(text), "seed %u%s, draw %" PRIu64 " (of %u recorded): ", seed_,
                               flushing_ ? " flushing" : "", executed_, draws_);
   va_list args;
   va_start(args, format);
   vsnprintf(text + prefix, sizeof(text) - prefix, format, args);
   va_end(args);
   error_ = text;
}

/* Addresses change when tgd3d renames storage. Targets are told apart by
 * extent and format instead, which differ for every target of a run. */
enum : uint32_t { DEPTH_BUFFER = 0x100 };
constexpr uint64_t target_key(UINT width, UINT height, uint32_t format)
{
   return uint64_t(format) << 32 | width << 16 | height;
}
static uint32_t
target_format(DXGI_FORMAT format)
{
   switch (format) {
   case DXGI_FORMAT_R8G8B8A8_UNORM: return NVB197_SET_COLOR_TARGET_FORMAT_V_A8B8G8R8;
   case DXGI_FORMAT_R16G16B16A16_FLOAT: return NVB197_SET_COLOR_TARGET_FORMAT_V_RF16_GF16_BF16_AF16;
   case DXGI_FORMAT_R32_UINT: return NVB197_SET_COLOR_TARGET_FORMAT_V_RU32;
   case DXGI_FORMAT_R32_SINT: return NVB197_SET_COLOR_TARGET_FORMAT_V_RS32;
   default: return DEPTH_BUFFER;
   }
}

void
Check::barrier_seen(uint32_t m, uint32_t v)
{
   const uint64_t now = ++clock_;
   switch (m) {
   case NVB06F_WFI:
   case NVB197_WAIT_FOR_IDLE:
      idle_ = now;
      writes_.clear();
      break;
   case NVB197_INVALIDATE_SHADER_CACHES: /* waits as well */
      idle_ = now;
      writes_.clear();
      [[fallthrough]];
   case NVB197_INVALIDATE_SHADER_CACHES_NO_WFI:
   case NVB1C0_INVALIDATE_SHADER_CACHES_NO_WFI:
      if (NVVAL_GET(v, NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT))
         constants_invalidated_ = now;
      break;
   case NVB197_INVALIDATE_TEXTURE_DATA_CACHE:
   case NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI:
      texels_invalidated_ = now;
      break;
   }
}

void
Check::record(VkCommandBuffer cmd, const Transfer &t)
{
   Copy c = {t.kind};
   switch (t.kind) {
   case Transfer::CopyBuffer:
      c.src = nvk_probe_buffer_address(t.src) + t.range.srcOffset;
      [[fallthrough]];
   case Transfer::FillBuffer:
      c.dst = nvk_probe_buffer_address(t.dst) + t.range.dstOffset;
      c.bytes = t.range.size;
      c.value = t.value;
      break;
   default: {
      const VkBufferImageCopy &r = t.region;
      HOST_CHECK(r.imageExtent.depth == 1 && r.imageSubresource.layerCount == 1);
      c.src = nvk_probe_buffer_address(t.src) + r.bufferOffset;
      c.dst = nvk_probe_image_address(t.image);
      c.row_bytes = r.imageExtent.width * 4;
      c.row_pitch = r.bufferRowLength ? r.bufferRowLength * 4 : c.row_bytes;
      c.rows = r.imageExtent.height;
      c.bytes = (uint64_t)c.row_pitch * (c.rows - 1) + c.row_bytes;
      c.whole = !r.imageSubresource.mipLevel && !r.imageSubresource.baseArrayLayer;
      break;
   }
   }
   recorded_[cmd].push_back(c);
}

/* NVK transfers with compute shaders. Do what the shader would do now. */
void
Check::dispatch_seen(const uint32_t *qmd)
{
   if (failed())
      return;
   if (submitted_.empty()) {
      error("the GPU dispatches something Direct3D did not ask for");
      return;
   }
   const Copy c = submitted_.front();
   submitted_.pop_front();
   const uint64_t root = (uint64_t)NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_UPPER(0)) << 32 |
                         NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_LOWER(0));
   const auto *push = static_cast<const uint32_t *>(nvk_stream_map(root + nvk_probe_root_push(), 32));
   if (!push) {
      error("a dispatch without push constants");
      return;
   }
   const auto address = [push](unsigned i) { return (uint64_t)push[i + 1] << 32 | push[i]; };
   const uint64_t now = ++clock_;
   seen.transfers++;
   if (c.kind == Transfer::FillBuffer ? address(0) != c.dst || push[2] != c.value || push[3] != c.bytes :
       address(0) != c.src || (c.kind == Transfer::CopyBuffer && (address(2) != c.dst || push[4] != c.bytes))) {
      error("a transfer starts out of order or with stale constants");
      return;
   }
   const auto *src = c.src ? static_cast<const uint32_t *>(nvk_stream_map(c.src, c.bytes)) : nullptr;
   if (c.src) {
      read_linear(c.src, c.bytes, "a transfer");
      if (!src)
         error("a transfer reads unmapped memory");
   }
   if (c.kind != Transfer::BufferToImage) {
      auto *dst = static_cast<uint32_t *>(nvk_stream_map(c.dst, c.bytes));
      if (!dst) {
         error("a transfer writes unmapped memory");
         return;
      }
      if (src)
         memmove(dst, src, c.bytes);
      else
         std::fill_n(dst, c.bytes / 4, c.value);
      writes_.push_back({c.dst, c.dst + c.bytes, now});
      return;
   }
   surface_written_[c.dst] = now;
   if (c.whole)
      surface_serial_.erase(c.dst);
   if (!src)
      return;
   /* All of an upload has to be one update of the application. */
   const uint32_t serial = src[0] >> 14;
   for (uint32_t i = 0; i < c.row_bytes / 4 * c.rows; i++) {
      const uint32_t row = i / (c.row_bytes / 4), word = src[row * (c.row_pitch / 4) + i % (c.row_bytes / 4)];
      if (word != pattern(serial, i)) {
         error("a texture upload reads update %u word %u at word %u, but starts with update %u", word >> 14,
               word & 0x3fff, i, serial);
         return;
      }
   }
   if (c.whole)
      surface_serial_[c.dst] = serial;
   seen.uploads++;
}

void
Check::read_linear(uint64_t address, uint64_t bytes, const char *what)
{
   for (const Write &w : writes_) {
      if (address < w.end && w.begin < address + bytes)
         error("%s reads memory which a copy may still be writing", what);
   }
}

void
Check::clear_seen(uint32_t v)
{
   if (failed())
      return;
   const uint64_t now = ++clock_;
   log("clear %x\n", v);
   /* Direct3D clears views as a whole, whatever else is bound. */
   const auto covers = [this](uint32_t width, uint32_t height) {
      const uint32_t control = reg(NVB197_SET_CLEAR_SURFACE_CONTROL);
      const uint32_t x = reg(NVB197_SET_CLEAR_RECT_HORIZONTAL), y = reg(NVB197_SET_CLEAR_RECT_VERTICAL);
      if (NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_SCISSOR0) ||
          NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_VIEWPORT_CLIP0))
         error("a clear is cut to the %s", NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_SCISSOR0) ?
               "scissor" : "viewport");
      if (NVVAL_GET(control, NVB197, SET_CLEAR_SURFACE_CONTROL, USE_CLEAR_RECT) &&
          ((x & 0xffff) || (y & 0xffff) || x >> 16 < width || y >> 16 < height))
         error("a clear of %ux%u is cut to %u..%u x %u..%u", width, height, x & 0xffff, x >> 16, y & 0xffff, y >> 16);
   };
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, Z_ENABLE) || NVVAL_GET(v, NVB197, CLEAR_SURFACE, STENCIL_ENABLE)) {
      covers(reg(NVB197_SET_ZT_SIZE_A), reg(NVB197_SET_ZT_SIZE_B));
      auto &value = hardware_clear_[target_key(reg(NVB197_SET_ZT_SIZE_A), reg(NVB197_SET_ZT_SIZE_B), DEPTH_BUFFER)];
      if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, Z_ENABLE))
         value[0] = reg(NVB197_SET_Z_CLEAR_VALUE);
      if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, STENCIL_ENABLE))
         value[1] = reg(NVB197_SET_STENCIL_CLEAR_VALUE);
      surface_written_[model_->address3d(NVB197_SET_ZT_A)] = now;
   }
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, R_ENABLE)) {
      const unsigned rt = NVVAL_GET(v, NVB197, CLEAR_SURFACE, MRT_SELECT);
      covers(reg(NVB197_SET_COLOR_TARGET_WIDTH(rt)), reg(NVB197_SET_COLOR_TARGET_HEIGHT(rt)));
      auto &value = hardware_clear_[target_key(reg(NVB197_SET_COLOR_TARGET_WIDTH(rt)), reg(NVB197_SET_COLOR_TARGET_HEIGHT(rt)),
                                               NVVAL_GET(reg(NVB197_SET_COLOR_TARGET_FORMAT(rt)), NVB197, SET_COLOR_TARGET_FORMAT, V))];
      for (unsigned i = 0; i < 4; i++)
         value[i] = reg(NVB197_SET_COLOR_CLEAR_VALUE(i));
      surface_written_[model_->address3d(NVB197_SET_COLOR_TARGET_A(rt))] = now;
   }
   seen.clears++;
   state_seen(false);
}

bool
Check::same(uint64_t address, const Bytes &want, const char *what, unsigned slot)
{
   const auto *gpu = static_cast<const uint32_t *>(nvk_stream_map(address, want.bytes));
   if (!gpu) {
      error("%s %u: %" PRIx64 " is not mapped", what, slot, address);
      return false;
   }
   const uint32_t *cpu = want.data->data() + want.offset / 4;
   if (!memcmp(gpu, cpu, want.bytes))
      return true;
   uint32_t i = 0;
   while (gpu[i] == cpu[i])
      i++;
   error("%s %u: word %u of %u is update %u word %u, Direct3D wrote update %u word %u", what, slot, i, want.bytes / 4,
         gpu[i] >> 14, gpu[i] & 0x3fff, cpu[i] >> 14, cpu[i] & 0x3fff);
   return false;
}

const uint32_t *
Check::header(uint32_t index, const char *what)
{
   const uint64_t address = model_->address3d(NVB197_SET_TEX_HEADER_POOL_A) + index * 32ull;
   const auto *h = static_cast<const uint32_t *>(nvk_stream_map(address, 32));
   if (!h)
      error("%s: texture header %u is not mapped", what, index);
   return h;
}

const uint32_t *
Check::sampler_header(uint32_t index)
{
   const uint64_t address = model_->address3d(NVB197_SET_TEX_SAMPLER_POOL_A) + index * 32ull;
   const auto *h = static_cast<const uint32_t *>(nvk_stream_map(address, 32));
   if (!h)
      error("sampler header %u is not mapped", index);
   return h;
}

/* The word a shader loads to address a texture or a sampler. */
uint32_t
Check::handle(const ExpectStage &e, unsigned s, bool sampler, unsigned slot)
{
   const Device *dev = device_->state();
   const uint32_t binding = s * SET1_STRIDE + (sampler ? slot : D3D_SAMPLER_SLOTS + slot);
   return bindings_->set_word(e.shader, SET_TEX, nvk_probe_binding_offset(dev->setLayouts[SET_TEX], binding, 0));
}

void
Check::check_stage(const ExpectStage &e, unsigned s)
{
   const Device *dev = device_->state();
   const char *stage = stage_name[s];
   char what[64];
   if (reg(NVB197_SET_PIPELINE_PROGRAM(stage_slot[s])) != e.shader.program)
      error("%s is not bound", e.name.c_str());
   bindings_->check_data(e.shader);

   for (const auto &c : e.constants) {
      const StreamUbo u = bindings_->ubo(e.shader, dev->setLayouts[SET_CB], SET_CB,
                                         s * dev->caps->cbSlots + c.first);
      const Bytes &want = c.second;
      seen.constants++;
      seen.promoted += u.promoted;
      snprintf(what, sizeof(what), "%s (%s) constant buffer", stage, u.promoted ? "slot" : "memory");
      if (!want.data) {
         if (u.size)
            error("%s %u: %u bytes, should be empty", what, c.first, u.size);
         continue;
      }
      if (u.size < want.total || u.size > ((want.total + 255) & ~255u)) {
         error("%s %u: %u bytes, Direct3D bound %u", what, c.first, u.size, want.total);
         continue;
      }
      if (!same(u.address, want, what, c.first))
         continue;
      read_linear(u.address, want.bytes, what);
      auto &cached = cached_constants_[u.address];
      const uint32_t first = (*want.data)[want.offset / 4];
      if (cached.first > constants_invalidated_ && cached.second != first)
         error("%s %u: the constant cache may still hold update %u", what, c.first, cached.second >> 14);
      cached = {clock_, first};
   }

   for (const ExpectTexture &t : e.textures) {
      const uint32_t index = handle(e, s, false, t.slot) & 0xfffff;
      seen.textures++;
      snprintf(what, sizeof(what), "%s texture %u", stage, t.slot);
      if (!t.present || !index) {
         if (t.present || index)
            error("%s: header %u, should be %s", what, index, t.present ? "a texture" : "empty");
         continue;
      }
      const uint32_t *h = header(index, what);
      if (!h)
         return;
      const UINT width = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, WIDTH_MINUS_ONE) + 1;
      const UINT height = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, HEIGHT_MINUS_ONE) + 1;
      const UINT layers = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, DEPTH_MINUS_ONE) + 1;
      const UINT type = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, TEXTURE_TYPE);
      const UINT last = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, RES_VIEW_MAX_MIP_LEVEL);
      const UINT components = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, COMPONENTS);
      if (components != (t.desc.format == DXGI_FORMAT_R8G8B8A8_UNORM ? NVB197_TEXHEAD_BL_COMPONENTS_SIZES_A8B8G8R8 :
                                                                      NVB197_TEXHEAD_BL_COMPONENTS_SIZES_R16_G16_B16_A16))
         error("%s: components %x do not fit format %u", what, components, t.desc.format);
      if (width != t.desc.width || height != t.desc.height || last + 1 != t.desc.mips ||
          type != (t.array ? NVB197_TEXHEAD_BL_TEXTURE_TYPE_TWO_D_ARRAY : NVB197_TEXHEAD_BL_TEXTURE_TYPE_TWO_D) ||
          (t.array && layers != t.desc.layers)) {
         error("%s: %ux%u type %u, %u layers, %u levels; Direct3D bound %ux%u%s, %u layers, %u levels", what, width,
               height, type, layers, last + 1, t.desc.width, t.desc.height, t.array ? " array" : "", t.desc.layers,
               t.desc.mips);
         continue;
      }
      const uint64_t address = (uint64_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, ADDRESS_BITS47TO32) << 32 |
                               (uint64_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, ADDRESS_BITS31TO9) << 9;
      if (address != t.address)
         error("%s: at %" PRIx64 ", the image is at %" PRIx64, what, address, t.address);
      const auto written = surface_written_.find(address);
      if (written != surface_written_.end() && (written->second > idle_ || written->second > texels_invalidated_))
         error("%s: sampled without waiting for the last write", what);
      if (t.serial) {
         const auto contents = surface_serial_.find(address);
         seen.surfaces++;
         if (contents == surface_serial_.end() || contents->second != t.serial)
            error("%s: holds update %u, Direct3D wrote update %u", what,
                  contents == surface_serial_.end() ? 0 : contents->second, t.serial);
      }
   }

   for (const auto &want : e.samplers) {
      const uint32_t *h = sampler_header(handle(e, s, true, want.first) >> 20);
      if (!h)
         return;
      const int lod = NVVAL_GET(h[2], NVB197, TEXSAMP2, MAX_LOD_CLAMP);
      seen.samplers++;
      if (want.second >= 0 && lod != want.second)
         error("%s sampler %u: maximum LOD %x, Direct3D bound %x", stage, want.first, lod, want.second);
      if (want.second < 0 && lod != 0xfff)
         error("%s sampler %u: maximum LOD %x, should be the default sampler", stage, want.first, lod);
   }

   for (const ExpectTexels &t : e.texels) {
      const uint32_t offset = nvk_probe_binding_offset(dev->setLayouts[SET_TBUF], s * D3D_SRV_SLOTS + t.slot, 0);
      const uint32_t index = bindings_->set_word(e.shader, SET_TBUF, offset) & 0xfffff;
      seen.texels++;
      snprintf(what, sizeof(what), "%s texel buffer", stage);
      if (!t.range.data || !index) {
         if (t.range.data || index)
            error("%s %u: header %u, should be %s", what, t.slot, index, t.range.data ? "a buffer" : "empty");
         continue;
      }
      const uint32_t *h = header(index, what);
      if (!h)
         return;
      const uint64_t address = (uint64_t)NVVAL_MW_GET(h, NVB197, TEXHEAD_1D, ADDRESS_BITS47TO32) << 32 |
                               NVVAL_MW_GET(h, NVB197, TEXHEAD_1D, ADDRESS_BITS31TO0);
      const UINT elements = (NVVAL_MW_GET(h, NVB197, TEXHEAD_1D, WIDTH_MINUS_ONE_BITS31TO16) << 16 |
                             NVVAL_MW_GET(h, NVB197, TEXHEAD_1D, WIDTH_MINUS_ONE_BITS15TO0)) + 1;
      if (elements != t.elements)
         error("%s %u: %u elements, Direct3D bound %u", what, t.slot, elements, t.elements);
      if (same(address, t.range, what, t.slot))
         read_linear(address, t.range.bytes, what);
   }
}

void
Check::check_target(const ExpectTarget &e, unsigned i, UINT width, UINT height, uint32_t format, uint64_t address)
{
   const char *what = i < 8 ? "render target" : "depth buffer";
   if (!e.present)
      return;
   if (width != e.width || height != e.height || format != e.format) {
      error("%s %u: %ux%u format %x, Direct3D bound %ux%u format %x", what, i, width, height, format, e.width, e.height, e.format);
      return;
   }
   if (address != e.address) {
      error("%s %u: at %" PRIx64 ", the image is at %" PRIx64, what, i, address, e.address);
      return;
   }
   const auto clear = hardware_clear_.find(target_key(width, height, format));
   if ((clear != hardware_clear_.end()) != e.cleared) {
      error("%s %u was %s", what, i, e.cleared ? "never cleared" : "cleared without being asked to");
      return;
   }
   if (e.cleared && !e.integer && memcmp(clear->second.data(), e.clear, sizeof(e.clear)))
      error("%s %u was last cleared to %x %x %x %x, not %x %x %x %x", what, i, clear->second[0], clear->second[1],
            clear->second[2], clear->second[3], e.clear[0], e.clear[1], e.clear[2], e.clear[3]);
}

void
Check::draw_seen(const StreamDraw &d)
{
   if (failed())
      return;
   if (expected_.empty()) {
      error("the GPU draws something Direct3D did not ask for");
      return;
   }
   const ExpectDraw &e = expected_.front();
   for (const std::string &text : model_->events)
      log("event %s\n", text.c_str());
   log("draw %u indexed %d first %u count %u instances %u topology %x\n", e.number, d.indexed, d.first, d.count,
       d.instances, d.topology);
   if (d.indexed != e.call.indexed || d.first != e.call.first || d.count != e.call.count ||
       d.instances != e.call.instances)
      error("first %u count %u instances %u, Direct3D drew first %u count %u instances %u", d.first, d.count,
            d.instances, e.call.first, e.call.count, e.call.instances);
   if (reg(NVB197_SET_GLOBAL_BASE_VERTEX_INDEX) != (uint32_t)(e.call.indexed ? e.base : 0) ||
       reg(NVB197_SET_GLOBAL_BASE_INSTANCE_INDEX) != e.start_instance)
      error("base vertex %d instance %u, Direct3D asked for %d and %u", (int)reg(NVB197_SET_GLOBAL_BASE_VERTEX_INDEX),
            reg(NVB197_SET_GLOBAL_BASE_INSTANCE_INDEX), e.base, e.start_instance);
   /* The shaders subtract these from the hardware's vertex and instance ID. */
   const unsigned vertex_group = e.stage[STAGE_VS].shader.group;
   if (bindings_->base_vertex(vertex_group) != (e.call.indexed ? uint32_t(e.base) : e.call.first) ||
       bindings_->base_instance(vertex_group) != e.start_instance)
      error("the vertex shader sees base vertex %d instance %u", (int)bindings_->base_vertex(vertex_group),
            bindings_->base_instance(vertex_group));
   for (unsigned s = 0; s < STAGES; s++) {
      if (e.stage[s].present)
         check_stage(e.stage[s], s);
      else if (s != STAGE_PS && NVVAL_GET(reg(NVB197_SET_PIPELINE_SHADER(stage_slot[s])), NVB197, SET_PIPELINE_SHADER, ENABLE))
         error("%s should be off", stage_name[s]);
   }
   streams_read_ = 0;
   for (const auto &v : e.streams) {
      streams_read_ |= uint32_t(v.range.data != nullptr) << v.slot;
      const uint32_t format = reg(NVB197_SET_VERTEX_STREAM_A_FORMAT(v.slot));
      const uint64_t begin = model_->address3d(NVB197_SET_VERTEX_STREAM_A_LOCATION_A(v.slot));
      const uint64_t limit = model_->address3d(NVB197_SET_VERTEX_STREAM_LIMIT_A_A(v.slot));
      seen.streams++;
      if (!v.range.data) {
         if (limit >= begin && begin > 0xffff)
            error("vertex stream %u: %" PRIx64 "..%" PRIx64 ", should be empty", v.slot, begin, limit);
         continue;
      }
      if (NVVAL_GET(format, NVB197, SET_VERTEX_STREAM_A_FORMAT, STRIDE) != v.stride)
         error("vertex stream %u: stride %u, Direct3D bound %u", v.slot,
               (unsigned)NVVAL_GET(format, NVB197, SET_VERTEX_STREAM_A_FORMAT, STRIDE), v.stride);
      if (!NVVAL_GET(format, NVB197, SET_VERTEX_STREAM_A_FORMAT, ENABLE) || limit != begin + v.range.total - 1) {
         error("vertex stream %u: %" PRIu64 " bytes, Direct3D bound %u", v.slot, limit + 1 - begin, v.range.total);
         continue;
      }
      if (same(begin, v.range, "vertex stream", v.slot))
         read_linear(begin, v.range.bytes, "vertex stream");
   }
   if (e.call.indexed) {
      const uint64_t begin = model_->address3d(NVB197_SET_INDEX_BUFFER_A);
      const uint64_t limit = model_->address3d(NVB197_SET_INDEX_BUFFER_C);
      seen.indices++;
      if (reg(NVB197_SET_INDEX_BUFFER_E) != (e.index32 ? NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_FOUR_BYTES :
                                                         NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_TWO_BYTES))
         error("index size %x", reg(NVB197_SET_INDEX_BUFFER_E));
      if (limit < begin + e.index.total - 1)
         error("index buffer: %" PRIu64 " bytes, Direct3D bound %u", limit + 1 - begin, e.index.total);
      else if (same(begin, e.index, "index buffer", 0))
         read_linear(begin, e.index.bytes, "index buffer");
   }
   const uint64_t now = ++clock_;
   for (unsigned i = 0; i < 2; i++) {
      check_target(e.color[i], i, reg(NVB197_SET_COLOR_TARGET_WIDTH(i)), reg(NVB197_SET_COLOR_TARGET_HEIGHT(i)),
                   NVVAL_GET(reg(NVB197_SET_COLOR_TARGET_FORMAT(i)), NVB197, SET_COLOR_TARGET_FORMAT, V),
                   model_->address3d(NVB197_SET_COLOR_TARGET_A(i)));
      if (e.color[i].present)
         surface_written_[model_->address3d(NVB197_SET_COLOR_TARGET_A(i))] = now;
   }
   for (unsigned i = 0; i < 8; i++) {
      if ((i >= 2 || !e.color[i].present) && i < NVVAL_GET(reg(NVB197_SET_CT_SELECT), NVB197, SET_CT_SELECT, TARGET_COUNT) &&
          NVVAL_GET(reg(NVB197_SET_COLOR_TARGET_FORMAT(i)), NVB197, SET_COLOR_TARGET_FORMAT, V))
         error("render target %u is not bound, but the draw writes to it", i);
   }
   if (!e.zeta.present && NVVAL_GET(reg(NVB197_SET_ZT_SELECT), NVB197, SET_ZT_SELECT, TARGET_COUNT))
      error("no depth buffer is bound, but the draw uses one");
   for (const ExpectTarget *t : {&e.color[0], &e.color[1], &e.zeta}) {
      if (t->present && (reg(NVB197_SET_SURFACE_CLIP_HORIZONTAL) != t->width << 16 ||
                         reg(NVB197_SET_SURFACE_CLIP_VERTICAL) != t->height << 16))
         error("rendering is clipped to %x %x in targets of %ux%u", reg(NVB197_SET_SURFACE_CLIP_HORIZONTAL),
               reg(NVB197_SET_SURFACE_CLIP_VERTICAL), t->width, t->height);
   }
   check_target(e.zeta, 8, reg(NVB197_SET_ZT_SIZE_A), reg(NVB197_SET_ZT_SIZE_B), DEPTH_BUFFER,
                model_->address3d(NVB197_SET_ZT_A));
   if (e.zeta.present)
      surface_written_[model_->address3d(NVB197_SET_ZT_A)] = now;
   if (!bindings_->error.empty())
      error("%s", bindings_->error.c_str());
   state_seen(true);
   expected_.pop_front();
   executed_++;
   seen.draws++;
}

/* Everything a draw or clear depends on by value. Addresses are left out:
 * what they point to has been checked, and where things lie may differ. */
struct StateMethod { uint16_t method; bool compiler, clear; int8_t stream; };
static const std::vector<StateMethod> &
state_methods()
{
   static const std::vector<StateMethod> methods = [] {
      std::vector<StateMethod> v;
      for (uint32_t m = 0x100; m < NVB197_SET_MME_SHADOW_SCRATCH(0); m += 4) {
         if (!stream_is_state(m) || stream_is_address(m) || stream_is_address(m - 4))
            continue;
         bool program = false, registers = false;
         for (unsigned j = 0; j < 6; j++) {
            program |= m == NVB197_SET_PIPELINE_PROGRAM(j);
            registers |= m == NVB197_SET_PIPELINE_REGISTER_COUNT(j);
         }
         /* Checked at each clear. ZCULL is on only in passes which start with
          * a clear. */
         const bool clear = (m >= NVB197_SET_COLOR_CLEAR_VALUE(0) && m <= NVB197_SET_COLOR_CLEAR_VALUE(3)) ||
                            m == NVB197_SET_Z_CLEAR_VALUE || m == NVB197_SET_STENCIL_CLEAR_VALUE ||
                            m == NVB197_SET_CLEAR_RECT_HORIZONTAL || m == NVB197_SET_CLEAR_RECT_VERTICAL ||
                            m == NVB197_SET_ACTIVE_ZCULL_REGION;
         int stream = -1;
         for (int j = 0; j < 32; j++) {
            if (m == NVB197_SET_VERTEX_STREAM_A_FORMAT(j) || m == NVB197_SET_VERTEX_STREAM_A_FREQUENCY(j) ||
                m == NVB197_SET_VERTEX_STREAM_INSTANCE_A(j))
               stream = j;
         }
         if (!program)
            v.push_back({uint16_t(m), registers, clear, int8_t(stream)});
      }
      return v;
   }();
   return methods;
}

void
Check::state_seen(bool draw)
{
   std::vector<Change> changed;
   for (const StateMethod &m : state_methods()) {
      /* How to step through a stream without data makes no difference. */
      if (m.stream >= 0 && !(streams_read_ & 1u << m.stream))
         continue;
      const uint32_t v = reg(m.method);
      Shown &last = shown_[m.method / 4];
      if (last.logged != v) {
         last.logged = v;
         log("%s%04x %s = %x\n", m.compiler ? "~" : "  ", m.method, stream_method_name(m.method), v);
      }
      if (draw && !m.compiler && !m.clear && last.drawn != v) {
         last.drawn = v;
         changed.push_back({m.method, v});
      }
   }
   const std::string zcull = model_->zcull_changes();
   if (!zcull.empty())
      log("  ZCULL subregions %s\n", zcull.c_str());
   if (draw)
      changes_[flushing_].push_back(std::move(changed));
}

/* ------------------------------------------------------------------ */
/* Objects                                                              */

Words
Check::contents(UINT bytes)
{
   auto words = std::make_shared<std::vector<uint32_t>>(bytes / 4);
   serial_++;
   for (uint32_t i = 0; i < words->size(); i++)
      (*words)[i] = pattern(serial_, i);
   return words;
}

std::unique_ptr<BufferRef>
Check::new_buffer(UINT bytes, UINT bind, UINT usage, bool initial, UINT misc)
{
   auto b = std::make_unique<BufferRef>();
   b->bytes = bytes;
   b->bind = bind;
   b->usage = usage;
   b->misc = misc;
   b->data = initial ? contents(bytes) : std::make_shared<std::vector<uint32_t>>(bytes / 4);
   b->object = d3d_->buffer(bytes, bind, usage, initial ? b->data->data() : nullptr, misc);
   b->used = initial ? bytes : 0;
   return b;
}

std::unique_ptr<TextureRef>
Check::new_texture(DXGI_FORMAT format, UINT bind, UINT usage, UINT mips, UINT layers, int group)
{
   auto t = std::make_unique<TextureRef>();
   const uint32_t n = extents_++;
   t->desc = {40 + n % 64, 40 + n / 64, mips, layers, format, bind, usage};
   if (group >= 0) {
      /* The hardware is given a multiple of the tile width for targets, and
       * the runtime takes only targets of the same size together. */
      t->group = group;
      t->desc.width = 128;
      t->desc.height = 200 + group;
   }
   std::vector<uint32_t> data;
   if (group < 0 && usage == D3D10_DDI_USAGE_DEFAULT) {
      /* Every subresource starts with the same texels; only the first is
       * looked at, and each level is tightly packed for its own width. */
      Words w = contents(t->desc.width * t->desc.height * 4);
      t->desc.data = nullptr;
      t->object = d3d_->texture(t->desc);
      for (UINT sub = 0; sub < mips * layers; sub++) {
         const UINT mip = sub % mips, width = std::max(1u, t->desc.width >> mip);
         d3d_->ddi.pfnResourceUpdateSubresourceUP(d3d_->h, t->object.handle, sub, nullptr, w->data(), width * 4, 0, 0);
      }
      t->serial = serial_;
   } else {
      t->object = d3d_->texture(t->desc);
   }
   if (bind & D3D10_DDI_BIND_SHADER_RESOURCE)
      t->view = d3d_->srv(t->object, t->desc);
   if (bind & D3D10_DDI_BIND_RENDER_TARGET)
      t->target = d3d_->rtv(t->object, t->desc);
   if (bind & D3D10_DDI_BIND_DEPTH_STENCIL)
      t->zeta = d3d_->dsv(t->object, t->desc);
   return t;
}

std::unique_ptr<BufferViewRef>
Check::new_view(BufferRef *buffer)
{
   auto v = std::make_unique<BufferViewRef>();
   v->buffer = buffer;
   v->element = chance(50) ? 16 : 4;
   const UINT elements = buffer->bytes / v->element;
   v->first = pick(4) * 16;
   v->count = 1 + pick(elements - v->first);
   v->object = d3d_->buffer_srv(buffer->object, v->element == 16 ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R32_FLOAT,
                                v->first, v->count);
   return v;
}

std::unique_ptr<ShaderRef>
Check::new_shader(Stage stage)
{
   auto s = std::make_unique<ShaderRef>();
   ShaderDesc &d = s->desc;
   s->stage = stage;
   for (unsigned n = pick(5); n; n--)
      d.constant_buffers |= 1u << pick(chance(70) ? 4 : D3D_CB_SLOTS);
   if (chance(10))
      d.constant_buffers = (1u << D3D_CB_SLOTS) - 1;
   d.constant_rows = 1u << pick(6);
   if (stage == STAGE_PS || chance(20)) {
      for (unsigned n = pick(stage == STAGE_PS ? 7 : 2); n; n--)
         d.textures |= 1u << pick(chance(80) ? 8 : 32);
      if (chance(10))
         d.high_texture = 32 + pick(D3D_SRV_SLOTS - 32);
      d.samplers = 1 + pick(chance(90) ? 3 : D3D_SAMPLER_SLOTS);
      d.array_textures = chance(20);
      if (chance(30))
         d.texel_buffers = 1u << pick(32);
   }
   d.texel_buffers &= ~d.textures;
   d.inputs = stage == STAGE_VS ? 1 + pick(4) : stage == STAGE_PS ? 1 + pick(2) : 1;
   d.salt = serial_++;
   s->object = d3d_->shader(stage, d);
   s->name = std::string(stage_name[stage]) + " " + std::to_string(d.salt);
   return s;
}

std::unique_ptr<LayoutRef>
Check::new_layout()
{
   static const struct { DXGI_FORMAT format; UINT bytes; } formats[] = {
      {DXGI_FORMAT_R32G32B32A32_FLOAT, 16}, {DXGI_FORMAT_R32G32_FLOAT, 8}, {DXGI_FORMAT_R8G8B8A8_UNORM, 4},
      {DXGI_FORMAT_R8G8B8A8_UINT, 4}, {DXGI_FORMAT_R16G16_SINT, 4}, {DXGI_FORMAT_R32G32B32_FLOAT, 12},
   };
   auto l = std::make_unique<LayoutRef>();
   UINT offset[4] = {};
   const unsigned slots = 1 + pick(4);
   for (UINT i = 0; i < 4; i++) {
      const auto &f = formats[pick(std::size(formats))];
      const UINT slot = pick(slots);
      const bool instanced = slot == 3;
      l->elements.push_back({slot, offset[slot], f.format, instanced ? D3D10_DDI_INPUT_PER_INSTANCE_DATA :
                             D3D10_DDI_INPUT_PER_VERTEX_DATA, instanced ? 1u : 0u, i});
      offset[slot] += f.bytes;
   }
   l->object = d3d_->layout(l->elements.data(), l->elements.size());
   return l;
}

void
Check::create()
{
   for (UINT bytes : {16, 64, 256, 256, 512, 1024, 4096, 4096, 65536})
      constants_.push_back(new_buffer(bytes, D3D10_DDI_BIND_CONSTANT_BUFFER, D3D10_DDI_USAGE_DYNAMIC, chance(50)));
   for (UINT bytes : {64, 256, 2048, 65536})
      constants_.push_back(new_buffer(bytes, D3D10_DDI_BIND_CONSTANT_BUFFER, D3D10_DDI_USAGE_DEFAULT, true));
   for (UINT i = 0; i < 6; i++) {
      vertices_.push_back(new_buffer(1024 << pick(4), D3D10_DDI_BIND_VERTEX_BUFFER,
                                     i < 3 ? D3D10_DDI_USAGE_DYNAMIC : D3D10_DDI_USAGE_DEFAULT, i >= 3));
      indices_.push_back(new_buffer(512 << pick(4), D3D10_DDI_BIND_INDEX_BUFFER,
                                    i < 2 ? D3D10_DDI_USAGE_DYNAMIC : D3D10_DDI_USAGE_DEFAULT, i >= 2));
   }
   vertices_.push_back(new_buffer(8192, D3D10_DDI_BIND_VERTEX_BUFFER | D3D10_DDI_BIND_INDEX_BUFFER |
                                  D3D10_DDI_BIND_SHADER_RESOURCE, D3D10_DDI_USAGE_DEFAULT, true));
   vertices_[0]->append = vertices_[1]->append = indices_[0]->append = true;
   for (UINT i = 0; i < 4; i++)
      tables_.push_back(new_buffer(4096 << pick(3), D3D10_DDI_BIND_SHADER_RESOURCE,
                                   i < 2 ? D3D10_DDI_USAGE_DYNAMIC : D3D10_DDI_USAGE_DEFAULT, i >= 2));
   for (auto &t : tables_)
      for (unsigned i = 0; i < 2; i++)
         views_.push_back(new_view(t.get()));
   views_.push_back(new_view(vertices_.back().get()));
   for (UINT i = 0; i < 12; i++) {
      const bool dynamic = i < 3;
      textures_.push_back(new_texture(DXGI_FORMAT_R8G8B8A8_UNORM, D3D10_DDI_BIND_SHADER_RESOURCE,
                                      dynamic ? D3D10_DDI_USAGE_DYNAMIC : D3D10_DDI_USAGE_DEFAULT,
                                      dynamic ? 1 : 1 + pick(4), dynamic || chance(70) ? 1 : 2 + pick(3)));
   }
   static const struct { DXGI_FORMAT color[3], zeta; } groups[TARGET_GROUPS] = {
      {{DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32_UINT}, DXGI_FORMAT_D24_UNORM_S8_UINT},
      {{DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R32_SINT}, DXGI_FORMAT_D32_FLOAT},
      {{DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM}, DXGI_FORMAT_D24_UNORM_S8_UINT},
   };
   for (unsigned g = 0; g < TARGET_GROUPS; g++) {
      for (DXGI_FORMAT f : groups[g].color) {
         if (f != DXGI_FORMAT_UNKNOWN)
            colors_.push_back(new_texture(f, D3D10_DDI_BIND_RENDER_TARGET | D3D10_DDI_BIND_SHADER_RESOURCE,
                                          D3D10_DDI_USAGE_DEFAULT, 1, 1, g));
      }
      zetas_.push_back(new_texture(groups[g].zeta, D3D10_DDI_BIND_DEPTH_STENCIL, D3D10_DDI_USAGE_DEFAULT, 1, 1, g));
   }
   for (UINT i = 0; i < 6; i++) {
      auto s = std::make_unique<SamplerRef>();
      s->max_lod = 16 * (1 + sampler_lods_++ % 200);
      s->object = d3d_->sampler(s->max_lod / 256.0f);
      samplers_.push_back(std::move(s));
   }
   for (UINT i = 0; i < 6; i++) shaders_[STAGE_VS].push_back(new_shader(STAGE_VS));
   for (UINT i = 0; i < 2; i++) shaders_[STAGE_GS].push_back(new_shader(STAGE_GS));
   for (UINT i = 0; i < 9; i++) shaders_[STAGE_PS].push_back(new_shader(STAGE_PS));
   for (UINT i = 0; i < 5; i++) layouts_.push_back(new_layout());
   blends_.push_back(d3d_->blend(false));
   blends_.push_back(d3d_->blend(true));
   blends_.push_back(d3d_->blend(true, 7, D3D10_DDI_BLEND_ONE));
   blends_.push_back(d3d_->blend(false, 0));
   depths_.push_back(d3d_->depth(true, true));
   depths_.push_back(d3d_->depth(true, false, D3D10_DDI_COMPARISON_LESS_EQUAL));
   depths_.push_back(d3d_->depth(false, false));
   depths_.push_back(d3d_->depth(true, true, D3D10_DDI_COMPARISON_GREATER, true));
   rasters_.push_back(d3d_->raster(D3D10_DDI_CULL_BACK));
   rasters_.push_back(d3d_->raster(D3D10_DDI_CULL_NONE, true));
   rasters_.push_back(d3d_->raster(D3D10_DDI_CULL_FRONT, false, 16));
   rasters_.push_back(d3d_->raster(D3D10_DDI_CULL_NONE, true, 0, D3D10_DDI_FILL_WIREFRAME));
   staging_ = d3d_->buffer(65536, 0, D3D10_DDI_USAGE_STAGING);
   for (Event *q : {&event_, &occlusion_}) {
      const D3D10DDIARG_CREATEQUERY desc = {q == &event_ ? D3D10DDI_QUERY_EVENT : D3D10DDI_QUERY_OCCLUSION, 0};
      q->object.reset(d3d_->ddi.pfnCalcPrivateQuerySize(d3d_->h, &desc));
      d3d_->ddi.pfnCreateQuery(d3d_->h, &desc, q->object.handle, {q->object.memory.get()});
      q->pending = q->active = false;
   }
   healthy("creation");
}

/* The runtime usually destroys every object before the device, but a driver
 * cannot rely on it. */
void
Check::destroy()
{
   auto &ddi = d3d_->ddi;
   const D3D10DDI_HDEVICE h = d3d_->h;
   if (occlusion_.active) ddi.pfnQueryEnd(h, occlusion_.object.handle);
   for (Event *q : {&event_, &occlusion_}) ddi.pfnDestroyQuery(h, q->object.handle);
   for (auto &v : views_) ddi.pfnDestroyShaderResourceView(h, v->object.handle);
   for (auto *list : {&textures_, &colors_, &zetas_}) {
      for (auto &t : *list) {
         if (t->view) ddi.pfnDestroyShaderResourceView(h, t->view.handle);
         if (t->target) ddi.pfnDestroyRenderTargetView(h, t->target.handle);
         if (t->zeta) ddi.pfnDestroyDepthStencilView(h, t->zeta.handle);
         ddi.pfnDestroyResource(h, t->object.handle);
      }
   }
   for (auto *list : {&constants_, &vertices_, &indices_, &tables_})
      for (auto &b : *list) ddi.pfnDestroyResource(h, b->object.handle);
   ddi.pfnDestroyResource(h, staging_.handle);
   for (auto &s : samplers_) ddi.pfnDestroySampler(h, s->object.handle);
   for (auto &list : shaders_)
      for (auto &s : list) ddi.pfnDestroyShader(h, s->object.handle);
   for (auto &l : layouts_) ddi.pfnDestroyElementLayout(h, l->object.handle);
   for (auto &o : blends_) ddi.pfnDestroyBlendState(h, o.handle);
   for (auto &o : depths_) ddi.pfnDestroyDepthStencilState(h, o.handle);
   for (auto &o : rasters_) ddi.pfnDestroyRasterizerState(h, o.handle);
   healthy("destruction");
}

void
Check::forget()
{
   now_ = {};
   views_.clear();
   for (auto *list : {&textures_, &colors_, &zetas_}) list->clear();
   for (auto *list : {&constants_, &vertices_, &indices_, &tables_}) list->clear();
   for (auto &list : shaders_) list.clear();
   samplers_.clear();
   layouts_.clear();
   blends_.clear();
   depths_.clear();
   rasters_.clear();
   event_ = {};
   occlusion_ = {};
   staging_ = {};
}

/* ------------------------------------------------------------------ */
/* Operations                                                           */

void
Check::set_shader(unsigned stage, ShaderRef *shader)
{
   const D3D10DDI_HSHADER handle = shader ? shader->object.handle : D3D10DDI_HSHADER{};
   (stage == STAGE_VS ? d3d_->ddi.pfnVsSetShader : stage == STAGE_GS ? d3d_->ddi.pfnGsSetShader :
                                                                       d3d_->ddi.pfnPsSetShader)(d3d_->h, handle);
   now_.stage[stage].shader = shader;
}

void
Check::set_constants(unsigned stage)
{
   const UINT start = pick(chance(80) ? 4 : D3D_CB_SLOTS), count = 1 + pick(std::min(3u, D3D_CB_SLOTS - start));
   D3D10DDI_HRESOURCE handles[3] = {};
   UINT first[3] = {}, sizes[3] = {};
   const bool ranges = chance(40);
   for (UINT i = 0; i < count; i++) {
      BufferRef *b = chance(90) ? any(constants_) : nullptr;
      if (b && b->offered)
         b = nullptr;
      auto &slot = now_.stage[stage].cb[start + i];
      slot.buffer = b;
      slot.offset = 0;
      slot.bytes = 65536;
      if (ranges) {
         /* Units of 16 float4, up to 4096 of them, and not always inside. */
         first[i] = 16 * pick(5);
         sizes[i] = 16 * (chance(5) ? 0 : 1 + pick(chance(80) ? 16 : 256));
         slot.offset = first[i] * 16;
         slot.bytes = sizes[i] * 16;
      }
      if (b)
         handles[i] = b->object.handle;
   }
   (stage == STAGE_VS ? d3d_->ddi.pfnVsSetConstantBuffers : stage == STAGE_GS ? d3d_->ddi.pfnGsSetConstantBuffers :
    d3d_->ddi.pfnPsSetConstantBuffers)(d3d_->h, start, count, handles, ranges ? first : nullptr, ranges ? sizes : nullptr);
}

void
Check::set_resources(unsigned stage)
{
   const UINT start = pick(chance(85) ? 8 : D3D_SRV_SLOTS), count = 1 + pick(std::min(4u, D3D_SRV_SLOTS - start));
   D3D10DDI_HSHADERRESOURCEVIEW handles[4] = {};
   for (UINT i = 0; i < count; i++) {
      SrvSlot slot;
      if (chance(15)) {
         slot.buffer = any(views_);
         if (slot.buffer->buffer->offered)
            slot.buffer = nullptr;
      } else if (chance(90)) {
         slot.texture = chance(75) ? any(textures_) : any(colors_);
         if (bound(slot.texture) || slot.texture->offered || (slot.texture->desc.format != DXGI_FORMAT_R8G8B8A8_UNORM &&
                                    slot.texture->desc.format != DXGI_FORMAT_R16G16B16A16_FLOAT))
            slot.texture = nullptr;
      }
      now_.stage[stage].srv[start + i] = slot;
      if (slot.texture)
         handles[i] = slot.texture->view.handle;
      if (slot.buffer)
         handles[i] = slot.buffer->object.handle;
   }
   (stage == STAGE_VS ? d3d_->ddi.pfnVsSetShaderResources : stage == STAGE_GS ? d3d_->ddi.pfnGsSetShaderResources :
    d3d_->ddi.pfnPsSetShaderResources)(d3d_->h, start, count, handles);
}

void
Check::set_samplers(unsigned stage)
{
   const UINT start = pick(chance(85) ? 3 : D3D_SAMPLER_SLOTS), count = 1 + pick(std::min(3u, D3D_SAMPLER_SLOTS - start));
   D3D10DDI_HSAMPLER handles[3] = {};
   for (UINT i = 0; i < count; i++) {
      SamplerRef *s = chance(90) ? any(samplers_) : nullptr;
      now_.stage[stage].sampler[start + i] = s;
      if (s)
         handles[i] = s->object.handle;
   }
   (stage == STAGE_VS ? d3d_->ddi.pfnVsSetSamplers : stage == STAGE_GS ? d3d_->ddi.pfnGsSetSamplers :
    d3d_->ddi.pfnPsSetSamplers)(d3d_->h, start, count, handles);
}

void
Check::set_vertices()
{
   const UINT start = pick(4), count = 1 + pick(4 - start);
   D3D10DDI_HRESOURCE handles[4] = {};
   UINT strides[4] = {}, offsets[4] = {};
   for (UINT i = 0; i < count; i++) {
      BufferRef *b = chance(92) ? any(vertices_) : nullptr;
      if (b && b->offered)
         b = nullptr;
      strides[i] = 4 * (4 + pick(13));
      offsets[i] = b ? 4 * pick(b->bytes / 16) : 0;
      if (b && chance(3))
         offsets[i] = b->bytes; /* nothing left to read */
      now_.vb[start + i].buffer = b;
      now_.vb[start + i].stride = strides[i];
      now_.vb[start + i].offset = offsets[i];
      if (b)
         handles[i] = b->object.handle;
   }
   d3d_->ddi.pfnIaSetVertexBuffers(d3d_->h, start, count, handles, strides, offsets);
}

void
Check::set_indices()
{
   BufferRef *b = chance(97) ? any(indices_) : nullptr;
   if (chance(10))
      b = vertices_.back().get();
   if (b && b->offered)
      b = nullptr;
   now_.ib = b;
   now_.ib32 = chance(30);
   now_.ib_offset = b ? 4 * pick(b->bytes / 16) : 0;
   d3d_->ddi.pfnIaSetIndexBuffer(d3d_->h, b ? b->object.handle : D3D10DDI_HRESOURCE{},
                                 now_.ib32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, now_.ib_offset);
}

void
Check::set_targets()
{
   const unsigned count = pick(3), group = pick(TARGET_GROUPS);
   TextureRef *next[2] = {}, *zeta = chance(70) ? zetas_[group].get() : nullptr;
   for (unsigned i = 0; i < count; i++) {
      if (chance(10))
         continue;
      do next[i] = any(colors_);
      while (next[i]->group != group);
   }
   if (next[1] == next[0])
      next[1] = nullptr;
   /* The runtime unbinds what is about to become a target. */
   for (unsigned s = 0; s < STAGES; s++) {
      for (UINT slot = 0; slot < D3D_SRV_SLOTS; slot++) {
         SrvSlot &v = now_.stage[s].srv[slot];
         if (!v.texture || (v.texture != next[0] && v.texture != next[1]))
            continue;
         const D3D10DDI_HSHADERRESOURCEVIEW none = {};
         (s == STAGE_VS ? d3d_->ddi.pfnVsSetShaderResources : s == STAGE_GS ? d3d_->ddi.pfnGsSetShaderResources :
          d3d_->ddi.pfnPsSetShaderResources)(d3d_->h, slot, 1, &none);
         v = {};
      }
   }
   D3D10DDI_HRENDERTARGETVIEW views[2] = {};
   for (unsigned i = 0; i < 2; i++) {
      now_.color[i] = next[i];
      if (next[i])
         views[i] = next[i]->target.handle;
   }
   now_.zeta = zeta;
   d3d_->ddi.pfnSetRenderTargets(d3d_->h, views, count, 8 - count, zeta ? zeta->zeta.handle : D3D10DDI_HDEPTHSTENCILVIEW{},
                                 nullptr, nullptr, 0, 0, 0, 0);
}

void
Check::set_viewports()
{
   D3D10_DDI_VIEWPORT v[2];
   const UINT count = chance(4) ? 0 : chance(90) ? 1 : 2;
   for (UINT i = 0; i < count; i++)
      v[i] = {float(pick(8)), float(pick(8)), float(8 + pick(32)), float(8 + pick(32)), 0.0f, chance(80) ? 1.0f : 0.5f};
   d3d_->ddi.pfnSetViewports(d3d_->h, count, 16 - count, v);
   now_.viewports = count;
}

/* Contents a discard leaves behind are undefined, so all of them are written. */
void
Check::discard(BufferRef &b)
{
   const bool constant = b.bind & D3D10_DDI_BIND_CONSTANT_BUFFER, table = b.bind & D3D10_DDI_BIND_SHADER_RESOURCE;
   auto &ddi = d3d_->ddi;
   D3D10DDI_MAPPED_SUBRESOURCE m = {};
   (constant ? ddi.pfnDynamicConstantBufferMapDiscard : table ? ddi.pfnDynamicResourceMapDiscard :
    ddi.pfnDynamicIABufferMapDiscard)(d3d_->h, b.object.handle, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &m);
   if (device_->errors || !m.pData) {
      error("discard failed: 0x%08x", (unsigned)device_->error);
      return;
   }
   if (b.append) {
      auto words = std::make_shared<std::vector<uint32_t>>(b.bytes / 4);
      const UINT bytes = std::min(b.bytes, 64 * (1 + pick(8)));
      serial_++;
      for (uint32_t i = 0; i < bytes / 4; i++)
         (*words)[i] = pattern(serial_, i);
      memcpy(m.pData, words->data(), bytes);
      b.data = words;
      b.used = bytes;
   } else {
      b.data = contents(b.bytes);
      b.used = b.bytes;
      memcpy(m.pData, b.data->data(), b.bytes);
   }
   (constant ? ddi.pfnDynamicConstantBufferUnmap : table ? ddi.pfnDynamicResourceUnmap : ddi.pfnDynamicIABufferUnmap)(
      d3d_->h, b.object.handle, 0);
}

/* Adds data behind what earlier draws may read. */
void
Check::append(BufferRef &b)
{
   const UINT bytes = 64 * (1 + pick(8));
   if (!b.used || b.used + bytes > b.bytes) {
      discard(b);
      return;
   }
   D3D10DDI_MAPPED_SUBRESOURCE m = {};
   d3d_->ddi.pfnDynamicIABufferMapNoOverwrite(d3d_->h, b.object.handle, 0, D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &m);
   if (device_->errors || !m.pData) {
      error("append failed: 0x%08x", (unsigned)device_->error);
      return;
   }
   auto words = std::make_shared<std::vector<uint32_t>>(*b.data);
   serial_++;
   for (uint32_t i = b.used / 4; i < (b.used + bytes) / 4; i++)
      (*words)[i] = pattern(serial_, i);
   memcpy(static_cast<uint8_t *>(m.pData) + b.used, words->data() + b.used / 4, bytes);
   b.data = words;
   b.used += bytes;
   d3d_->ddi.pfnDynamicIABufferUnmap(d3d_->h, b.object.handle, 0);
}

void
Check::update(BufferRef &b)
{
   const bool constant = b.bind & D3D10_DDI_BIND_CONSTANT_BUFFER;
   const auto call = constant ? d3d_->ddi.pfnDefaultConstantBufferUpdateSubresourceUP : d3d_->ddi.pfnResourceUpdateSubresourceUP;
   if (constant || chance(50)) {
      b.data = contents(b.bytes);
      call(d3d_->h, b.object.handle, 0, nullptr, b.data->data(), b.bytes, 0, 0);
   } else {
      const UINT begin = 4 * pick(b.bytes / 4), bytes = 4 * (1 + pick((b.bytes - begin) / 4));
      auto words = std::make_shared<std::vector<uint32_t>>(*b.data);
      serial_++;
      for (uint32_t i = begin / 4; i < (begin + bytes) / 4; i++)
         (*words)[i] = pattern(serial_, i);
      const D3D10_DDI_BOX box = {LONG(begin), 0, 0, LONG(begin + bytes), 1, 1};
      call(d3d_->h, b.object.handle, 0, &box, words->data() + begin / 4, bytes, 0, 0);
      b.data = words;
   }
}

/* A dynamic buffer can be a source, a default one also a destination. */
void
Check::copy_buffer()
{
   auto &list = chance(50) ? vertices_ : tables_;
   BufferRef &dst = *any(list), &src = *any(chance(50) ? vertices_ : tables_);
   if (dst.usage != D3D10_DDI_USAGE_DEFAULT || &src == &dst || dst.offered || src.offered)
      return;
   const UINT limit = std::min(src.used, dst.bytes);
   if (!limit)
      return;
   const UINT bytes = 4 * (1 + pick(limit / 4)), from = 4 * pick((src.used - bytes) / 4 + 1), to = 4 * pick((dst.bytes - bytes) / 4 + 1);
   const D3D10_DDI_BOX box = {LONG(from), 0, 0, LONG(from + bytes), 1, 1};
   d3d_->ddi.pfnResourceCopyRegion(d3d_->h, dst.object.handle, 0, to, 0, 0, src.object.handle, 0, &box, 0);
   auto words = std::make_shared<std::vector<uint32_t>>(*dst.data);
   memcpy(words->data() + to / 4, src.data->data() + from / 4, bytes);
   dst.data = words;
   use(&src, "a copy source");
   use(&dst, "a copy destination");
}

void
Check::update_texture(TextureRef &t)
{
   const UINT width = t.desc.width, height = t.desc.height;
   if (t.desc.usage == D3D10_DDI_USAGE_DYNAMIC) {
      D3D10DDI_MAPPED_SUBRESOURCE m = {};
      d3d_->ddi.pfnDynamicResourceMapDiscard(d3d_->h, t.object.handle, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &m);
      if (device_->errors || !m.pData) {
         error("texture discard failed: 0x%08x", (unsigned)device_->error);
         return;
      }
      const Words w = contents(width * height * 4);
      for (UINT y = 0; y < height; y++)
         memcpy(static_cast<uint8_t *>(m.pData) + y * m.RowPitch, w->data() + y * width, width * 4);
      d3d_->ddi.pfnDynamicResourceUnmap(d3d_->h, t.object.handle, 0);
      t.serial = serial_;
   } else if (chance(50)) {
      const Words w = contents(width * height * 4);
      d3d_->ddi.pfnResourceUpdateSubresourceUP(d3d_->h, t.object.handle, 0, nullptr, w->data(), width * 4, 0, 0);
      t.serial = serial_;
   } else {
      /* Part of the first level: its contents are then a mixture. */
      const UINT x = pick(width / 2), y = pick(height / 2), w = 1 + pick(width / 2), h = 1 + pick(height / 2);
      const Words data = contents(w * h * 4);
      const D3D10_DDI_BOX box = {LONG(x), LONG(y), 0, LONG(x + w), LONG(y + h), 1};
      d3d_->ddi.pfnResourceUpdateSubresourceUP(d3d_->h, t.object.handle, 0, &box, data->data(), w * 4, 0, 0);
      t.serial = 0;
   }
   use(&t, "an updated texture");
}

void
Check::clear()
{
   serial_++;
   if (chance(60)) {
      TextureRef &t = chance(70) && now_.color[0] ? *now_.color[0] : *any(colors_);
      if (t.offered)
         return;
      FLOAT color[4] = {serial_ / 1048576.0f, 0.25f, 0.5f, chance(50) ? 1.0f : 0.0f};
      if (t.desc.format == DXGI_FORMAT_R32_UINT || t.desc.format == DXGI_FORMAT_R32_SINT)
         color[0] = float(serial_ % 1000);
      d3d_->ddi.pfnClearRenderTargetView(d3d_->h, t.target.handle, color);
      memcpy(t.clear, color, sizeof(color));
      t.cleared = true;
      use(&t, "a cleared target");
   } else {
      TextureRef &t = now_.zeta ? *now_.zeta : *any(zetas_);
      const FLOAT depth = serial_ / 1048576.0f;
      const bool stencil = t.desc.format == DXGI_FORMAT_D24_UNORM_S8_UINT;
      d3d_->ddi.pfnClearDepthStencilView(d3d_->h, t.zeta.handle, D3D10_DDI_CLEAR_DEPTH | (stencil ? D3D10_DDI_CLEAR_STENCIL : 0),
                                         depth, UINT8(serial_));
      memcpy(&t.clear[0], &depth, 4);
      t.clear[1] = stencil ? serial_ & 0xff : 0;
      t.cleared = true;
      use(&t, "a cleared target");
   }
}

/* An event signals only after everything before it has finished. */
void
Check::event()
{
   auto &ddi = d3d_->ddi;
   /* How far the GPU is must not change what the rest of the run does. */
   const bool flush = chance(50), occlusion = chance(60);
   const auto poll = [&](const Event &q, void *data, UINT bytes, const char *what) {
      ddi.pfnQueryGetData(d3d_->h, q.object.handle, data, bytes, flush ? 0 : D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
      const bool done = !device_->errors;
      if (!done && device_->error != DXGI_DDI_ERR_WASSTILLDRAWING)
         error("%s reported 0x%08x", what, (unsigned)device_->error);
      device_->errors = 0;
      if (done && executed_ < q.draws)
         error("%s was ready after %" PRIu64 " of %" PRIu64 " draws", what, executed_, q.draws);
      return done && !failed();
   };
   if (occlusion && !occlusion_.active) {
      /* Its last result, if the GPU is done, and the next one. */
      UINT64 samples = 0;
      if (occlusion_.pending && poll(occlusion_, &samples, sizeof(samples), "an occlusion query")) {
         if (samples != occlusion_.samples)
            error("an occlusion query counted %" PRIu64 " samples of %" PRIu64, samples, occlusion_.samples);
         seen.queries++;
      }
      ddi.pfnQueryBegin(d3d_->h, occlusion_.object.handle);
      occlusion_.active = true;
      occlusion_.pending = false;
      occlusion_.samples = 0;
   } else if (occlusion) {
      ddi.pfnQueryEnd(d3d_->h, occlusion_.object.handle);
      occlusion_.active = false;
      occlusion_.pending = true;
      occlusion_.draws = draws_expected_;
   }
   if (!event_.pending) {
      ddi.pfnQueryEnd(d3d_->h, event_.object.handle);
      event_.pending = true;
      event_.draws = draws_expected_;
   } else {
      BOOL done = FALSE;
      if (!poll(event_, &done, sizeof(done), "an event"))
         return;
      if (!done)
         error("an event is ready, but not signalled");
      event_.pending = false;
      seen.events++;
   }
}

/* Copies to memory the CPU can read, which has to wait for the GPU. */
void
Check::read_back()
{
   BufferRef &b = *any(chance(50) ? vertices_ : tables_);
   if (b.offered || !b.used)
      return;
   const D3D10_DDI_BOX box = {0, 0, 0, LONG(b.used), 1, 1};
   d3d_->ddi.pfnResourceCopyRegion(d3d_->h, staging_.handle, 0, 0, 0, 0, b.object.handle, 0, &box, 0);
   D3D10DDI_MAPPED_SUBRESOURCE m = {};
   d3d_->ddi.pfnStagingResourceMap(d3d_->h, staging_.handle, 0, D3D10_DDI_MAP_READ, 0, &m);
   if (device_->errors || !m.pData) {
      error("reading back failed: 0x%08x", (unsigned)device_->error);
      return;
   }
   if (memcmp(m.pData, b.data->data(), b.used))
      error("read back %x, should be %x", *static_cast<uint32_t *>(m.pData), (*b.data)[0]);
   d3d_->ddi.pfnStagingResourceUnmap(d3d_->h, staging_.handle, 0);
   seen.readbacks++;
}

void
Check::unbind(const BufferRef *b)
{
   auto &ddi = d3d_->ddi;
   const D3D10DDI_HRESOURCE none = {};
   const UINT zero = 0;
   for (unsigned s = 0; s < STAGES; s++) {
      for (UINT i = 0; i < D3D_CB_SLOTS; i++) {
         if (now_.stage[s].cb[i].buffer != b)
            continue;
         (s == STAGE_VS ? ddi.pfnVsSetConstantBuffers : s == STAGE_GS ? ddi.pfnGsSetConstantBuffers :
          ddi.pfnPsSetConstantBuffers)(d3d_->h, i, 1, &none, nullptr, nullptr);
         now_.stage[s].cb[i] = {};
      }
      for (UINT i = 0; i < D3D_SRV_SLOTS; i++) {
         SrvSlot &v = now_.stage[s].srv[i];
         if (!v.buffer || v.buffer->buffer != b)
            continue;
         const D3D10DDI_HSHADERRESOURCEVIEW empty = {};
         (s == STAGE_VS ? ddi.pfnVsSetShaderResources : s == STAGE_GS ? ddi.pfnGsSetShaderResources :
          ddi.pfnPsSetShaderResources)(d3d_->h, i, 1, &empty);
         v = {};
      }
   }
   for (UINT i = 0; i < 4; i++) {
      if (now_.vb[i].buffer != b)
         continue;
      ddi.pfnIaSetVertexBuffers(d3d_->h, i, 1, &none, &zero, &zero);
      now_.vb[i] = {};
   }
   if (now_.ib == b) {
      ddi.pfnIaSetIndexBuffer(d3d_->h, none, DXGI_FORMAT_R16_UINT, 0);
      now_.ib = nullptr;
   }
}

void
Check::unbind(const TextureRef *t)
{
   for (unsigned s = 0; s < STAGES; s++) {
      for (UINT i = 0; i < D3D_SRV_SLOTS; i++) {
         SrvSlot &v = now_.stage[s].srv[i];
         if (v.texture != t)
            continue;
         const D3D10DDI_HSHADERRESOURCEVIEW empty = {};
         (s == STAGE_VS ? d3d_->ddi.pfnVsSetShaderResources : s == STAGE_GS ? d3d_->ddi.pfnGsSetShaderResources :
          d3d_->ddi.pfnPsSetShaderResources)(d3d_->h, i, 1, &empty);
         v = {};
      }
   }
}

/* Offered memory may go away until it is reclaimed; this host never takes
 * it, so everything has to be there afterwards. */
void
Check::offer()
{
   auto &list = chance(30) ? constants_ : chance(50) ? vertices_ : tables_;
   BufferRef *b = any(list);
   TextureRef *t = chance(40) ? any(textures_) : nullptr;
   DXGI_DDI_HRESOURCE handles[2];
   UINT count = 0;
   if (!b->offered) {
      unbind(b);
      handles[count++] = DXGI_DDI_HRESOURCE(b->object.handle.pDrvPrivate);
   }
   if (t && !t->offered) {
      unbind(t);
      handles[count++] = DXGI_DDI_HRESOURCE(t->object.handle.pDrvPrivate);
   }
   if (count) {
      DXGI_DDI_ARG_OFFERRESOURCES args = {DXGI_DDI_HDEVICE(d3d_->h.pDrvPrivate), handles, count, D3DDDI_OFFER_PRIORITY_NORMAL};
      const HRESULT hr = device_->dxgi.pfnOfferResources(&args);
      if (FAILED(hr)) {
         error("offer failed: 0x%08x", (unsigned)hr);
         return;
      }
      if (!b->offered) offered_buffers_.push_back(b);
      b->offered = true;
      if (t && !t->offered) offered_textures_.push_back(t);
      if (t) t->offered = true;
      seen.offers++;
   }
}

void
Check::reclaim()
{
   std::vector<DXGI_DDI_HRESOURCE> handles;
   for (BufferRef *b : offered_buffers_) handles.push_back(DXGI_DDI_HRESOURCE(b->object.handle.pDrvPrivate));
   for (TextureRef *t : offered_textures_) handles.push_back(DXGI_DDI_HRESOURCE(t->object.handle.pDrvPrivate));
   if (handles.empty())
      return;
   std::vector<BOOL> discarded(handles.size());
   DXGI_DDI_ARG_RECLAIMRESOURCES args = {DXGI_DDI_HDEVICE(d3d_->h.pDrvPrivate), handles.data(), discarded.data(), UINT(handles.size())};
   const HRESULT hr = device_->dxgi.pfnReclaimResources(&args);
   if (FAILED(hr))
      error("reclaim failed: 0x%08x", (unsigned)hr);
   for (BOOL lost : discarded)
      if (lost)
         error("reclaimed contents were reported lost");
   for (BufferRef *b : offered_buffers_) b->offered = false;
   for (TextureRef *t : offered_textures_) t->offered = false;
   offered_buffers_.clear();
   offered_textures_.clear();
}

/* Replaces an object which the GPU may still be using. */
void
Check::recreate()
{
   auto &ddi = d3d_->ddi;
   const D3D10DDI_HDEVICE h = d3d_->h;
   switch (pick(6)) {
   case 0: case 1: {
      auto &list = chance(60) ? constants_ : indices_;
      auto &b = list[pick(list.size())];
      if (b->offered)
         break;
      unbind(b.get());
      const UINT bytes = b->bytes, bind = b->bind, usage = b->usage;
      const bool append = b->append;
      ddi.pfnDestroyResource(h, b->object.handle);
      b = new_buffer(bytes, bind, usage, usage == D3D10_DDI_USAGE_DEFAULT || chance(50));
      b->append = append;
      if (append && b->used)
         b->used = bytes;
      break;
   }
   case 2: {
      auto &t = textures_[pick(textures_.size())];
      if (t->offered)
         break;
      unbind(t.get());
      const TextureDesc d = t->desc;
      ddi.pfnDestroyShaderResourceView(h, t->view.handle);
      ddi.pfnDestroyResource(h, t->object.handle);
      t = new_texture(d.format, d.bind, d.usage, d.mips, d.layers);
      break;
   }
   case 3: {
      const unsigned stage = chance(60) ? STAGE_PS : STAGE_VS;
      auto &s = shaders_[stage][pick(shaders_[stage].size())];
      if (now_.stage[stage].shader == s.get())
         set_shader(stage, nullptr);
      ddi.pfnDestroyShader(h, s->object.handle);
      s = new_shader(Stage(stage));
      break;
   }
   case 4: {
      auto &v = views_[pick(views_.size())];
      BufferRef *buffer = v->buffer;
      if (buffer->offered)
         break;
      unbind(buffer);
      ddi.pfnDestroyShaderResourceView(h, v->object.handle);
      v = new_view(buffer);
      break;
   }
   default: {
      auto &s = samplers_[pick(samplers_.size())];
      for (unsigned stage = 0; stage < STAGES; stage++) {
         for (UINT i = 0; i < D3D_SAMPLER_SLOTS; i++) {
            if (now_.stage[stage].sampler[i] != s.get())
               continue;
            const D3D10DDI_HSAMPLER none = {};
            (stage == STAGE_VS ? ddi.pfnVsSetSamplers : stage == STAGE_GS ? ddi.pfnGsSetSamplers : ddi.pfnPsSetSamplers)(h, i, 1, &none);
            now_.stage[stage].sampler[i] = nullptr;
         }
      }
      ddi.pfnDestroySampler(h, s->object.handle);
      s = std::make_unique<SamplerRef>();
      s->max_lod = 16 * (1 + sampler_lods_++ % 200);
      s->object = d3d_->sampler(s->max_lod / 256.0f);
      break;
   }
   }
}

/* ------------------------------------------------------------------ */
/* Draws                                                                */

static nvk_probe_shader
variant(const ShaderRef &s, uint64_t key)
{
   const auto *shader = static_cast<const Shader *>(s.object.handle.pDrvPrivate);
   for (const ShaderVariant &v : shader->variants)
      if (v.key == key && !v.capture)
         return nvk_probe_shader_object(v.shader);
   return {};
}

static Bytes
range(const BufferRef *b, uint64_t offset, uint64_t limit)
{
   Bytes r;
   if (!b || offset >= b->bytes || !limit)
      return r;
   r.total = std::min<uint64_t>(limit, b->bytes - offset);
   r.offset = offset;
   r.bytes = offset < b->used ? std::min<uint64_t>(r.total, b->used - offset) : 0;
   r.data = b->data;
   return r;
}

void
Check::expect(ExpectDraw &e, bool indexed)
{
   uint64_t keys[STAGES] = {};
   if (now_.layout && now_.stage[STAGE_VS].shader) {
      for (const auto &element : now_.layout->elements) {
         const uint32_t type = element.Format == DXGI_FORMAT_R8G8B8A8_UINT ? 1 : element.Format == DXGI_FORMAT_R16G16_SINT ? 2 : 0;
         if (element.InputRegister < now_.stage[STAGE_VS].shader->desc.inputs)
            keys[STAGE_VS] |= uint64_t(type) << (2 * element.InputRegister);
      }
   }
   if (const ShaderRef *ps = now_.stage[STAGE_PS].shader) {
      for (unsigned i = 0; i < std::min(2u, ps->desc.inputs); i++) {
         const DXGI_FORMAT f = now_.color[i] ? now_.color[i]->desc.format : DXGI_FORMAT_UNKNOWN;
         keys[STAGE_PS] |= uint64_t(f == DXGI_FORMAT_R32_UINT ? 1 : f == DXGI_FORMAT_R32_SINT ? 2 : 0) << (2 * i);
      }
   }
   for (unsigned s = 0; s < STAGES; s++) {
      const StageState &now = now_.stage[s];
      ExpectStage &out = e.stage[s];
      if (!now.shader)
         continue;
      const ShaderDesc &d = now.shader->desc;
      out.present = true;
      out.name = now.shader->name + " variant " + std::to_string(keys[s]);
      out.shader = variant(*now.shader, keys[s]);
      if (!out.shader.shader)
         error("%s was not built", out.name.c_str());
      for (uint32_t mask = d.constant_buffers; mask; mask &= mask - 1) {
         const unsigned slot = __builtin_ctz(mask);
         out.constants.push_back({slot, range(now.cb[slot].buffer, now.cb[slot].offset, now.cb[slot].bytes)});
         if (out.constants.back().second.data)
            use(now.cb[slot].buffer, "a constant buffer");
      }
      const auto texture = [&](unsigned slot) {
         const TextureRef *t = now.srv[slot].texture;
         out.textures.push_back({slot, t != nullptr, d.array_textures, t ? t->desc : TextureDesc{}, t ? t->serial : 0,
                                 t ? address(t) : 0});
         use(t, "a texture");
      };
      for (uint32_t mask = d.textures; mask; mask &= mask - 1)
         texture(__builtin_ctz(mask));
      if (d.high_texture >= 0)
         texture(d.high_texture);
      uint32_t samplers = 0;
      for (const ExpectTexture &t : out.textures)
         samplers |= 1u << t.slot % d.samplers;
      for (; samplers; samplers &= samplers - 1) {
         const unsigned slot = __builtin_ctz(samplers);
         out.samplers.push_back({slot, now.sampler[slot] ? int(now.sampler[slot]->max_lod) : -1});
      }
      for (uint32_t mask = d.texel_buffers; mask; mask &= mask - 1) {
         const unsigned slot = __builtin_ctz(mask);
         ExpectTexels t = {slot, {}, 0};
         if (const BufferViewRef *v = now.srv[slot].buffer) {
            t.range = range(v->buffer, v->first * v->element, v->count * v->element);
            t.elements = v->count;
            use(v->buffer, "a texel buffer");
         }
         out.texels.push_back(std::move(t));
      }
   }
   uint32_t slots = 0;
   if (now_.layout)
      for (const auto &element : now_.layout->elements) slots |= 1u << element.InputSlot;
   for (; slots; slots &= slots - 1) {
      const unsigned slot = __builtin_ctz(slots);
      e.streams.push_back({slot, now_.vb[slot].stride, range(now_.vb[slot].buffer, now_.vb[slot].offset, UINT64_MAX)});
      if (e.streams.back().range.data)
         use(now_.vb[slot].buffer, "a vertex buffer");
   }
   if (indexed) {
      e.index = range(now_.ib, now_.ib_offset, UINT64_MAX);
      e.index32 = now_.ib32;
      use(now_.ib, "an index buffer");
   }
   const auto target = [this](const TextureRef *t) {
      ExpectTarget r;
      if (!t)
         return r;
      r.present = true;
      r.cleared = t->cleared;
      r.width = t->desc.width;
      r.height = t->desc.height;
      r.format = target_format(t->desc.format);
      r.address = address(t);
      r.integer = t->desc.format == DXGI_FORMAT_R32_UINT || t->desc.format == DXGI_FORMAT_R32_SINT;
      memcpy(r.clear, t->clear, sizeof(r.clear));
      use(t, "a target");
      return r;
   };
   for (unsigned i = 0; i < 2; i++)
      e.color[i] = target(now_.color[i]);
   e.zeta = target(now_.zeta);
}

void
Check::draw()
{
   auto &ddi = d3d_->ddi;
   const D3D10DDI_HDEVICE h = d3d_->h;
   ExpectDraw e;
   const bool indexed = chance(50), plain = chance(50);
   e.number = draws_++;
   e.call.indexed = indexed;
   e.call.first = e.number; /* a different one for every draw */
   e.call.count = 3 * (1 + pick(100));
   e.call.instances = plain ? 1 : 1 + pick(3);
   e.base = int(pick(64)) - 16;
   e.start_instance = plain ? 0 : pick(1000);
   if (flushing_)
      ddi.pfnFlush(h, 0);
   if (plain && indexed)
      ddi.pfnDrawIndexed(h, e.call.count, e.call.first, e.base);
   else if (plain)
      ddi.pfnDraw(h, e.call.count, e.call.first);
   else if (indexed)
      ddi.pfnDrawIndexedInstanced(h, e.call.count, e.call.instances, e.call.first, e.base, e.start_instance);
   else
      ddi.pfnDrawInstanced(h, e.call.count, e.call.instances, e.call.first, e.start_instance);
   healthy("a draw");
   /* Direct3D defines these as no operation. Such a state should not last. */
   const bool shaded = now_.stage[STAGE_VS].shader, targets = now_.color[0] || now_.color[1] || now_.zeta;
   if (!shaded || (indexed && !now_.ib) || !now_.viewports || !targets) {
      seen.dropped++;
      if (chance(70)) {
         if (!shaded)
            set_shader(STAGE_VS, any(shaders_[STAGE_VS]));
         else if (!now_.viewports)
            set_viewports();
         else if (!targets)
            set_targets();
         else
            set_indices();
      }
      return;
   }
   expect(e, indexed);
   if (occlusion_.active)
      occlusion_.samples += uint64_t(e.call.count) * e.call.instances;
   expected_.push_back(std::move(e));
   draws_expected_++;
}

/* One change to what the next draw should see. */
void
Check::step()
{
   auto &ddi = d3d_->ddi;
   const D3D10DDI_HDEVICE h = d3d_->h;
   const unsigned stage = chance(60) ? STAGE_PS : chance(85) ? STAGE_VS : STAGE_GS;
   const char *what = "a state change";
   switch (pick(40)) {
   case 0: case 1: case 2: case 3: set_constants(stage); break;
   case 4: case 5: case 6: set_resources(stage); break;
   case 7: set_samplers(stage); break;
   case 8: case 9:
      set_shader(stage, stage == STAGE_GS ? (chance(30) ? any(shaders_[STAGE_GS]) : nullptr) :
                 chance(97) ? any(shaders_[stage]) : nullptr);
      break;
   case 10: case 11: set_vertices(); break;
   case 12: set_indices(); break;
   case 13:
      now_.layout = any(layouts_);
      ddi.pfnIaSetInputLayout(h, now_.layout->object.handle);
      break;
   case 14: {
      static const D3D10_DDI_PRIMITIVE_TOPOLOGY topologies[] = {
         D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,
         D3D10_DDI_PRIMITIVE_TOPOLOGY_LINELIST, D3D10_DDI_PRIMITIVE_TOPOLOGY_POINTLIST};
      ddi.pfnIaSetTopology(h, topologies[pick(4)]);
      break;
   }
   case 15: {
      const FLOAT factor[4] = {pick(4) / 4.0f, 1, 1, 1};
      ddi.pfnSetBlendState(h, chance(90) ? blends_[pick(4)].handle : D3D10DDI_HBLENDSTATE{}, factor, chance(90) ? ~0u : 1u);
      break;
   }
   case 16: ddi.pfnSetDepthStencilState(h, chance(90) ? depths_[pick(4)].handle : D3D10DDI_HDEPTHSTENCILSTATE{}, pick(4)); break;
   case 17: ddi.pfnSetRasterizerState(h, chance(90) ? rasters_[pick(4)].handle : D3D10DDI_HRASTERIZERSTATE{}); break;
   case 18: set_viewports(); break;
   case 19: {
      const D3D10_DDI_RECT rects[2] = {{LONG(pick(20)), LONG(pick(20)), LONG(10 + pick(40)), LONG(10 + pick(40))}, {0, 0, 32, 32}};
      ddi.pfnSetScissorRects(h, 1 + pick(2), 14, rects);
      break;
   }
   case 20: set_targets(); break;
   case 21: case 22: case 23: case 24: case 25: {
      /* Mostly a buffer which is bound somewhere. */
      what = "a buffer update";
      BufferRef *b = nullptr;
      const unsigned slot = pick(4);
      if (chance(60)) b = now_.stage[stage].cb[slot].buffer;
      else if (chance(50)) b = now_.vb[slot].buffer;
      else b = now_.ib;
      if (!b) b = chance(60) ? any(constants_) : chance(50) ? any(vertices_) : any(tables_);
      if (b->offered) break;
      if (b->usage == D3D10_DDI_USAGE_DEFAULT) update(*b);
      else if (b->append) append(*b);
      else discard(*b);
      break;
   }
   case 26: what = "a buffer copy"; copy_buffer(); break;
   case 27: case 28: {
      what = "a texture update";
      TextureRef *t = any(textures_);
      if (!t->offered) update_texture(*t);
      break;
   }
   case 29: case 30: what = "a clear"; clear(); break;
   case 31: event(); break;
   case 32: if (chance(20)) { what = "reading back"; read_back(); } break;
   case 33: if (chance(30)) { what = "an offer"; offer(); } break;
   case 34: if (chance(50)) { what = "a reclaim"; reclaim(); } break;
   case 35: what = "a replacement"; if (chance(30)) recreate(); break;
   case 36:
      if (chance(20)) {
         DXGI_DDI_ARG_TRIMRESIDENCYSET args = {};
         args.hDevice = DXGI_DDI_HDEVICE(h.pDrvPrivate);
         args.TrimFlags.TrimToBudget = 1;
         args.NumBytesToTrim = chance(50) ? UINT64_MAX : 1 << 20;
         const HRESULT hr = TrimResidencySet(&args);
         if (FAILED(hr)) error("trim failed: 0x%08x", (unsigned)hr);
      }
      break;
   case 37: if (chance(30)) ddi.pfnFlush(h, 0); break;
   case 38:
      if (chance(20)) {
         VulkanConfig config;
         config.latency = pick(4);
         vulkan_configure(config);
         late_ = chance(80);
      }
      break;
   default: break;
   }
   healthy(what);
}

void
Check::run(host::Adapter &adapter, unsigned seed, unsigned ops)
{
   seed_ = seed;
   for (const bool flushing : {false, true}) {
      if (failed())
         return;
      flushing_ = flushing;
      log("== seed %u\n", seed);
      rng_.seed(seed);
      model_ = std::make_unique<StreamModel>();
      bindings_ = std::make_unique<StreamBindings>(*model_);
      model_->fault = flushing ? StreamFault{} : fault_;
      for (unsigned k = 0; k < StreamFault::KINDS; k++)
         model_->fault_points[k] = flushing ? 0 : fault_points[k];
      model_->on_draw = [this](const StreamDraw &d) { draw_seen(d); };
      model_->on_clear = [this](uint32_t v) { clear_seen(v); };
      model_->on_dispatch = [this](const uint32_t *qmd) { dispatch_seen(qmd); };
      model_->on_barrier = [this](uint32_t m, uint32_t v) { barrier_seen(m, v); };
      shown_.assign(0x1000, {});
      changes_[flushing].clear();
      writes_.clear();
      surface_written_.clear();
      surface_serial_.clear();
      hardware_clear_.clear();
      cached_constants_.clear();
      serial_ = extents_ = sampler_lods_ = draws_ = 0;
      executed_ = draws_expected_ = 0;
      streams_read_ = 0;
      late_ = false;
      {
         VulkanConfig config;
         vulkan_configure(config);
         Device11 device(adapter);
         D3D d3d(device);
         device_ = &device;
         d3d_ = &d3d;
         create();
         now_ = {};
         d3d.ddi.pfnIaSetTopology(d3d.h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
         set_shader(STAGE_VS, any(shaders_[STAGE_VS]));
         set_shader(STAGE_PS, any(shaders_[STAGE_PS]));
         now_.layout = any(layouts_);
         d3d.ddi.pfnIaSetInputLayout(d3d.h, now_.layout->object.handle);
         set_targets();
         set_viewports();
         set_vertices();
         set_indices();
         for (unsigned i = 0; i < ops && !failed(); i++) {
            for (unsigned n = pick(4); n; n--)
               step();
            draw();
         }
         /* Every other run destroys its objects while the last commands are
          * not even submitted. The GPU still needs all of them. */
         if (!failed() && seed % 2) {
            d3d.ddi.pfnFlush(d3d.h, 0);
            healthy("the last flush");
            complete_submissions(0);
         }
         destroy();
      }
      if (!expected_.empty() && !failed())
         error("%zu draws never reached the GPU", expected_.size());
      expected_.clear();
      used_.clear();
      forget();
      offered_buffers_.clear();
      offered_textures_.clear();
      pending_.clear();
      submitted_.clear();
      recorded_.clear();
      if (!failed() && runtime_counters.allocations != runtime_counters.destroyed)
         error("%" PRIu64 " runtime allocations leaked", runtime_counters.allocations - runtime_counters.destroyed);
      if (!flushing) {
         const StreamCounters &c = model_->counters;
         total.submissions += c.submissions;
         total.words += c.words;
         total.packets += c.packets;
         total.draws += c.draws;
         total.clears += c.clears;
         total.dispatches += c.dispatches;
         total.cbuf_binds += c.cbuf_binds;
         total.validated_bytes += c.validated_bytes;
         for (unsigned k = 0; k < StreamFault::KINDS; k++)
            fault_points[k] = model_->fault_points[k];
         lost += model_->fault_text;
      }
   }
   if (failed())
      return;
   if (changes_[0].size() != changes_[1].size())
      error("%zu draws, but %zu when flushing", changes_[0].size(), changes_[1].size());
   std::map<uint16_t, uint32_t> value[2];
   for (size_t i = 0; i < changes_[0].size() && !failed(); i++) {
      for (unsigned f = 0; f < 2; f++)
         for (const Change &c : changes_[f][i]) value[f][c.first] = c.second;
      for (unsigned f = 0; f < 2; f++) {
         for (const Change &c : changes_[f][i]) {
            const uint32_t plain = value[0][c.first], flushed = value[1][c.first];
            if (plain != flushed)
               error("%s at draw %zu is %x, but %x if commands are flushed before", stream_method_name(c.first), i, plain,
                     flushed);
         }
      }
   }
}

}

int
main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: %s <driver> <log> [seeds] [operations] [bind:N|constant:N|state:N]\n", argv[0]);
      return 2;
   }
   const unsigned seeds = argc > 3 ? atoi(argv[3]) : 10, operations = argc > 4 ? atoi(argv[4]) : 1000;
   StreamFault fault;
   if (argc > 5 && !fault.parse(argv[5])) {
      fprintf(stderr, "unknown fault %s\n", argv[5]);
      return 2;
   }
   setenv("MESA_SHADER_CACHE_DISABLE", "1", 0);
   VulkanConfig config;
   config.library = argv[1];
   vulkan_configure(config);
   host::Adapter adapter;
   Check check(argv[2], fault);
   for (unsigned seed = 1; seed <= seeds && !check.failed(); seed++)
      check.run(adapter, seed, operations);

   const auto &s = check.seen;
   const StreamCounters &t = check.total;
   printf("draws %" PRIu64 ", clears %" PRIu64 ", dispatches %" PRIu64 ", submissions %" PRIu64 ", words %" PRIu64
          ", constant-buffer binds %" PRIu64 ", validated %" PRIu64 " bytes\n", t.draws, t.clears, t.dispatches, t.submissions,
          t.words, t.cbuf_binds, t.validated_bytes);
   printf("checked with and without flushes: draws %" PRIu64 " (%" PRIu64 " no-ops), constant buffers %" PRIu64 " (%" PRIu64
          " in hardware slots), textures %" PRIu64 " (%" PRIu64 " contents), samplers %" PRIu64 ", texel buffers %" PRIu64
          ", vertex streams %" PRIu64 ", index buffers %" PRIu64 "\n", s.draws, s.dropped, s.constants, s.promoted, s.textures,
          s.surfaces, s.samplers, s.texels, s.streams, s.indices);
   printf("transfers %" PRIu64 ", of which texture uploads %" PRIu64 ", clears %" PRIu64 ", late submissions %" PRIu64
          ", events %" PRIu64 ", occlusion queries %" PRIu64 ", read back %" PRIu64 ", offers %" PRIu64 "\n", s.transfers,
          s.uploads, s.clears, s.late, s.events, s.queries, s.readbacks, s.offers);
   printf("fault points: bind %" PRIu64 ", constant %" PRIu64 ", state %" PRIu64 "\n", check.fault_points[StreamFault::BIND],
          check.fault_points[StreamFault::CONSTANT], check.fault_points[StreamFault::STATE]);
   if (!check.lost.empty())
      printf("lost: %s\n", check.lost.c_str());
   if (check.failed()) {
      printf("FAIL: %s\n", check.message().c_str());
      return 1;
   }
   if (nvk_stream_failures()) {
      printf("FAIL: %u shim failures\n", nvk_stream_failures());
      return 1;
   }
   printf("PASS\n");
   return 0;
}
