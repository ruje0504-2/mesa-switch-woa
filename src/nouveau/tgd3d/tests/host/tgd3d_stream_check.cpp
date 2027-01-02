/* SPDX-License-Identifier: MIT
 *
 * Does the GPU see what Direct3D asked for?
 *
 * Usage: tgd3d-stream-check <libvulkan_nouveau.so> <log> [seeds] [operations]
 *                           [with-removal[:N]] [with-shortage[:N]] [from-shortage:NUMBER]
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
 * With removal the GPU goes away in the middle of the same workload first, N
 * times for each seed. The driver has to say so and nothing else, whatever it is
 * asked for afterwards, and to give everything back; the runs which follow in
 * the same process have to leave the same logs as without.
 *
 * With shortage there is no memory for one allocation of the driver's instead,
 * those included which throw an exception and those of its shader compiler.
 * The call may fail or the device may be given up, but nothing may leave the
 * driver. That ends the program and the message has a number, behind which
 * from-shortage goes on.
 *
 * The last argument makes the model lose the Nth write of a kind, to see
 * whether the checks would notice.
 */
#include "host_d3d.h"
#include "host_stream.h"

#include <array>

using namespace host;
using namespace tgd3d;

namespace {

enum : unsigned { STAGES = 3 /* STAGE_VS, STAGE_GS, STAGE_PS */, TARGET_GROUPS = 3 };
const char *const stage_name[STAGES] = {"vs", "gs", "ps"};
/* Hardware pipeline slot of each. */
const unsigned stage_slot[STAGES] = {1, 4, 5};

/* ------------------------------------------------------------------ */
/* The reference: what the application has and has bound                */

struct BufferRef {
   Buffer object;
   UINT bytes = 0, bind = 0, usage = 0, misc = 0;
   Words data;
   UINT used = 0;       /* append-style: bytes written since the last discard */
   bool append = false, offered = false;
};
/* By subresource. Null where nothing is known; a level never changes once made. */
using Contents = std::vector<std::shared_ptr<const Level>>;
struct TextureRef {
   TextureDesc desc;
   Texture object;
   ShaderResourceView view, part; /* the second one leaves out what comes before a level and a layer */
   UINT part_mip = 0, part_layer = 0;
   RenderTargetView target;
   DepthStencilView zeta[4]; /* by D3D11_DDI_CREATE_DSV_READ_ONLY_* */
   Contents contents;
   unsigned group = 0;  /* targets of one group fit together */
   bool cleared = false, offered = false;
   uint32_t clear[4] = {};
   SurfaceHistory history; /* of a target */
   UINT width(UINT sub) const { return std::max(1u, desc.width >> sub % desc.mips); }
   UINT height(UINT sub) const { return std::max(1u, desc.height >> sub % desc.mips); }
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
   UINT zeta_flags = 0;
   UINT viewports = 0;
};

/* ------------------------------------------------------------------ */
/* What one draw should read                                            */

struct ExpectTexture { unsigned slot; bool present, array; TextureDesc desc; Contents contents; uint64_t address; };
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
   bool present = false, cleared = false;
   UINT width = 0, height = 0;
   uint32_t format = 0; /* as the hardware calls it */
   uint64_t address = 0;
   uint32_t clear[4] = {};
   SurfaceHistory history;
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
   UINT zeta_flags = 0;
   bool stencil = false;
};

/* What UAM made of a shader, for drivers which have it */
template<typename S> auto uam_shader(const S *s, int) -> decltype(s->gm20bBase) { return s->gm20bBase; }
template<typename S> VkShaderEXT uam_shader(const S *, long) { return VK_NULL_HANDLE; }

class Check : public StreamCheck {
public:
   Check(const char *log_path, StreamFault fault) : StreamCheck(log_path, fault) {}
   void run(host::Adapter &adapter, unsigned seed, unsigned ops) override;
   void finish() override;
   void report() const override;

private:
   void pass(host::Adapter &adapter, unsigned seed, unsigned ops);
   void work(unsigned seed, unsigned ops);
   void afterwards();
   bool told() const override { return device_ && device_->removed; }
   bool denied() const override { return device_ && device_->denied; }
   const Device *driver() const override { return device_ ? device_->state() : nullptr; }

   /* ---------------------------------------------------------------- */
   /* Observation                                                        */

   void draw_seen(const StreamDraw &d) override;
   void clear_seen(uint32_t value) override;
   void check_stage(const ExpectStage &e, unsigned s);
   void check_target(const ExpectTarget &e, unsigned i, UINT width, UINT height, uint32_t format, uint64_t address);

   /* ---------------------------------------------------------------- */
   /* Workload                                                           */

   Words contents(UINT bytes);
   std::unique_ptr<BufferRef> new_buffer(UINT bytes, UINT bind, UINT usage, bool initial, UINT misc = 0);
   std::unique_ptr<TextureRef> new_texture(DXGI_FORMAT format, UINT bind, UINT usage, UINT mips, UINT layers, int group = -1,
                                           UINT misc = 0);
   std::unique_ptr<BufferViewRef> new_view(BufferRef *buffer);
   std::unique_ptr<ShaderRef> new_shader(Stage stage);
   std::unique_ptr<LayoutRef> new_layout();
   void create();
   void destroy();
   void destroy(TextureRef &t);
   void forget();
   void step();
   void draw(bool again = false);
   void draws();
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
   void copy_buffer(BufferRef &dst, BufferRef &src);
   Level &change(TextureRef &t, UINT sub);
   Words write_texture(TextureRef &t, UINT sub, UINT x, UINT y, UINT width, UINT height, const uint32_t *data);
   void write_staging(TextureRef &t, UINT sub);
   void read_staging(TextureRef &t, UINT sub);
   void update_texture(TextureRef &t);
   void copy_texture(TextureRef &dst, TextureRef &src);
   void generate_mips(TextureRef &t);
   void blit(TextureRef &dst, TextureRef &src);
   TextureRef *image(bool written);
   void copies();
   void clear();
   void clear_parts();
   void event();
   void query();
   void read_back();
   void offer();
   void reclaim();
   void recreate();
   void use(const BufferRef *b, const char *what) { if (b) StreamCheck::use(resource_runtime(R(b->object.handle)), what); }
   void use(const TextureRef *t, const char *what) { if (t) StreamCheck::use(resource_runtime(R(t->object.handle)), what); }
   /* Of the storage which commands recorded now have to use. */
   static uint64_t address(const TextureRef *t) { return nvk_probe_image_address(R(t->object.handle)->storage.image); }
   void flush()
   {
      fill_piece(device_->state(), 0);
      device_->flush();
   }
   void healthy(const char *what)
   {
      if (device_->errors)
         error("%s reported 0x%08x", what, (unsigned)device_->error);
      else
         memory_over();
      device_->errors = 0;
   }
   /* Of a function which returns its errors. */
   HRESULT heard(HRESULT hr)
   {
      device_->removed |= trouble() && removal(hr);
      device_->denied |= memory_recent() && hr == E_OUTOFMEMORY;
      return hr;
   }
   /* The memory of an object belongs to the runtime again when it is destroyed. */
   template<typename Handle> void drop(void (APIENTRY *destroy)(D3D10DDI_HDEVICE, Handle), Object<Handle> &object)
   {
      if (object) destroy(d3d_->h, object.handle);
      object = {};
   }

   struct {
      uint64_t draws, constants, promoted, textures, surfaces, samplers, texels, streams, indices, clears, parts, events, queries,
         readbacks, offers, dropped, sampled_depths, copies, rows, blits, turned, counting, uam_counting, uam[3];
   } seen = {};
   std::map<uint64_t, std::array<uint32_t, 4>> hardware_clear_; /* target_key -> last value */

   /* Application side */
   Device11 *device_ = nullptr;
   D3D *d3d_ = nullptr;
   State now_;
   struct { bool indexed, plain; int32_t base; uint32_t start_instance; } call_ = {}; /* the last draw */
   uint32_t serial_ = 0, extents_ = 0, sampler_lods_ = 0;
   uint64_t draws_expected_ = 0;
   std::deque<ExpectDraw> expected_;
   std::vector<std::unique_ptr<BufferRef>> constants_, vertices_, indices_, tables_;
   std::vector<BufferRef *> offered_buffers_;
   std::vector<TextureRef *> offered_textures_;
   std::vector<std::unique_ptr<BufferViewRef>> views_;
   std::vector<std::unique_ptr<TextureRef>> textures_, colors_, zetas_, stagings_;
   std::unique_ptr<TextureRef> half_; /* one of which the views are still to come */
   bool whole_ = false;               /* is there everything that the operations use? */
   std::vector<std::unique_ptr<SamplerRef>> samplers_;
   std::vector<std::unique_ptr<ShaderRef>> shaders_[STAGES];
   std::vector<std::unique_ptr<LayoutRef>> layouts_;
   std::vector<BlendObject> blends_;
   std::vector<DepthObject> depths_;
   std::vector<RasterObject> rasters_;
   Buffer staging_;
   struct QueryRef {
      QueryObject object;
      D3D10DDI_QUERY type;
      bool active = false, ended = false;
      uint64_t draws = 0;    /* until it ended */
      uint64_t vertices = 0; /* drawn while it was active */
      uint64_t number = 0;   /* of its end among those of all queries */
   };
   std::unique_ptr<QueryRef> new_query(D3D10DDI_QUERY type);
   bool ready(const QueryRef &q, bool flush, void *data, UINT bytes);
   bool look_at(const QueryRef &q, bool flush);
   std::unique_ptr<QueryRef> event_;
   std::vector<std::unique_ptr<QueryRef>> queries_;
   uint64_t queries_ended_ = 0;
   std::map<uint64_t, uint64_t> times_; /* read from timestamps, by the number of their end */
};

/* ------------------------------------------------------------------ */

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
Check::clear_seen(uint32_t v)
{
   const bool all = clears_all(v);
   if (all) log("clear %x\n", v);
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, Z_ENABLE) || NVVAL_GET(v, NVB197, CLEAR_SURFACE, STENCIL_ENABLE))
      write_surface(model_->address3d(NVB197_SET_ZT_A), "a clear of depth");
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, R_ENABLE))
      write_surface(model_->address3d(NVB197_SET_COLOR_TARGET_A(NVVAL_GET(v, NVB197, CLEAR_SURFACE, MRT_SELECT))), "a clear");
   if (!all) {
      seen.parts++;
      return;
   }
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, Z_ENABLE) || NVVAL_GET(v, NVB197, CLEAR_SURFACE, STENCIL_ENABLE)) {
      auto &value = hardware_clear_[target_key(reg(NVB197_SET_ZT_SIZE_A), reg(NVB197_SET_ZT_SIZE_B), DEPTH_BUFFER)];
      if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, Z_ENABLE))
         value[0] = reg(NVB197_SET_Z_CLEAR_VALUE);
      if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, STENCIL_ENABLE))
         value[1] = reg(NVB197_SET_STENCIL_CLEAR_VALUE);
   }
   if (NVVAL_GET(v, NVB197, CLEAR_SURFACE, R_ENABLE)) {
      const unsigned rt = NVVAL_GET(v, NVB197, CLEAR_SURFACE, MRT_SELECT);
      auto &value = hardware_clear_[target_key(reg(NVB197_SET_COLOR_TARGET_WIDTH(rt)), reg(NVB197_SET_COLOR_TARGET_HEIGHT(rt)),
                                               NVVAL_GET(reg(NVB197_SET_COLOR_TARGET_FORMAT(rt)), NVB197, SET_COLOR_TARGET_FORMAT, V))];
      for (unsigned i = 0; i < 4; i++)
         value[i] = reg(NVB197_SET_COLOR_CLEAR_VALUE(i));
   }
   seen.clears++;
   state_seen(nullptr, v);
}

void
Check::check_stage(const ExpectStage &e, unsigned s)
{
   const Device *dev = device_->state();
   const char *stage = stage_name[s];
   char what[64];
   if (reg(NVB197_SET_PIPELINE_PROGRAM(stage_slot[s])) != e.shader.program)
      error("%s is not bound", e.name.c_str());
   if (reg(NVB197_SET_PIPELINE_REGISTER_COUNT(stage_slot[s])) != e.shader.registers)
      error("%s does not have %u registers", e.name.c_str(), e.shader.registers);
   bindings_->check_data(e.shader);

   for (const auto &c : e.constants) {
      const StreamUbo u = bindings_->ubo(e.shader, dev->setLayouts[SET_CB], SET_CB,
                                         s * dev->caps->cbSlots + c.first);
      const Bytes &want = c.second;
      seen.constants++;
      seen.promoted += u.promoted;
      if (!u.read) {
         error("%s %u: the shader was compiled without its use", stage, c.first);
         continue;
      }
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
      const auto [index, read] = slot_word(dev, e.shader, s, Slot::Image, t.slot);
      seen.textures++;
      snprintf(what, sizeof(what), "%s texture %u", stage, t.slot);
      if (!read)
         error("%s: the shader was compiled without its use", what);
      if (!t.present || !index) {
         if (t.present || index)
            error("%s: header %u, should be %s", what, index, t.present ? "a texture" : "empty");
         continue;
      }
      const uint32_t *h = texture_header(index, what);
      if (!h)
         return;
      const UINT width = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, WIDTH_MINUS_ONE) + 1;
      const UINT height = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, HEIGHT_MINUS_ONE) + 1;
      const UINT layers = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, DEPTH_MINUS_ONE) + 1;
      const UINT type = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, TEXTURE_TYPE);
      const UINT last = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, RES_VIEW_MAX_MIP_LEVEL);
      const UINT components = NVVAL_MW_GET(h, NVB197, TEXHEAD_BL, COMPONENTS);
      if (components != (t.desc.format == DXGI_FORMAT_R8G8B8A8_UNORM ? NVB197_TEXHEAD_BL_COMPONENTS_SIZES_A8B8G8R8 :
                         t.desc.format == DXGI_FORMAT_D24_UNORM_S8_UINT ? NVB197_TEXHEAD_BL_COMPONENTS_SIZES_S8Z24 :
                         t.desc.format == DXGI_FORMAT_D32_FLOAT ? NVB197_TEXHEAD_BL_COMPONENTS_SIZES_ZF32 :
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
      read_surface(address, what);
      for (UINT sub = 0; sub < t.contents.size(); sub++) {
         if (!t.contents[sub])
            continue;
         seen.surfaces++;
         if (!same(address, sub % t.desc.mips, sub / t.desc.mips, *t.contents[sub], what))
            break;
      }
   }

   for (const auto &want : e.samplers) {
      const auto [index, read] = slot_word(dev, e.shader, s, Slot::Sampler, want.first);
      if (!read)
         error("%s sampler %u: the shader was compiled without its use", stage, want.first);
      const uint32_t *h = sampler_header(index);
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
      const auto [index, read] = slot_word(dev, e.shader, s, Slot::Buffer, t.slot);
      seen.texels++;
      snprintf(what, sizeof(what), "%s texel buffer", stage);
      if (!read)
         error("%s %u: the shader was compiled without its use", what, t.slot);
      if (!t.range.data || !index) {
         if (t.range.data || index)
            error("%s %u: header %u, should be %s", what, t.slot, index, t.range.data ? "a buffer" : "empty");
         continue;
      }
      const uint32_t *h = texture_header(index, what);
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
   slots_done(dev, e.shader, e.name.c_str());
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
   if (e.cleared && memcmp(clear->second.data(), e.clear, sizeof(e.clear)))
      error("%s %u was last cleared to %x %x %x %x, not %x %x %x %x", what, i, clear->second[0], clear->second[1],
            clear->second[2], clear->second[3], e.clear[0], e.clear[1], e.clear[2], e.clear[3]);
   same_history(address, e.history, what, i);
   drawn_to(address, expected_.front().number);
}

void
Check::draw_seen(const StreamDraw &d)
{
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
   /* A shader which numbers vertices or instances subtracts the first one from
    * what the hardware has. The others need not get that. */
   const nvk_probe_shader &vs = e.stage[STAGE_VS].shader;
   const uint32_t base_vertex = nvk_probe_root_base_vertex(), base_instance = nvk_probe_root_base_instance();
   bool vertex = false, instance = false;
   root_reads(vs, [&](uint32_t offset, uint32_t bytes) {
      vertex |= base_vertex >= offset && base_vertex < offset + bytes;
      instance |= base_instance >= offset && base_instance < offset + bytes;
   });
   if ((vertex && bindings_->base_vertex(vs.group) != (e.call.indexed ? uint32_t(e.base) : e.call.first)) ||
       (instance && bindings_->base_instance(vs.group) != e.start_instance))
      error("the vertex shader sees base vertex %d instance %u", (int)bindings_->base_vertex(vs.group),
            bindings_->base_instance(vs.group));
   if ((vertex && !nvk_probe_root_read_known(&vs, base_vertex, 4)) ||
       (instance && !nvk_probe_root_read_known(&vs, base_instance, 4)))
      error("%s asks for the start of a draw behind the driver's back", e.stage[STAGE_VS].name.c_str());
   if (model_->matters(NVB197_SET_VERTEX_ID_BASE, d.indexed) &&
       reg(NVB197_SET_VERTEX_ID_BASE) != (e.call.indexed ? uint32_t(e.base) : 0))
      error("the vertex shader numbers vertices from %d", (int)reg(NVB197_SET_VERTEX_ID_BASE));
   for (unsigned s = 0; s < STAGES; s++) {
      if (e.stage[s].present)
         check_stage(e.stage[s], s);
      else if (s != STAGE_PS && NVVAL_GET(reg(NVB197_SET_PIPELINE_SHADER(stage_slot[s])), NVB197, SET_PIPELINE_SHADER, ENABLE))
         error("%s should be off", stage_name[s]);
   }
   uint32_t streams = 0;
   for (const auto &v : e.streams) {
      streams |= uint32_t(v.range.data != nullptr) << v.slot;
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
   for (unsigned i = 0; i < 2; i++) {
      check_target(e.color[i], i, reg(NVB197_SET_COLOR_TARGET_WIDTH(i)), reg(NVB197_SET_COLOR_TARGET_HEIGHT(i)),
                   NVVAL_GET(reg(NVB197_SET_COLOR_TARGET_FORMAT(i)), NVB197, SET_COLOR_TARGET_FORMAT, V),
                   model_->address3d(NVB197_SET_COLOR_TARGET_A(i)));
      if (e.color[i].present)
         write_surface(model_->address3d(NVB197_SET_COLOR_TARGET_A(i)), "a render target");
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
   if (e.zeta.present) {
      const bool depth = reg(NVB197_SET_DEPTH_TEST) && reg(NVB197_SET_DEPTH_WRITE);
      const auto changes = [this](uint32_t op) {
         const uint32_t v = reg(op);
         return v != NVB197_SET_STENCIL_OP_FAIL_V_OGL_KEEP && v != NVB197_SET_STENCIL_OP_FAIL_V_D3D_KEEP;
      };
      const bool stencil = e.stencil && reg(NVB197_SET_STENCIL_TEST) &&
         ((reg(NVB197_SET_STENCIL_MASK) && (changes(NVB197_SET_STENCIL_OP_FAIL) || changes(NVB197_SET_STENCIL_OP_ZFAIL) ||
                                            changes(NVB197_SET_STENCIL_OP_ZPASS))) ||
          (reg(NVB197_SET_BACK_STENCIL_MASK) && (changes(NVB197_SET_BACK_STENCIL_OP_FAIL) || changes(NVB197_SET_BACK_STENCIL_OP_ZFAIL) ||
                                                 changes(NVB197_SET_BACK_STENCIL_OP_ZPASS))));
      if ((depth && (e.zeta_flags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH)) ||
          (stencil && (e.zeta_flags & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL)))
         error("the draw writes to depth or stencil through a view which is read-only");
      const uint64_t address = model_->address3d(NVB197_SET_ZT_A);
      seen.sampled_depths += std::count(sampled_.begin(), sampled_.end(), address) != 0;
      if (depth || stencil)
         write_surface(address, "the depth buffer");
   }
   if (!bindings_->error.empty())
      error("%s", bindings_->error.c_str());
   state_seen(&d, streams);
   expected_.pop_front();
   executed_++;
   seen.draws++;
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
Check::new_texture(DXGI_FORMAT format, UINT bind, UINT usage, UINT mips, UINT layers, int group, UINT misc)
{
   half_ = std::make_unique<TextureRef>();
   TextureRef *const t = half_.get();
   const uint32_t n = extents_++;
   t->desc = {40 + n % 64, 40 + n / 64, mips, layers, format, bind, usage, misc};
   t->contents.resize(mips * layers);
   if (group >= 0) {
      /* The hardware is given a multiple of the tile width for targets, and
       * the runtime takes only targets of the same size together. */
      t->group = group;
      t->desc.width = 128;
      t->desc.height = 200 + group;
   }
   if (bind & D3D10_DDI_BIND_DEPTH_STENCIL) {
      /* Shaders can read the depth of such a resource as well. */
      const bool stencil = format == DXGI_FORMAT_D24_UNORM_S8_UINT;
      TextureDesc typeless = t->desc, depth = t->desc;
      typeless.format = stencil ? DXGI_FORMAT_R24G8_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
      depth.format = stencil ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : DXGI_FORMAT_R32_FLOAT;
      t->object = d3d_->texture(typeless);
      t->view = d3d_->srv(t->object, depth);
      for (UINT flags = 0; flags < (stencil ? 4u : 2u); flags++)
         t->zeta[flags] = d3d_->dsv(t->object, t->desc, flags);
      return std::move(half_);
   }
   t->object = d3d_->texture(t->desc);
   if (group < 0 && usage == D3D10_DDI_USAGE_DEFAULT) {
      for (UINT sub = 0; sub < mips * layers; sub++) write_texture(*t, sub, 0, 0, t->width(sub), t->height(sub), nullptr);
   }
   if (bind & D3D10_DDI_BIND_SHADER_RESOURCE)
      t->view = d3d_->srv(t->object, t->desc);
   if (misc & D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP) {
      t->part_mip = mips > 2;
      t->part_layer = layers / 2;
      t->part = d3d_->srv(t->object, t->desc, t->part_mip, t->part_layer);
   }
   if (bind & D3D10_DDI_BIND_RENDER_TARGET)
      t->target = d3d_->rtv(t->object, t->desc);
   return std::move(half_);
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
   for (UINT i = 0; stage != STAGE_GS && i < d.inputs; i++)
      if (chance(40)) d.types |= (1 + pick(3)) << 2 * i;
   if (stage == STAGE_VS) {
      d.vertex_id = chance(30);
      d.instance_id = chance(20);
   }
   if (stage != STAGE_GS && chance(50)) { /* what UAM can compile */
      d.textures = stage == STAGE_PS ? (d.textures | d.textures >> 16) & 0xffff : 0;
      d.high_texture = -1;
      d.array_textures = d.instance_id = false;
      d.texel_buffers = d.types = 0;
      d.inputs = stage == STAGE_PS ? 1 : d.inputs;
   }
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
   vertices_[3]->append = vertices_[4]->append = indices_[2]->append = true;
   for (UINT i = 0; i < 4; i++)
      tables_.push_back(new_buffer(4096 << pick(3), D3D10_DDI_BIND_SHADER_RESOURCE,
                                   i < 2 ? D3D10_DDI_USAGE_DYNAMIC : D3D10_DDI_USAGE_DEFAULT, i >= 2));
   for (auto &t : tables_)
      for (unsigned i = 0; i < 2; i++)
         views_.push_back(new_view(t.get()));
   views_.push_back(new_view(vertices_.back().get()));
   for (UINT i = 0; i < 12; i++) {
      const bool dynamic = i < 3, generated = i >= 10;
      textures_.push_back(new_texture(DXGI_FORMAT_R8G8B8A8_UNORM,
                                      D3D10_DDI_BIND_SHADER_RESOURCE | (generated ? D3D10_DDI_BIND_RENDER_TARGET : 0),
                                      dynamic ? D3D10_DDI_USAGE_DYNAMIC : D3D10_DDI_USAGE_DEFAULT,
                                      dynamic ? 1 : (generated ? 2 : 1) + pick(4), dynamic || chance(70) ? 1 : 2 + pick(3), -1,
                                      generated ? D3D10_DDI_RESOURCE_AUTO_GEN_MIP_MAP : 0));
   }
   for (UINT i = 0; i < 2; i++) {
      stagings_.push_back(new_texture(DXGI_FORMAT_R8G8B8A8_UNORM, 0, D3D10_DDI_USAGE_STAGING, 1 + i, 1));
      for (UINT sub = 0; sub <= i; sub++) write_staging(*stagings_[i], sub);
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
      zetas_.push_back(new_texture(groups[g].zeta, D3D10_DDI_BIND_DEPTH_STENCIL | D3D10_DDI_BIND_SHADER_RESOURCE,
                                   D3D10_DDI_USAGE_DEFAULT, 1, 1, g));
   }
   for (const auto *list : {&colors_, &zetas_})
      for (const auto &t : *list) surface_size(address(t.get()), t->desc.width, t->desc.height);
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
   event_ = new_query(D3D10DDI_QUERY_EVENT);
   if (with_queries_) {
      for (D3D10DDI_QUERY type : {D3D10DDI_QUERY_OCCLUSION, D3D10DDI_QUERY_OCCLUSION, D3D10DDI_QUERY_OCCLUSION,
                                  D3D10DDI_QUERY_OCCLUSIONPREDICATE, D3D10DDI_QUERY_TIMESTAMP})
         queries_.push_back(new_query(type));
      if (needs_nvk_)
         for (D3D10DDI_QUERY type : {D3D10DDI_QUERY_PIPELINESTATS, D3D11DDI_QUERY_PIPELINESTATS, D3D11DDI_QUERY_PIPELINESTATS})
            queries_.push_back(new_query(type));
   }
   healthy("creation");
   whole_ = true;
}

void
Check::destroy(TextureRef &t)
{
   auto &ddi = d3d_->ddi;
   drop(ddi.pfnDestroyShaderResourceView, t.view);
   drop(ddi.pfnDestroyShaderResourceView, t.part);
   drop(ddi.pfnDestroyRenderTargetView, t.target);
   for (auto &v : t.zeta) drop(ddi.pfnDestroyDepthStencilView, v);
   drop(ddi.pfnDestroyResource, t.object);
}

/* The runtime usually destroys every object before the device, but a driver
 * cannot rely on it. */
void
Check::destroy()
{
   auto &ddi = d3d_->ddi;
   if (half_) destroy(*half_);
   if (event_) drop(ddi.pfnDestroyQuery, event_->object);
   for (auto &q : queries_) drop(ddi.pfnDestroyQuery, q->object);
   for (auto &v : views_) drop(ddi.pfnDestroyShaderResourceView, v->object);
   for (auto *list : {&textures_, &colors_, &zetas_, &stagings_})
      for (auto &t : *list) destroy(*t);
   for (auto *list : {&constants_, &vertices_, &indices_, &tables_})
      for (auto &b : *list) drop(ddi.pfnDestroyResource, b->object);
   drop(ddi.pfnDestroyResource, staging_);
   for (auto &s : samplers_) drop(ddi.pfnDestroySampler, s->object);
   for (auto &list : shaders_)
      for (auto &s : list) drop(ddi.pfnDestroyShader, s->object);
   for (auto &l : layouts_) drop(ddi.pfnDestroyElementLayout, l->object);
   for (auto &o : blends_) drop(ddi.pfnDestroyBlendState, o);
   for (auto &o : depths_) drop(ddi.pfnDestroyDepthStencilState, o);
   for (auto &o : rasters_) drop(ddi.pfnDestroyRasterizerState, o);
   healthy("destruction");
}

void
Check::forget()
{
   now_ = {};
   views_.clear();
   half_ = {};
   for (auto *list : {&textures_, &colors_, &zetas_, &stagings_}) list->clear();
   for (auto *list : {&constants_, &vertices_, &indices_, &tables_}) list->clear();
   for (auto &list : shaders_) list.clear();
   samplers_.clear();
   layouts_.clear();
   blends_.clear();
   depths_.clear();
   rasters_.clear();
   event_ = {};
   queries_.clear();
   times_.clear();
   queries_ended_ = 0;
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
         const bool read_only = now_.zeta_flags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH;
         if (chance(read_only ? 30 : 5)) {
            slot.texture = read_only && chance(80) ? now_.zeta : any(zetas_);
            if (slot.texture == now_.zeta && !read_only)
               slot.texture = nullptr;
         } else {
            slot.texture = chance(75) ? any(textures_) : any(colors_);
            if (bound(slot.texture) || slot.texture->offered || (slot.texture->desc.format != DXGI_FORMAT_R8G8B8A8_UNORM &&
                                       slot.texture->desc.format != DXGI_FORMAT_R16G16B16A16_FLOAT))
               slot.texture = nullptr;
         }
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
   const bool stencil = zeta && zeta->desc.format == DXGI_FORMAT_D24_UNORM_S8_UINT;
   const UINT flags = zeta && chance(50) ? pick(stencil ? 4 : 2) : 0;
   const TextureRef *written = flags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH ? nullptr : zeta;
   /* The runtime unbinds what is about to become a target. */
   for (unsigned s = 0; s < STAGES; s++) {
      for (UINT slot = 0; slot < D3D_SRV_SLOTS; slot++) {
         SrvSlot &v = now_.stage[s].srv[slot];
         if (!v.texture || (v.texture != next[0] && v.texture != next[1] && v.texture != written))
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
   now_.zeta_flags = flags;
   d3d_->ddi.pfnSetRenderTargets(d3d_->h, views, count, 8 - count, zeta ? zeta->zeta[flags].handle : D3D10DDI_HDEPTHSTENCILVIEW{},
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

/* Contents a discard leaves behind are undefined, so all of them are written,
 * or nothing looks at the rest. */
void
Check::discard(BufferRef &b)
{
   const bool constant = b.bind & D3D10_DDI_BIND_CONSTANT_BUFFER, table = b.bind & D3D10_DDI_BIND_SHADER_RESOURCE;
   auto &ddi = d3d_->ddi;
   if (b.usage == D3D10_DDI_USAGE_DEFAULT) {
      const UINT bytes = std::min(b.bytes, 64 * (1 + pick(8)));
      auto words = std::make_shared<std::vector<uint32_t>>(b.bytes / 4);
      serial_++;
      for (uint32_t i = 0; i < bytes / 4; i++)
         (*words)[i] = pattern(serial_, i);
      const D3D10_DDI_BOX box = {0, 0, 0, LONG(bytes), 1, 1};
      ddi.pfnResourceUpdateSubresourceUP(d3d_->h, b.object.handle, 0, &box, words->data(), bytes, 0, D3D11_1DDI_COPY_DISCARD);
      b.data = words;
      b.used = bytes;
      return;
   }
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
   auto words = std::make_shared<std::vector<uint32_t>>(*b.data);
   serial_++;
   for (uint32_t i = b.used / 4; i < (b.used + bytes) / 4; i++)
      (*words)[i] = pattern(serial_, i);
   if (b.usage == D3D10_DDI_USAGE_DEFAULT) {
      const D3D10_DDI_BOX box = {LONG(b.used), 0, 0, LONG(b.used + bytes), 1, 1};
      d3d_->ddi.pfnResourceUpdateSubresourceUP(d3d_->h, b.object.handle, 0, &box, words->data() + b.used / 4, bytes, 0,
                                               D3D11_1DDI_COPY_NO_OVERWRITE);
      b.data = words;
      b.used += bytes;
      return;
   }
   D3D10DDI_MAPPED_SUBRESOURCE m = {};
   d3d_->ddi.pfnDynamicIABufferMapNoOverwrite(d3d_->h, b.object.handle, 0, D3D10_DDI_MAP_WRITE_NOOVERWRITE, 0, &m);
   if (device_->errors || !m.pData) {
      error("append failed: 0x%08x", (unsigned)device_->error);
      return;
   }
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
   const UINT unit = constant ? 16 : 4;
   if (chance(constant ? 70 : 40)) {
      b.data = contents(b.bytes);
      b.used = b.bytes;
      call(d3d_->h, b.object.handle, 0, nullptr, b.data->data(), b.bytes, 0, 0);
   } else {
      const UINT begin = unit * pick(b.bytes / unit);
      const UINT most = chance(50) ? b.bytes - begin : std::min(b.bytes - begin, 256u), bytes = unit * (1 + pick(most / unit));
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
Check::copy_buffer(BufferRef &dst, BufferRef &src)
{
   if (dst.usage != D3D10_DDI_USAGE_DEFAULT || dst.offered || src.offered)
      return;
   const UINT limit = std::min(src.used, dst.bytes);
   if (!limit)
      return;
   const UINT bytes = 4 * (1 + pick(limit / 4)), from = 4 * pick((src.used - bytes) / 4 + 1), to = 4 * pick((dst.bytes - bytes) / 4 + 1);
   const D3D10_DDI_BOX box = {LONG(from), 0, 0, LONG(from + bytes), 1, 1};
   d3d_->ddi.pfnResourceCopyRegion(d3d_->h, dst.object.handle, 0, to, 0, 0, src.object.handle, 0, &box, 0);
   auto words = std::make_shared<std::vector<uint32_t>>(*dst.data);
   memmove(words->data() + to / 4, src.data->data() + from / 4, bytes);
   dst.data = words;
   if (&src == &dst && from == to)
      return; /* nothing to do */
   use(&src, "a copy source");
   use(&dst, "a copy destination");
}

/* The texels of a subresource, to be changed. */
Level &
Check::change(TextureRef &t, UINT sub)
{
   auto level = t.contents[sub] ? std::make_shared<Level>(*t.contents[sub]) : std::make_shared<Level>();
   if (!t.contents[sub]) {
      level->width = t.width(sub);
      level->height = t.height(sub);
      level->texels.assign(level->width * level->height, UNKNOWN);
   }
   t.contents[sub] = level;
   return *level;
}

/* Gives a part of a texture new contents, or the ones of another update. */
Words
Check::write_texture(TextureRef &t, UINT sub, UINT x, UINT y, UINT width, UINT height, const uint32_t *data)
{
   const Words made = data ? nullptr : contents(width * height * 4);
   const uint32_t *source = data ? data : made->data();
   const D3D10_DDI_BOX box = {LONG(x), LONG(y), 0, LONG(x + width), LONG(y + height), 1};
   const bool whole = width == t.width(sub) && height == t.height(sub);
   d3d_->ddi.pfnResourceUpdateSubresourceUP(d3d_->h, t.object.handle, sub, whole && chance(50) ? nullptr : &box, source,
                                            width * 4, 0, 0);
   Level &level = change(t, sub);
   for (UINT row = 0; row < height; row++)
      memcpy(&level.texels[(y + row) * level.width + x], source + row * width, width * 4);
   use(&t, "an updated texture");
   return made;
}

void
Check::update_texture(TextureRef &t)
{
   if (t.desc.usage == D3D10_DDI_USAGE_DYNAMIC) {
      const UINT width = t.desc.width, height = t.desc.height;
      D3D10DDI_MAPPED_SUBRESOURCE m = {};
      d3d_->ddi.pfnDynamicResourceMapDiscard(d3d_->h, t.object.handle, 0, D3D10_DDI_MAP_WRITE_DISCARD, 0, &m);
      if (device_->errors || !m.pData) {
         error("texture discard failed: 0x%08x", (unsigned)device_->error);
         return;
      }
      Level &level = change(t, 0);
      level.texels = *contents(width * height * 4);
      for (UINT y = 0; y < height; y++)
         memcpy(static_cast<uint8_t *>(m.pData) + y * m.RowPitch, &level.texels[y * width], width * 4);
      d3d_->ddi.pfnDynamicResourceUnmap(d3d_->h, t.object.handle, 0);
      use(&t, "an updated texture");
      return;
   }
   const UINT sub = chance(60) ? 0 : pick(t.contents.size()), width = t.width(sub), height = t.height(sub);
   if (chance(30)) {
      write_texture(t, sub, 0, 0, width, height, nullptr);
      return;
   }
   const UINT x = pick(width), y = pick(height), limit = chance(70) ? 12 : 128;
   write_texture(t, sub, x, y, 1 + pick(std::min(limit, width - x)), 1 + pick(std::min(limit, height - y)), nullptr);
}

/* The CPU has to wait until the GPU has done all copies which use it. */
void
Check::write_staging(TextureRef &t, UINT sub)
{
   D3D10DDI_MAPPED_SUBRESOURCE m = {};
   d3d_->ddi.pfnStagingResourceMap(d3d_->h, t.object.handle, sub, D3D10_DDI_MAP_WRITE, 0, &m);
   if (device_->errors || !m.pData) {
      error("mapping a staging texture failed: 0x%08x", (unsigned)device_->error);
      return;
   }
   const UINT y = pick(t.height(sub)), rows = t.contents[sub] ? 1 + pick(t.height(sub) - y) : t.height(sub), width = t.width(sub);
   const UINT first = t.contents[sub] ? y : 0;
   Level &level = change(t, sub);
   const Words made = contents(width * rows * 4);
   for (UINT row = 0; row < rows; row++) {
      memcpy(&level.texels[(first + row) * width], made->data() + row * width, width * 4);
      memcpy(static_cast<uint8_t *>(m.pData) + (first + row) * m.RowPitch, made->data() + row * width, width * 4);
   }
   d3d_->ddi.pfnStagingResourceUnmap(d3d_->h, t.object.handle, sub);
}

void
Check::read_staging(TextureRef &t, UINT sub)
{
   D3D10DDI_MAPPED_SUBRESOURCE m = {};
   d3d_->ddi.pfnStagingResourceMap(d3d_->h, t.object.handle, sub, D3D10_DDI_MAP_READ, 0, &m);
   if (device_->errors || !m.pData) {
      error("reading a staging texture failed: 0x%08x", (unsigned)device_->error);
      return;
   }
   const Level &want = *t.contents[sub];
   for (UINT i = 0; i < want.width * want.height; i++) {
      const uint32_t wanted = want.texels[i], x = i % want.width, y = i / want.width;
      const uint32_t have = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(m.pData) + y * m.RowPitch)[x];
      if (wanted == UNKNOWN || wanted == have)
         continue;
      error("a staging texture has %x at %u, %u, should have %x", have, x, y, wanted);
      break;
   }
   d3d_->ddi.pfnStagingResourceUnmap(d3d_->h, t.object.handle, sub);
   seen.readbacks++;
}

/* Between textures and staging textures, also inside of one. */
void
Check::copy_texture(TextureRef &dst, TextureRef &src)
{
   const UINT to = pick(dst.contents.size()), from = &dst == &src && chance(50) ? to : pick(src.contents.size());
   const UINT limit = chance(70) ? 16 : 128;
   const UINT width = 1 + pick(std::min({limit, src.width(from), dst.width(to)}));
   const UINT height = 1 + pick(std::min({limit, src.height(from), dst.height(to)}));
   const UINT sx = pick(src.width(from) - width + 1), sy = pick(src.height(from) - height + 1);
   const UINT dx = pick(dst.width(to) - width + 1), dy = pick(dst.height(to) - height + 1);
   const D3D10_DDI_BOX box = {LONG(sx), LONG(sy), 0, LONG(sx + width), LONG(sy + height), 1};
   d3d_->ddi.pfnResourceCopyRegion(d3d_->h, dst.object.handle, to, dx, dy, 0, src.object.handle, from, &box, 0);
   const auto source = src.contents[from];
   Level &level = change(dst, to);
   for (UINT row = 0; row < height; row++) {
      uint32_t *out = &level.texels[(dy + row) * level.width + dx];
      if (source) memcpy(out, &source->texels[(sy + row) * source->width + sx], width * 4);
      else std::fill_n(out, width, UNKNOWN);
   }
   seen.copies++;
   /* The GPU has nothing to do with these. */
   if ((&dst == &src && from == to && sx == dx && sy == dy) ||
       (dst.desc.usage == D3D10_DDI_USAGE_STAGING && src.desc.usage == D3D10_DDI_USAGE_STAGING))
      return;
   use(&src, "a copied texture");
   use(&dst, "a texture to which something is copied");
}

/* The model of the GPU takes one of four texels. */
void
Check::generate_mips(TextureRef &t)
{
   const bool part = chance(40);
   d3d_->ddi.pfnGenMips(d3d_->h, (part ? t.part : t.view).handle);
   for (UINT sub = 0; sub < t.contents.size(); sub++) {
      if (sub % t.desc.mips <= (part ? t.part_mip : 0) || (part && sub / t.desc.mips < t.part_layer))
         continue;
      const auto source = t.contents[sub - 1];
      Level &level = change(t, sub);
      for (UINT y = 0; y < level.height; y++)
         for (UINT x = 0; x < level.width; x++)
            level.texels[y * level.width + x] = source->texels[y * source->height / level.height * source->width +
                                                              x * source->width / level.width];
   }
   use(&t, "a texture whose levels are generated");
}

/* DXGI's copies can change the size and turn the picture, also within one image. */
void
Check::blit(TextureRef &dst, TextureRef &src)
{
   const UINT to = pick(dst.contents.size()), from = pick(src.contents.size());
   const unsigned turns = (dst.desc.bind & D3D10_DDI_BIND_RENDER_TARGET) && chance(50) ? 1 + pick(3) : 0;
   const bool whole = chance(30), cover = chance(30), same_size = chance(40);
   UINT sx = 0, sy = 0, sw = src.width(from), sh = src.height(from);
   if (!whole) {
      sw = 1 + pick(sw);
      sh = 1 + pick(sh);
      sx = pick(src.width(from) - sw + 1);
      sy = pick(src.height(from) - sh + 1);
   }
   UINT dx = 0, dy = 0, dw = dst.width(to), dh = dst.height(to);
   if (!cover) {
      dw = same_size ? std::min(dw, turns & 1 ? sh : sw) : 1 + pick(dw);
      dh = same_size ? std::min(dh, turns & 1 ? sw : sh) : 1 + pick(dh);
      dx = pick(dst.width(to) - dw + 1);
      dy = pick(dst.height(to) - dh + 1);
   }
   const DXGI_DDI_MODE_ROTATION angles[4] = {DXGI_DDI_MODE_ROTATION_IDENTITY, DXGI_DDI_MODE_ROTATION_ROTATE90,
                                             DXGI_DDI_MODE_ROTATION_ROTATE180, DXGI_DDI_MODE_ROTATION_ROTATE270};
   HRESULT hr;
   if (whole && chance(50)) {
      DXGI_DDI_ARG_BLT args = {};
      args.hDevice = DXGI_DDI_HDEVICE(d3d_->h.pDrvPrivate);
      args.hDstResource = DXGI_DDI_HRESOURCE(dst.object.handle.pDrvPrivate);
      args.DstSubresource = to;
      args.DstLeft = dx, args.DstTop = dy, args.DstRight = dx + dw, args.DstBottom = dy + dh;
      args.hSrcResource = DXGI_DDI_HRESOURCE(src.object.handle.pDrvPrivate);
      args.SrcSubresource = from;
      args.Rotate = turns || chance(50) ? angles[turns] : DXGI_DDI_MODE_ROTATION_UNSPECIFIED;
      hr = heard(device_->dxgi.pfnBlt(&args));
   } else {
      DXGI_DDI_ARG_BLT1 args = {};
      args.hDevice = DXGI_DDI_HDEVICE(d3d_->h.pDrvPrivate);
      args.hDstResource = DXGI_DDI_HRESOURCE(dst.object.handle.pDrvPrivate);
      args.DstSubresource = to;
      args.DstLeft = dx, args.DstTop = dy, args.DstRight = dx + dw, args.DstBottom = dy + dh;
      args.hSrcResource = DXGI_DDI_HRESOURCE(src.object.handle.pDrvPrivate);
      args.SrcSubresource = from;
      args.SrcLeft = sx, args.SrcTop = sy, args.SrcRight = sx + sw, args.SrcBottom = sy + sh;
      args.Rotate = angles[turns];
      hr = heard(device_->dxgi.pfnBlt1(&args));
   }
   if (FAILED(hr)) {
      error("a blit from %ux%u to %ux%u with %u turns failed: 0x%08x", sw, sh, dw, dh, turns, (unsigned)hr);
      return;
   }
   const auto source = src.contents[from]; /* as it was, if it is the same */
   Level &level = change(dst, to);
   for (UINT y = 0; y < dh; y++) {
      for (UINT x = 0; x < dw; x++) {
         const auto [u, v] = blit_source(turns, x, y, dw, dh, sw, sh);
         level.texels[(dy + y) * level.width + dx + x] = source ? source->texels[(sy + v) * source->width + sx + u] : UNKNOWN;
      }
   }
   seen.blits++;
   seen.turned += turns != 0;
   use(&src, "the source of a blit");
   use(&dst, "the target of a blit");
}

/* One which can be copied, if a random choice finds it. */
TextureRef *
Check::image(bool written)
{
   if (chance(15))
      return any(stagings_);
   TextureRef *t = nullptr;
   if (chance(20)) t = chance(50) && now_.color[0] ? now_.color[0] : any(colors_);
   else if (chance(50)) t = now_.stage[STAGE_PS].srv[pick(8)].texture;
   if (!t) t = any(textures_);
   return t->offered || t->desc.format != DXGI_FORMAT_R8G8B8A8_UNORM || (written && t->desc.usage == D3D10_DDI_USAGE_DYNAMIC) ?
             nullptr : t;
}

/* Many copies in a row, as when a window is put together from tiles or a text
 * from its glyphs. They mostly have nothing in common except for the resources. */
void
Check::copies()
{
   TextureRef *const a = image(true), *const b = image(false);
   const auto buffer = [this]() -> BufferRef * {
      BufferRef *b = chance(50) ? now_.vb[pick(4)].buffer : nullptr;
      if (!b) b = chance(40) ? any(vertices_) : chance(50) ? any(tables_) : any(indices_);
      return b->offered ? nullptr : b;
   };
   BufferRef *const c = buffer(), *const d = buffer();
   for (unsigned n = 2 + pick(chance(80) ? 8 : 40); n && !failed(); n--) {
      switch (pick(10)) {
      case 0: case 1: case 2:
         if (a && a->desc.usage == D3D10_DDI_USAGE_DEFAULT) update_texture(*a);
         break;
      case 3: if (a && b) copy_texture(*a, *b); break;
      case 4: if (a) copy_texture(*a, *(chance(50) ? a : any(stagings_))); break;
      case 5: case 6: case 7:
         if (c && c->usage == D3D10_DDI_USAGE_DEFAULT) c->append && chance(60) ? append(*c) : update(*c);
         break;
      case 8: if (c && d) copy_buffer(*c, *d); break;
      default: if (c) copy_buffer(*c, *c); break;
      }
   }
   seen.rows++;
}

/* What a clear writes to a target of this format. */
static std::array<uint32_t, 4>
clear_words(DXGI_FORMAT format, const FLOAT color[4])
{
   std::array<uint32_t, 4> words;
   memcpy(words.data(), color, sizeof(words));
   for (unsigned i = 0; i < 4; i++)
      if (format == DXGI_FORMAT_R32_UINT || format == DXGI_FORMAT_R32_SINT) words[i] = uint32_t(int32_t(color[i]));
   return words;
}

/* Some rectangles of a target, which may be bound or not, and may have parts
 * outside of it. */
void
Check::clear_parts()
{
   serial_++;
   const bool color = chance(70);
   TextureRef *t = color ? chance(70) && now_.color[1] ? now_.color[pick(2)] : any(colors_) : now_.zeta ? now_.zeta : any(zetas_);
   if (!t || t->offered || t->desc.format == DXGI_FORMAT_D24_UNORM_S8_UINT) /* A clear of a view has no stencil. */
      return;
   const LONG width = t->desc.width, height = t->desc.height;
   std::vector<RECT> rects(chance(95) ? 1 + pick(4) : 30 + pick(40));
   std::vector<SurfaceHistory::Part> parts;
   bool all = false;
   for (RECT &r : rects) {
      r.left = LONG(pick(width + 8)) - 6;
      r.top = LONG(pick(height + 8)) - 6;
      r.right = r.left + pick(width);
      r.bottom = r.top + pick(height);
      if (with_queries_ && chance(3)) r = {0, 0, width + LONG(pick(2)), height};
      const SurfaceHistory::Part part = {UINT(std::max<LONG>(r.left, 0)), UINT(std::max<LONG>(r.top, 0)),
                                  UINT(std::clamp<LONG>(r.right, 0, width)), UINT(std::clamp<LONG>(r.bottom, 0, height))};
      if (part.left >= part.right || part.top >= part.bottom)
         continue;
      if (!part.left && !part.top && part.right == UINT(width) && part.bottom == UINT(height)) {
         /* Drivers put these off for different times. */
         if (with_queries_) all = true;
         else if (width > 1) {
            r.right = width - 1;
            parts.push_back({0, 0, UINT(width - 1), UINT(height)});
         }
         continue;
      }
      parts.push_back(part);
   }
   FLOAT value[4] = {(serial_ & 0xfffff) / 1048576.0f, 0.125f, 1.0f, chance(50) ? 1.0f : 0.0f};
   if (t->desc.format == DXGI_FORMAT_R32_UINT || t->desc.format == DXGI_FORMAT_R32_SINT)
      value[0] = float(serial_ % 1000);
   d3d_->ddi.pfnClearView(d3d_->h, color ? D3D10DDI_HT_RENDERTARGETVIEW : D3D10DDI_HT_DEPTHSTENCILVIEW,
                          color ? t->target.handle.pDrvPrivate : t->zeta[0].handle.pDrvPrivate, value, rects.data(), UINT(rects.size()));
   const auto words = clear_words(t->desc.format, value);
   const unsigned count = color ? 4 : 1;
   if (all) {
      t->history.clear(0, words.data(), count, nullptr);
      std::copy_n(words.data(), count, t->clear);
      t->cleared = true;
   } else {
      for (const SurfaceHistory::Part &part : parts) t->history.clear(0, words.data(), count, &part);
   }
   if (!all && parts.empty())
      return;
   t->contents[0] = nullptr;
   use(t, "a target cleared in parts");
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
      const auto words = clear_words(t.desc.format, color);
      std::copy(words.begin(), words.end(), t.clear);
      t.history.clear(0, t.clear, 4, nullptr);
      t.cleared = true;
      t.contents[0] = nullptr;
      use(&t, "a cleared target");
   } else {
      TextureRef &t = now_.zeta ? *now_.zeta : *any(zetas_);
      const FLOAT depth = serial_ / 1048576.0f;
      /* Through the view which is bound, which may not allow all of it, or
       * the one which does. */
      const UINT flags = &t == now_.zeta && chance(50) ? now_.zeta_flags : 0;
      const bool stencil = t.desc.format == DXGI_FORMAT_D24_UNORM_S8_UINT;
      d3d_->ddi.pfnClearDepthStencilView(d3d_->h, t.zeta[flags].handle, D3D10_DDI_CLEAR_DEPTH | (stencil ? D3D10_DDI_CLEAR_STENCIL : 0),
                                         depth, UINT8(serial_));
      const bool clears_depth = !(flags & D3D11_DDI_CREATE_DSV_READ_ONLY_DEPTH);
      const bool clears_stencil = stencil && !(flags & D3D11_DDI_CREATE_DSV_READ_ONLY_STENCIL);
      if (!clears_depth && !clears_stencil)
         return;
      if (clears_depth)
         memcpy(&t.clear[0], &depth, 4);
      if (clears_stencil)
         t.clear[1] = serial_ & 0xff;
      if (clears_depth) t.history.clear(0, &t.clear[0], 1, nullptr);
      if (clears_stencil) t.history.clear(1, &t.clear[1], 1, nullptr);
      t.cleared = true;
      use(&t, "a cleared target");
   }
}

static const char *
query_name(D3D10DDI_QUERY type)
{
   switch (type) {
   case D3D10DDI_QUERY_EVENT: return "an event";
   case D3D10DDI_QUERY_OCCLUSION: return "an occlusion query";
   case D3D10DDI_QUERY_OCCLUSIONPREDICATE: return "a predicate";
   case D3D10DDI_QUERY_TIMESTAMP: return "a timestamp";
   default: return "a statistics query";
   }
}

std::unique_ptr<Check::QueryRef>
Check::new_query(D3D10DDI_QUERY type)
{
   auto q = std::make_unique<QueryRef>();
   q->type = type;
   q->object = d3d_->query(type);
   return q;
}

/* Asks for a result, which only a query that has ended can have, and not
 * before the GPU has done all that came before its end. */
bool
Check::ready(const QueryRef &q, bool flush, void *data, UINT bytes)
{
   d3d_->ddi.pfnQueryGetData(d3d_->h, q.object.handle, data, bytes, flush ? 0 : D3D10_DDI_GET_DATA_DO_NOT_FLUSH);
   const bool done = !device_->errors;
   if (!done && device_->error != DXGI_DDI_ERR_WASSTILLDRAWING)
      error("%s reported 0x%08x", query_name(q.type), (unsigned)device_->error);
   device_->errors = 0;
   if (done && !q.ended)
      error("%s which has not ended has a result", query_name(q.type));
   if (done && executed_ < q.draws)
      error("%s was ready after %" PRIu64 " of %" PRIu64 " draws", query_name(q.type), executed_.load(), q.draws);
   return done && !failed();
}

/* Compares the result, if there is one. The model of the GPU counts a sample
 * for each vertex. It may be asked for as often as the application likes. */
bool
Check::look_at(const QueryRef &q, bool flush)
{
   union {
      UINT64 samples, time;
      BOOL any;
      D3D11_DDI_QUERY_DATA_PIPELINE_STATISTICS statistics;
   } data;
   memset(&data, 0xcd, sizeof(data));
   const UINT bytes = q.type == D3D11DDI_QUERY_PIPELINESTATS ? sizeof(data.statistics) :
                      q.type == D3D10DDI_QUERY_PIPELINESTATS ? sizeof(D3D10_DDI_QUERY_DATA_PIPELINE_STATISTICS) :
                      q.type == D3D10DDI_QUERY_OCCLUSIONPREDICATE ? sizeof(data.any) : sizeof(data.samples);
   if (!ready(q, flush, &data, bytes))
      return false;
   seen.queries++;
   if (q.type == D3D10DDI_QUERY_TIMESTAMP) {
      const auto next = times_.insert_or_assign(q.number, data.time).first;
      if ((next != times_.begin() && std::prev(next)->second >= data.time) ||
          (std::next(next) != times_.end() && std::next(next)->second <= data.time))
         error("a timestamp says %" PRIu64 ", which was another time", data.time);
   } else if (q.type == D3D10DDI_QUERY_OCCLUSIONPREDICATE) {
      if (data.any != BOOL(q.vertices != 0))
         error("a predicate is %d after %" PRIu64 " samples", data.any, q.vertices);
   } else if (data.samples != q.vertices) { /* also the vertices of statistics */
      error("%s counted %" PRIu64 " of %" PRIu64, query_name(q.type), data.samples, q.vertices);
   }
   return !failed();
}

/* How far the GPU is must not change what the rest of the run does. */
void
Check::event()
{
   const bool flush = chance(50);
   if (!event_->ended) {
      d3d_->ddi.pfnQueryEnd(d3d_->h, event_->object.handle);
      event_->ended = true;
      event_->draws = draws_expected_;
   } else {
      BOOL done = FALSE;
      if (!ready(*event_, flush, &done, sizeof(done)))
         return;
      if (!done)
         error("an event is ready, but not signalled");
      event_->ended = false;
      seen.events++;
   }
}

/* Queries overlap, begin again before they have ended or before anybody has
 * looked at their result, end without having begun, or go away. */
void
Check::query()
{
   if (queries_.empty())
      return;
   auto &ddi = d3d_->ddi;
   auto &q = queries_[pick(queries_.size())];
   const unsigned action = pick(100);
   const bool timestamp = q->type == D3D10DDI_QUERY_TIMESTAMP;
   if (action < 45) {
      look_at(*q, chance(30));
   } else if (action < (q->active || timestamp ? 88 : 48)) {
      ddi.pfnQueryEnd(d3d_->h, q->object.handle);
      if (!q->active)
         q->vertices = 0;
      q->active = false;
      q->ended = true;
      q->draws = draws_expected_;
      q->number = ++queries_ended_;
   } else if (action < 95) {
      if (timestamp)
         return;
      ddi.pfnQueryBegin(d3d_->h, q->object.handle);
      q->active = true;
      q->ended = false;
      q->vertices = 0;
   } else {
      whole_ = false;
      drop(ddi.pfnDestroyQuery, q->object);
      q = new_query(q->type);
      whole_ = true;
   }
   healthy("a query");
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
      const HRESULT hr = heard(device_->dxgi.pfnOfferResources(&args));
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
   const HRESULT hr = heard(device_->dxgi.pfnReclaimResources(&args));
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
   whole_ = false;
   switch (pick(6)) {
   case 0: case 1: {
      auto &list = chance(60) ? constants_ : indices_;
      auto &b = list[pick(list.size())];
      if (b->offered)
         break;
      unbind(b.get());
      const UINT bytes = b->bytes, bind = b->bind, usage = b->usage;
      const bool append = b->append;
      drop(ddi.pfnDestroyResource, b->object);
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
      destroy(*t);
      t = new_texture(d.format, d.bind, d.usage, d.mips, d.layers, -1, d.misc);
      break;
   }
   case 3: {
      const unsigned stage = chance(60) ? STAGE_PS : STAGE_VS;
      auto &s = shaders_[stage][pick(shaders_[stage].size())];
      if (now_.stage[stage].shader == s.get())
         set_shader(stage, nullptr);
      drop(ddi.pfnDestroyShader, s->object);
      s = new_shader(Stage(stage));
      break;
   }
   case 4: {
      auto &v = views_[pick(views_.size())];
      BufferRef *buffer = v->buffer;
      if (buffer->offered)
         break;
      unbind(buffer);
      drop(ddi.pfnDestroyShaderResourceView, v->object);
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
      drop(ddi.pfnDestroySampler, s->object);
      s = std::make_unique<SamplerRef>();
      s->max_lod = 16 * (1 + sampler_lods_++ % 200);
      s->object = d3d_->sampler(s->max_lod / 256.0f);
      break;
   }
   }
   whole_ = true;
}

/* ------------------------------------------------------------------ */
/* Draws                                                                */

/* The class which a shader declares for an output counts as long as it has no
 * target, for drivers which know it. */
template<typename S, typename = void> struct declares_outputs : std::false_type {};
template<typename S> struct declares_outputs<S, std::void_t<decltype(S::outputClasses)>> : std::true_type {};

/* One vertex shader of UAM is enough for all types which its declarations leave
 * open. */
static bool
takes(const ShaderDesc &d, uint64_t key)
{
   for (unsigned i = 0; i < d.inputs; i++) {
      const uint32_t declared = d.types >> 2 * i & 3;
      if (declared != 3 && declared != (key >> 2 * i & 3))
         return false;
   }
   return true;
}

static nvk_probe_shader
variant(const ShaderRef &s, uint64_t key)
{
   const auto *shader = static_cast<const Shader *>(s.object.handle.pDrvPrivate);
   for (const ShaderVariant &v : shader->variants)
      if (v.key == key && !v.capture && v.shader)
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
   recorded_by(device_->state());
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
         const uint32_t declared = declares_outputs<Shader>::value ? ps->desc.types >> 2 * i & 3 : 0;
         keys[STAGE_PS] |= uint64_t(f == DXGI_FORMAT_R32_UINT ? 1 : f == DXGI_FORMAT_R32_SINT ? 2 :
                                    f == DXGI_FORMAT_UNKNOWN && declared < 3 ? declared : 0) << (2 * i);
      }
   }
   unsigned uams = 0;
   for (unsigned s = 0; s < STAGES; s++) {
      const StageState &now = now_.stage[s];
      ExpectStage &out = e.stage[s];
      if (!now.shader)
         continue;
      const ShaderDesc &d = now.shader->desc;
      out.present = true;
      out.name = now.shader->name + " variant " + std::to_string(keys[s]);
      const VkShaderEXT handle = uam_shader(static_cast<const Shader *>(now.shader->object.handle.pDrvPrivate), 0);
      out.shader = handle && s == STAGE_VS && takes(d, keys[s]) ? nvk_probe_shader_object(handle) :
                                                                  variant(*now.shader, keys[s]);
      if (!out.shader.shader)
         error("%s was not built", out.name.c_str());
      const bool uam = handle && nvk_probe_shader_object(handle).shader == out.shader.shader;
      uams += uam;
      seen.uam[s == STAGE_PS] += uam;
      if (d.vertex_id || d.instance_id) {
         seen.counting++;
         seen.uam_counting += uam;
      }
      for (uint32_t mask = d.constant_buffers; mask; mask &= mask - 1) {
         const unsigned slot = __builtin_ctz(mask);
         out.constants.push_back({slot, range(now.cb[slot].buffer, now.cb[slot].offset, now.cb[slot].bytes)});
         if (out.constants.back().second.data)
            use(now.cb[slot].buffer, "a constant buffer");
      }
      const auto texture = [&](unsigned slot) {
         const TextureRef *t = now.srv[slot].texture;
         out.textures.push_back({slot, t != nullptr, d.array_textures, t ? t->desc : TextureDesc{}, t ? t->contents : Contents{},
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
   seen.uam[2] += uams == 2;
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
   const auto target = [this, &e](TextureRef *t) {
      ExpectTarget r;
      if (!t)
         return r;
      r.present = true;
      r.cleared = t->cleared;
      r.width = t->desc.width;
      r.height = t->desc.height;
      r.format = target_format(t->desc.format);
      r.address = address(t);
      memcpy(r.clear, t->clear, sizeof(r.clear));
      r.history = t->history;
      t->history.draw(e.number);
      use(t, "a target");
      return r;
   };
   for (unsigned i = 0; i < 2; i++)
      e.color[i] = target(now_.color[i]);
   e.zeta = target(now_.zeta);
   e.zeta_flags = now_.zeta_flags;
   e.stencil = now_.zeta && now_.zeta->desc.format == DXGI_FORMAT_D24_UNORM_S8_UINT;
}

void
Check::draw(bool again)
{
   auto &ddi = d3d_->ddi;
   const D3D10DDI_HDEVICE h = d3d_->h;
   ExpectDraw e;
   /* Another piece of the same buffers mostly has the same base. */
   if (!again || chance(10)) {
      call_.indexed = chance(50);
      call_.plain = chance(50);
      call_.base = int(pick(64)) - 16;
      call_.start_instance = call_.plain ? 0 : pick(1000);
   }
   const bool indexed = call_.indexed, plain = call_.plain;
   e.number = draws_++;
   e.call.indexed = indexed;
   /* Nearly always a different one for every draw. The hardware has short
    * forms for a start of 16 bits and a count of 12 bits. */
   e.call.first = chance(95) ? e.number : chance(50) ? 65530 + pick(12) : 65536 * (1 + pick(4)) + e.number;
   e.call.count = chance(95) ? 3 * (1 + pick(100)) : chance(30) ? 0 : chance(70) ? 4090 + pick(12) : 3 * (1366 + pick(30000));
   e.call.instances = plain || (again && chance(80)) ? 1 : chance(97) ? 1 + pick(6) : 0;
   e.base = call_.base;
   e.start_instance = call_.start_instance;
   if (flushing_)
      flush();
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
   if (!e.call.count || !e.call.instances) {
      seen.dropped++;
      return;
   }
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
   for (TextureRef *t : now_.color)
      if (t) t->contents[0] = nullptr;
   for (auto &q : queries_)
      if (q->active)
         q->vertices += uint64_t(e.call.count) * e.call.instances;
   expected_.push_back(std::move(e));
   draws_expected_++;
}

/* Many applications draw the pieces of a buffer one after the other, without
 * any change in between. A driver can put these together. */
void
Check::draws()
{
   for (unsigned n = 1 + pick(chance(1) ? 1500 : 30); n && !failed(); n--)
      draw(true);
}

/* One change to what the next draw should see. */
void
Check::step()
{
   auto &ddi = d3d_->ddi;
   const D3D10DDI_HDEVICE h = d3d_->h;
   const unsigned stage = chance(60) ? STAGE_PS : chance(85) ? STAGE_VS : STAGE_GS;
   const char *what = "a state change";
   switch (pick(44)) {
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
      if (chance(10)) {
         for (const SrvSlot &v : now_.stage[stage].srv)
            if (v.buffer && (!b || chance(50))) b = v.buffer->buffer;
      } else if (chance(60)) b = now_.stage[stage].cb[slot].buffer;
      else if (chance(50)) b = now_.vb[slot].buffer;
      else b = now_.ib;
      if (!b) b = chance(60) ? any(constants_) : chance(50) ? any(vertices_) : any(tables_);
      if (b->offered) break;
      if (b->append && chance(b->usage == D3D10_DDI_USAGE_DEFAULT ? 70 : 100)) append(*b);
      else if (b->usage == D3D10_DDI_USAGE_DEFAULT) update(*b);
      else discard(*b);
      break;
   }
   case 26: what = "a buffer copy"; copy_buffer(*any(chance(50) ? vertices_ : tables_), *any(chance(50) ? vertices_ : tables_)); break;
   case 27: case 28: {
      what = "a texture update";
      TextureRef *t = any(textures_);
      if (!t->offered) update_texture(*t);
      break;
   }
   case 29: case 30: what = "a clear"; chance(70) ? clear() : clear_parts(); break;
   case 31: event(); break;
   case 32: if (chance(20)) { what = "reading back"; read_back(); } break;
   case 40: what = "a row of copies"; copies(); break;
   case 41: {
      what = "a texture copy";
      TextureRef *dst = image(true), *src = image(false);
      if (dst && src) copy_texture(*dst, *src);
      break;
   }
   case 42:
      what = "a staging texture";
      if (TextureRef *t = any(stagings_); chance(70)) write_staging(*t, pick(t->contents.size()));
      else read_staging(*t, pick(t->contents.size()));
      break;
   case 39: {
      what = "a blit";
      TextureRef *dst = image(true), *src = image(false);
      if (dst && src && dst->desc.usage != D3D10_DDI_USAGE_STAGING && src->desc.usage != D3D10_DDI_USAGE_STAGING) blit(*dst, *src);
      break;
   }
   case 43: {
      what = "making levels";
      TextureRef *t = textures_[10 + pick(2)].get();
      if (!t->offered && chance(50)) generate_mips(*t);
      break;
   }
   case 33: if (chance(30)) { what = "an offer"; offer(); } break;
   case 34: if (chance(50)) { what = "a reclaim"; reclaim(); } break;
   case 35: what = "a replacement"; if (chance(30)) recreate(); break;
   case 36:
      if (chance(20)) {
         DXGI_DDI_ARG_TRIMRESIDENCYSET args = {};
         args.hDevice = DXGI_DDI_HDEVICE(h.pDrvPrivate);
         args.TrimFlags.TrimToBudget = 1;
         args.NumBytesToTrim = chance(50) ? UINT64_MAX : 1 << 20;
         const HRESULT hr = heard(TrimResidencySet(&args));
         if (FAILED(hr)) error("trim failed: 0x%08x", (unsigned)hr);
      }
      break;
   case 37: if (chance(30)) flush(); break;
   case 38:
      if (chance(20)) {
         set_latency(pick(4));
         late_ = chance(80);
      }
      break;
   default: break;
   }
   healthy(what);
}

void
Check::work(unsigned seed, unsigned ops)
{
   auto &ddi = d3d_->ddi;
   create();
   ddi.pfnIaSetTopology(d3d_->h, D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   set_shader(STAGE_VS, any(shaders_[STAGE_VS]));
   set_shader(STAGE_PS, any(shaders_[STAGE_PS]));
   now_.layout = any(layouts_);
   ddi.pfnIaSetInputLayout(d3d_->h, now_.layout->object.handle);
   set_targets();
   set_viewports();
   set_vertices();
   set_indices();
   for (unsigned i = 0; i < ops && !failed(); i++) {
      for (unsigned n = pick(4); n; n--)
         step();
      if (chance(20))
         query();
      draw();
      if (chance(6))
         draws();
   }
   /* Every other run destroys its objects while the last commands are not even
    * submitted. The GPU still needs all of them. */
   if (!failed() && seed % 2) {
      flush();
      healthy("the last flush");
      complete_submissions(0);
      for (auto &q : queries_)
         if (q->ended && !look_at(*q, false))
            error("%s has no result, but the GPU is idle", query_name(q->type));
      for (auto *list : {&colors_, &zetas_})
         for (unsigned t = 0; t < list->size(); t++)
            same_history(address((*list)[t].get()), (*list)[t]->history, list == &colors_ ? "color" : "depth", t);
   }
}

/* The GPU has gone, and the application knows that or not. Its other threads
 * may still be about to call the driver. None of that does anything, but all of
 * it has to return, and a Flush has to tell. */
void
Check::afterwards()
{
   for (unsigned n = pick(40); n && whole_ && !failed(); n--) {
      device_->errors = 0;
      try {
         step();
         draw();
      } catch (const Gone &) {
      }
   }
   for (unsigned n = 0; n < 2 && !failed(); n++) {
      device_->errors = 0;
      device_->flush();
      if (!device_->errors || !removal(device_->error))
         wrong("a flush does not say that it has gone: %u errors, the last one 0x%08x", device_->errors, (unsigned)device_->error);
   }
   device_->errors = 0;
}

/* One device with all its objects, whatever becomes of it. */
void
Check::pass(host::Adapter &adapter, unsigned seed, unsigned ops)
{
   hardware_clear_.clear();
   serial_ = extents_ = sampler_lods_ = 0;
   needs_nvk_ = with_queries_ && seed % 4 >= 2; /* queries for statistics */
   draws_expected_ = 0;
   now_ = {};
   call_ = {};
   whole_ = false;
   try {
      Device11 device(adapter, threads_allowed_);
      D3D d3d(device);
      device_ = &device;
      d3d_ = &d3d;
      made(device.state());
      try {
         work(seed, ops);
      } catch (const Gone &) {
         device.errors = 0;
      }
      if (kernel_gone() || told())
         afterwards();
      ended();
      destroy();
   } catch (const Gone &) { /* before there was a device, or as the last thing */
   }
   device_ = nullptr;
   d3d_ = nullptr;
   if (kernel_counters.refused - refused_ > 1)
      wrong("the driver still submits something: %" PRIu64 " times", kernel_counters.refused - refused_);
   if (adapter.state.undrainedDevices)
      wrong("the device could not be taken apart");
   if (!expected_.empty() && !failed() && !unfinished())
      error("%zu draws never reached the GPU", expected_.size());
   expected_.clear();
   forget();
   offered_buffers_.clear();
   offered_textures_.clear();
}

void
Check::run(host::Adapter &adapter, unsigned seed, unsigned ops)
{
   set_pieces<tgd3d::Device>(seed, 0);
   lose_passes(seed, [&] { pass(adapter, seed, ops); });
   for (const bool flushing : {false, true}) {
      if (failed())
         return;
      begin_pass(seed, flushing);
      pass(adapter, seed, ops);
      end_pass();
   }
   compare_passes();
}

void
Check::finish()
{
   if (seen.uam[0] >= 10000 && !seen.uam_counting)
      error("none of %" PRIu64 " draws with a vertex shader of UAM counts vertices", seen.uam[0]);
}

void
Check::report() const
{
   const auto &s = seen;
   printf("checked with and without flushes: draws %" PRIu64 " (%" PRIu64 " no-ops), constant buffers %" PRIu64 " (%" PRIu64
          " in hardware slots), textures %" PRIu64 " (%" PRIu64 " contents), samplers %" PRIu64 ", texel buffers %" PRIu64
          ", vertex streams %" PRIu64 ", index buffers %" PRIu64 "\n", s.draws, s.dropped, s.constants, s.promoted, s.textures,
          s.surfaces, s.samplers, s.texels, s.streams, s.indices);
   printf("shader resources and samplers found through handles %" PRIu64 ", through descriptor sets %" PRIu64 "\n",
          gpu_.handles, gpu_.descriptors);
   printf("transfers %" PRIu64 ", of which texture uploads %" PRIu64 ", clears %" PRIu64 ", late submissions %" PRIu64
          ", events %" PRIu64 ", query results %" PRIu64 ", read back %" PRIu64 ", offers %" PRIu64 "\n", gpu_.transfers,
          gpu_.uploads, s.clears, gpu_.late, s.events, s.queries, s.readbacks, s.offers);
   printf("clears of parts %" PRIu64 "\n", s.parts);
   printf("copies between textures %" PRIu64 ", rows of copies %" PRIu64 ", blits %" PRIu64 ", %" PRIu64 " of them turned\n",
          s.copies, s.rows, s.blits, s.turned);
   printf("draws which sample their depth buffer %" PRIu64 ", waits for idle %" PRIu64 "\n", s.sampled_depths, gpu_.waits);
   printf("draws with vertex shaders of UAM %" PRIu64 ", pixel shaders %" PRIu64 ", both %" PRIu64
          ", draws which count vertices or instances %" PRIu64 ", of these with UAM %" PRIu64 "\n", s.uam[0], s.uam[1],
          s.uam[2], s.counting, s.uam_counting);
}

}

int
main(int argc, char **argv)
{
   return StreamCheck::main(argc, argv, [](const char *log, StreamFault fault) {
      return std::unique_ptr<StreamCheck>(new Check(log, fault));
   });
}
