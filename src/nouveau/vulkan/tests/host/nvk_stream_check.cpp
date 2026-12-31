/* SPDX-License-Identifier: MIT
 *
 * Usage: nvk-stream-check <libvulkan_nouveau.so> <spirv-dir> <log> [seeds]
 *                         [draws] [bind:N|constant:N|state:N]
 *        nvk-stream-check <driver> <spirv-dir> <log> --transfer-queries
 *
 * Records randomized but reproducible Vulkan workloads with the production
 * driver, sends every submission through the KMD's admission code and then
 * through a front-end model, and at each draw
 *
 *  - checks shaders, uniform buffers, textures, push constants, vertex and
 *    index buffers and attachments against what the API calls asked for, and
 *  - appends the change in effective hardware state to <log>.
 *
 * Dispatches get the same treatment.  Transfers are carried out in memory as
 * far as they go from buffers to buffers; what the driver's own shaders get to
 * see goes to the log for all of them.
 *
 * Two driver builds are equivalent for these workloads when both runs pass
 * and their logs are identical.  Lines starting with '~' hold values which
 * may legitimately change with the compiler and are ignored by compare.py.
 *
 * If the driver has the private binding interface for tgd3d, half as many
 * additional seeds use it.  Their log goes to <log>.private because there may
 * be nothing to compare it with.
 *
 * The last argument makes the model lose the Nth write of a kind, to see
 * whether the checks would notice.
 */
#include "host_arguments.h"
#include "nvk_dispatches.h"
#include "nvk_internal.h"
#include "nvk_passes.h"
#include "nvk_programs.h"
#include "nvk_transfers.h"
#include "stream_bindings.h"

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstring>
#include <random>

extern "C" {
#include "nvk_scene.h"
#include "drf.h"
#include "clb06f.h"
#include "clb0b5.h"
#include "clb197.h"
#include "clb1c0.h"
#include "clb1c0qmd.h"
}

namespace {

struct Range {
   uint64_t base, end;
   std::string name;
};

struct UboState {
   uint64_t address = 0;
   uint32_t size = 0;
};

/* What a barrier has to see to.  Shaders store through a cache of their own
 * and read through one for constants, one for textures and one for the rest;
 * dispatches are described in memory; and the front end of the channel reads
 * the arguments of indirect commands ahead of everything. */
enum : uint32_t {
   NEED_WAIT = 1 << 0,
   NEED_WRITE_BACK = 1 << 1,
   NEED_LOADS = 1 << 2,
   NEED_CONSTANTS = 1 << 3,
   NEED_TEXTURES = 1 << 4,
   NEED_DISPATCHES = 1 << 5,
   NEED_FRONT_END = 1 << 6,
};

struct BarrierNeeds {
   uint32_t any = 0;
   uint32_t after_wait = 0; /* of these in the right order */
};

/* From the tables of the specification, not from the driver */
struct BarrierScope {
   VkPipelineStageFlags2 stages;
   VkAccessFlags2 access;
   uint32_t needs;
};

const BarrierScope before_barriers[] = {
   {VK_PIPELINE_STAGE_2_NONE, 0, 0},
   {VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0, 0},
   {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT, 0},
   {VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0, NEED_WAIT},
   {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, NEED_WAIT},
   {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT, NEED_WAIT},
   {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, NEED_WAIT | NEED_WRITE_BACK},
   {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, NEED_WAIT},
   {VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, NEED_WAIT | NEED_WRITE_BACK},
   {VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, NEED_WAIT | NEED_WRITE_BACK},
   {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, NEED_WAIT | NEED_WRITE_BACK},
   {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, NEED_WAIT},
   {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, NEED_WAIT | NEED_WRITE_BACK},
   {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT, NEED_WAIT},
   {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, NEED_WAIT},
   {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, NEED_WAIT},
   {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, NEED_WAIT | NEED_WRITE_BACK},
   {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, NEED_WAIT | NEED_WRITE_BACK},
   {VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, NEED_WAIT | NEED_WRITE_BACK}, /* fills buffers */
   {VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, NEED_WAIT},
   {VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, NEED_WAIT},
};

const BarrierScope after_barriers[] = {
   {VK_PIPELINE_STAGE_2_NONE, 0, 0},
   {VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0, 0},
   {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0, 0},
   {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT,
    NEED_LOADS | NEED_CONSTANTS | NEED_TEXTURES | NEED_DISPATCHES | NEED_FRONT_END},
   {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_READ_BIT, NEED_LOADS | NEED_TEXTURES},
   {VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, VK_ACCESS_2_SHADER_READ_BIT, NEED_LOADS | NEED_TEXTURES},
   {VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, 0},
   {VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_UNIFORM_READ_BIT, NEED_LOADS | NEED_CONSTANTS},
   {VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, NEED_LOADS},
   {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, NEED_TEXTURES},
   {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT, NEED_TEXTURES},
   {VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_UNIFORM_READ_BIT, NEED_LOADS | NEED_CONSTANTS},
   {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, NEED_LOADS},
   {VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, 0},
   {VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, NEED_FRONT_END | NEED_DISPATCHES},
   {VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT, VK_ACCESS_2_INDEX_READ_BIT, 0},
   {VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT, VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT, 0},
   {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT, 0},
   {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, NEED_LOADS | NEED_TEXTURES},
   {VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, NEED_LOADS | NEED_TEXTURES},
   {VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, NEED_TEXTURES},
   {VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT, NEED_FRONT_END},
};

/* What the application asked for, tracked from the API calls alone. */
struct Expected {
   scene_ubo_mode mode = SCENE_UBO_SET;
   bool many = false; /* the shader which uses SCENE_MANY_UBOS buffers */
   UboState ubo[SCENE_MANY_UBOS];
   uint32_t handles[SCENE_HANDLES] = {}; /* by binding of the texture set */
   UboState array[EXTRA_UBOS];
   uint32_t image = 0; /* the handle in EXTRA_SET */
   StageShaders stages = {};
   const Pipeline *pipeline = nullptr; /* that they come from */
   uint64_t vb = 0, vb_size = 0, ib = 0, ib_size = 0; /* all 0 for null buffers */
   uint32_t vb_stride = 0;
   VkIndexType index_type = VK_INDEX_TYPE_UINT16;
   float push[16] = {};
   BarrierNeeds needs; /* of the barriers since the command before */
};

/* One command buffer's draws in order; submission replays them. */
struct ExpectedDraw {
   Expected state;
   const RenderPass *pass;
   uint32_t samples;
   bool secondary;
   bool indexed;
   uint32_t first, count, instances;
   int32_t vertex_offset;
   uint32_t first_instance;
};

class Check {
public:
   Check(const char *driver, const char *spirv, const char *log_path, StreamFault fault)
   {
      log_ = fopen(log_path, "w");
      NVK_HOST_CHECK(log_);
      /* Shows when a shader reads upload memory which nobody has written */
#ifdef _WIN32
      _putenv_s("NVK_DEBUG", "trash_memory");
#else
      setenv("NVK_DEBUG", "trash_memory", 1);
#endif
      /* First: device creation submits the context setup. */
      nvk_stream_set_exec(exec, this);
      nvk_host_open_instance(&vk_, driver);
      vk_.allocator = &nvk_host_counting_allocator;
      NVK_HOST_VK(nvk_host_create_device(&vk_, nullptr));
      NVK_HOST_CHECK(nvk_host_allocations() > 0);
      internal_ = std::make_unique<InternalPipelines>(vk_);
      scene_create(&s_, &vk_, spirv);
      name(s_.constants, "constants");
      name(s_.geometry, "geometry");
      name(s_.storage, "storage");
      passes_ = std::make_unique<Passes>(&s_, rng_);
      dispatches_ = std::make_unique<Dispatches>(&s_, spirv, rng_);
      name(dispatches_->arguments(), "arguments");
      transfers_ = std::make_unique<Transfers>(&s_, *passes_, rng_);
      for (unsigned i = 0; i <= Transfers::ODD; i++)
         name(transfers_->buffer(i), ("buffer " + std::to_string(i)).c_str());
      for (const auto *images : {&passes_->images(), &transfers_->images()}) {
         for (const PassImage &image : *images)
            ranges_.push_back({image.address, image.address + image.size - 1, "image " + image.name});
      }
      model_.on_draw = [this](const StreamDraw &d) { draw_seen(d); };
      model_.on_clear = [this](uint32_t v) { log("clear %x\n", v); log_state(nullptr); };
      model_.on_dispatch = [this](const uint32_t *qmd) { dispatch_seen(qmd); };
      model_.on_copy = [this](const StreamCopy &c) { copy_seen(c); };
      model_.on_barrier = [this](uint32_t m, uint32_t v) { barrier_seen(m, v); };
      model_.on_store = [this](uint64_t a, uint32_t bytes) { store_seen(a, bytes); };
      for (unsigned i = 0; i < SCENE_SETS; i++) {
         for (unsigned b = 0; b < SCENE_UBOS; b++)
            sets_[i][b] = {constant((i + b) * SCENE_STEP), SCENE_STEP};
      }
      programs_ = std::make_unique<Programs>(&s_, spirv, *passes_);
      create_extra_sets();
      learn_shaders();
      learn_textures();
      model_.fault = fault;
      for (uint64_t &n : model_.fault_points)
         n = 0;
   }

   ~Check()
   {
      nvk_stream_set_exec(nullptr, nullptr);
      vk_.DestroyDescriptorPool(vk_.device, extra_pool_, nullptr);
      transfers_.reset();
      dispatches_.reset();
      programs_.reset();
      passes_.reset();
      scene_destroy(&s_);
      internal_.reset();
      nvk_host_close(&vk_);
      fclose(log_);
   }

   bool has_private() const { return s_.modes > SCENE_UBO_DIRECT; }
   void transfer_queries();
   void run(unsigned seed, unsigned ops, bool use_private);
   void open_log(const std::string &path)
   {
      fclose(log_);
      log_ = fopen(path.c_str(), "w");
      NVK_HOST_CHECK(log_);
      last_state_.clear();
   }
   bool failed() const { return !error_.empty() || !model_.error.empty(); }
   std::string message() const { return error_.empty() ? model_.error : error_; }
   const StreamCounters &counters() const { return model_.counters; }
   const uint64_t *fault_points() const { return model_.fault_points; }
   const std::string &lost() const { return model_.fault_text; }
   const StreamBindings &bindings() const { return bindings_; }
   uint64_t checked_ubos = 0, promoted_ubos = 0, checked_draws = 0, checked_root_reads = 0;
   uint64_t set_updates = 0, secondaries = 0;
   uint64_t passes = 0, internal_draws = 0, internal_dispatches = 0;
   uint64_t barriers = 0, command_buffers = 0;
   const Dispatches &dispatches() const { return *dispatches_; }
   uint64_t transfers() const { return transfers_->recorded; }

private:
   static void exec(void *data, uint32_t, const nvk_stream_push *pushes, uint32_t count)
   {
      auto *self = static_cast<Check *>(data);
      if (!self->failed())
         self->model_.exec(pushes, count, self->submission_goes_on_);
#ifdef _WIN32
      self->submission_goes_on_ = true;
#endif
   }

   void log(const char *format, ...) __attribute__((format(printf, 2, 3)))
   {
      va_list args;
      va_start(args, format);
      vfprintf(log_, format, args);
      va_end(args);
   }
   void error(const char *format, ...) __attribute__((format(printf, 2, 3)))
   {
      if (!error_.empty())
         return;
      char text[400];
      va_list args;
      va_start(args, format);
      const int prefix = snprintf(text, sizeof(text), "draw %zu: ", (size_t)checked_draws);
      vsnprintf(text + prefix, sizeof(text) - prefix, format, args);
      va_end(args);
      error_ = text;
   }

   void name(const nvk_host_buffer &b, const char *text)
   {
      ranges_.push_back({b.address, b.address + b.size, text});
   }
   std::string address(uint64_t va) const
   {
      char text[96];
      for (const Range &r : ranges_) {
         if (va >= r.base && va <= r.end) {
            snprintf(text, sizeof(text), "%s+%" PRIx64, r.name.c_str(), va - r.base);
            return text;
         }
      }
      return va ? "internal" : "0";
   }
   uint64_t constant(uint32_t offset) const { return s_.constants.address + offset; }
   /* Of something of the application's, otherwise an empty string */
   std::string known_address(uint64_t va) const
   {
      const std::string text = address(va);
      return text == "internal" || text == "0" ? "" : text;
   }

   void create_extra_sets();
   VkDescriptorImageInfo extra_image(unsigned texture) const;
   void learn_shaders();
   void learn_textures();
   void check_listing(const nvk_probe_shader &shader, const char *name);
   void log_state(const Expected *e, const StreamDraw *d = nullptr);
   void draw_seen(const StreamDraw &d);
   void internal_draw_seen(const StreamDraw &d);
   void dispatch_seen(const uint32_t *qmd);
   void store_seen(uint64_t address, uint32_t bytes);
   void copy_seen(const StreamCopy &c);
   void barrier_seen(uint32_t method, uint32_t value);
   void check_barriers(const BarrierNeeds &needs);
   void check_ubo(const StageShader &shader, unsigned set, unsigned binding, unsigned element, const UboState &want);
   void check_textures(const nvk_probe_shader &shader);
   uint32_t handle_word(const nvk_probe_shader &shader, unsigned binding);

   /* Workload */
   unsigned pick(unsigned n) { return std::uniform_int_distribution<unsigned>(0, n - 1)(rng_); }
   void begin();
   void begin_pass(const RenderPass &pass, VkRenderingFlags flags = 0);
   void end_pass(bool suspend = false);
   void forget_state();
   void start_state(const Expected *before = nullptr);
   void bind_all(const Expected *before = nullptr);
   void bind_ubos();
   void bind_textures();
   void bind_extra();
   void bind_many();
   void bind_indices(uint64_t offset, uint64_t size);
   void push_constants(unsigned first, unsigned count);
   void bind_stages(unsigned mask);
   void bind_objects();
   bool bind_pipeline(const Pipeline *again = nullptr);
   void step();
   void draw();
   void work();
   void barrier();
   void submit(const VkCommandBuffer *cmds, unsigned count);
   void execute_secondary();
   void execute_whole_passes();
   VkCommandBuffer secondary();
   void suspend_and_resume();
   void draw_views();
   void draw_nothing();
   VkDescriptorBufferInfo random_buffer(UboState &want);
   void next_direct_buffer(unsigned slot);
   unsigned push_ubos(VkPipelineLayout layout, unsigned bindings, unsigned skip);
   void lose_pushed_ubos();
   void write_set(unsigned set, bool all);
   void change_sets();

   nvk_host vk_;
   scene s_;
   FILE *log_;
   StreamModel model_;
   StreamBindings bindings_{model_};
   std::string error_;
   std::vector<Range> ranges_;
   StageShader many_[2][2];
   std::set<uint32_t> vertex_programs_; /* as opposed to the driver's */
   const Pipeline *recent_pipelines_[SCENE_UBO_MODES][PASS_KINDS][3] = {};
   std::map<uint32_t, std::string> last_state_;
   uint32_t texture_handles_[SCENE_TEXTURES][2] = {};

   std::mt19937 rng_;
   VkCommandBuffer cmd_ = VK_NULL_HANDLE;
   Expected now_;
   bool private_ = false;            /* may use the interface for tgd3d */
   bool handles_known_ = false;      /* set_handles() was used for all */
   bool extra_known_ = false;        /* everything was pushed to EXTRA_SET */
   uint32_t direct_handles_[SCENE_HANDLES] = {};
   UboState sets_[SCENE_SETS][SCENE_UBOS]; /* contents of the scene's ubo_sets */
   bool bound_[SCENE_SETS] = {};     /* by what gets submitted next */
   UboState many_set_[SCENE_MANY_UBOS];
   bool many_set_bound_ = false;
   UboState direct_before_[SCENE_MANY_UBOS]; /* before the last change of a slot */
   struct {
      bool ever = false;             /* since the start of the command buffer */
      bool valid = false;            /* and nothing else was bound since then */
      UboState buffer;
   } pushed_[SCENE_MANY_UBOS];       /* to set 0 */
   VkDescriptorPool extra_pool_ = VK_NULL_HANDLE;
   VkDescriptorSet extra_sets_[SCENE_UBO_MODES][EXTRA_SETS] = {}; /* where they are not pushed */
   bool in_secondary_ = false;       /* the primary one waits for this */
   bool pass_fixed_ = false;         /* the render pass must not end */
   VkCommandBufferUsageFlags usage_ = 0; /* of the command buffers */
   bool submission_goes_on_ = false; /* the queue has sent a part of it */
   BarrierNeeds needs_;              /* since the last draw or dispatch recorded */
   BarrierNeeds seen_;               /* since the last one the hardware got */
   std::vector<VkCommandBuffer> secondaries_;
   std::vector<ExpectedDraw> expected_;
   size_t next_expected_ = 0;
   unsigned views_seen_ = 0;         /* of the expected draw */
   std::vector<std::pair<ExpectedDispatch, BarrierNeeds>> expected_dispatches_;
   size_t next_dispatch_ = 0;
   /* Root tables which dispatches may still read, or the constant buffer cache may still have */
   std::vector<Range> running_, cached_;
   std::unique_ptr<InternalPipelines> internal_;
   std::unique_ptr<Passes> passes_;
   std::unique_ptr<Programs> programs_;
   std::unique_ptr<Dispatches> dispatches_;
   std::unique_ptr<Transfers> transfers_;
   StateCommands state_{&s_, rng_};
   std::deque<RenderPass> used_passes_; /* of the command buffer */
   const RenderPass *pass_ = nullptr;
   uint32_t samples_ = 1; /* what the render pass needs */
   unsigned resolves_ = 0;           /* asked for by the command buffer */
   uint64_t resolve_draws_ = 0;       /* observed on the GPU side */
};

/* The driver has to know all reads of the root table, or it would not keep
 * that part of it up to date for the shader. */
void
Check::check_listing(const nvk_probe_shader &shader, const char *name)
{
   const bool listed = stream_root_reads(shader, [&](uint32_t offset, uint32_t bytes) {
      if (!nvk_probe_root_read_known(&shader, offset, bytes))
         error("%s reads %u bytes at %x of the root table behind the driver's back", name, bytes, offset);
      checked_root_reads++;
   });
   if (!listed)
      error("%s has no listing", name);
   /* Shaders of other compilers only have their code. */
   const std::string wrong = stream_root_reads_differ(shader);
   if (!wrong.empty())
      error("%s: %s", name, wrong.c_str());
}

void
Check::learn_shaders()
{
   for (unsigned push = 0; push < 2; push++) {
      for (unsigned i = 0; i < 2; i++) {
         StageShader &shader = many_[push][i];
         shader.name = "many " + std::to_string(push) + "." + std::to_string(i);
         shader.stage = i ? STAGE_FRAGMENT : STAGE_VERTEX;
         shader.object = s_.many[push].shaders[i];
         shader.probe = nvk_probe_shader_object(shader.object);
         shader.ubos = i ? (1u << SCENE_MANY_UBOS) - 1 : 3;
         check_listing(shader.probe, shader.name.c_str());
      }
      vertex_programs_.insert(many_[push][0].probe.program);
   }
   for (const StageShader &shader : programs_->shaders()) {
      check_listing(shader.probe, shader.name.c_str());
      if (shader.stage == STAGE_VERTEX)
         vertex_programs_.insert(shader.probe.program);
   }

   for (const ComputeShader &shader : dispatches_->shaders())
      check_listing(shader.probe, shader.name);
}

/* Descriptor memory holds opaque handles.  Learn each set's handles from the
 * ordinary path: bind it, draw, and read the memory the shader would read. */
void
Check::learn_textures()
{
   VkCommandBuffer cmd = nvk_host_command_buffer(&vk_, s_.commands);
   const auto hook = model_.on_draw;
   for (unsigned t = 0; t < SCENE_TEXTURES; t++) {
      model_.on_draw = [&, t](const StreamDraw &) {
         const nvk_probe_shader fs = nvk_probe_shader_object(s_.layouts[SCENE_UBO_SET].shaders[0][1]);
         for (unsigned b = 0; b < 2; b++) {
            const uint32_t offset = nvk_probe_binding_offset(s_.layouts[0].texture, b, 0);
            texture_handles_[t][b] = bindings_.set_word(fs, 1, offset);
         }
      };
      nvk_host_begin(&vk_, cmd);
      scene_begin_rendering(&s_, cmd, 0);
      scene_default_state(&s_, cmd);
      scene_bind(&s_, cmd, SCENE_UBO_SET);
      vk_.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_.layouts[0].pipeline, 1, 1,
                                &s_.texture_sets[t], 0, nullptr);
      vk_.CmdDraw(cmd, 3, 1, 0, 0);
      vk_.CmdEndRendering(cmd);
      NVK_HOST_VK(vk_.EndCommandBuffer(cmd));
      nvk_host_submit(&vk_, cmd);
   }
   vk_.FreeCommandBuffers(vk_.device, s_.commands, 1, &cmd);
   model_.on_draw = hook;
   for (unsigned t = 0; t < SCENE_TEXTURES && !failed(); t++) {
      for (unsigned o = 0; o < t; o++) {
         if (texture_handles_[t][0] == texture_handles_[o][0])
            error("texture sets %u and %u look alike; the check would prove nothing", o, t);
      }
      /* The private interface splits the same handles in two. */
      if (has_private()) {
         uint32_t handles[SCENE_HANDLES];
         scene_handles(&s_, t, handles);
         if ((handles[0] | handles[2]) != texture_handles_[t][0] || (handles[1] | handles[3]) != texture_handles_[t][1])
            error("texture set %u: private handles differ from descriptor memory", t);
      }
   }
}

void
Check::check_ubo(const StageShader &shader, unsigned set, unsigned binding, unsigned element, const UboState &want)
{
   const Expected &e = expected_[next_expected_].state;
   const VkDescriptorSetLayout layout =
      e.many ? s_.many[e.mode != SCENE_UBO_SET].ubo : programs_->layout(e.mode).sets[set];
   const StreamUbo u = bindings_.ubo(shader.probe, layout, set, binding, element,
                                     set && e.mode == SCENE_UBO_DYNAMIC ? SCENE_UBOS : 0);
   checked_ubos++;
   promoted_ubos += u.promoted;
   if (!u.read) {
      error("%s set %u binding %u: the shader was compiled without its use", shader.name.c_str(), set, binding);
      return;
   }
   if (u.address != want.address || u.size != want.size) {
      error("%s set %u binding %u[%u] (%s): shader sees %s size %x, API bound %s size %x", shader.name.c_str(), set,
            binding, element, u.promoted ? "slot" : "memory", address(u.address).c_str(), u.size,
            address(want.address).c_str(), want.size);
   }
}

uint32_t
Check::handle_word(const nvk_probe_shader &shader, unsigned binding)
{
   const Expected &e = expected_[next_expected_].state;
   const uint32_t offset = nvk_probe_binding_offset(s_.layouts[e.mode].texture, binding, 0);
   if (e.mode == SCENE_UBO_DIRECT)
      return bindings_.root_word(shader.group, nvk_probe_root_dynamic_buffer(0, 0) + offset);
   return bindings_.set_word(shader, 1, offset);
}

void
Check::check_textures(const nvk_probe_shader &shader)
{
   const Expected &e = expected_[next_expected_].state;
   for (unsigned b = 0; b < (e.mode == SCENE_UBO_DIRECT ? SCENE_HANDLES : 2); b++) {
      const uint32_t handle = handle_word(shader, b);
      if (handle != e.handles[b])
         error("texture binding %u: shader sees %x, API bound %x", b, handle, e.handles[b]);
   }
}

void
Check::log_state(const Expected *e, const StreamDraw *d)
{
   for (uint32_t m = 0x100; m < NVB197_SET_MME_SHADOW_SCRATCH(0); m += 4) {
      if (!stream_is_state(m))
         continue;
      const uint32_t v = model_.reg3d(m);
      std::string text;
      char number[64];
      bool compiler = false;
      if (model_.leftover3d(m)) {
         if (d && model_.matters(m, d->indexed))
            error("the draw relies on what an earlier command buffer left in %s (%04x)", stream_method_name(m), m);
         if (stream_is_address(m - 4))
            continue;
         text = "leftover";
      } else if (stream_is_address(m)) {
         text = address((uint64_t)(v & 0xff) << 32 | model_.reg3d(m + 4));
      } else if (stream_is_address(m - 4)) {
         continue;
      } else {
         snprintf(number, sizeof(number), "%x", v);
         text = number;
      }
      bool skip = false;
      for (unsigned j = 0; j < 6; j++) {
         if (m == NVB197_SET_PIPELINE_PROGRAM(j)) {
            /* draw_seen() has checked these, and unused stages do not matter */
            skip = !e || !j || !e->stages[j - 1];
            if (!skip)
               text = e->stages[j - 1]->name;
         }
         compiler |= m == NVB197_SET_PIPELINE_REGISTER_COUNT(j);
      }
      if (skip)
         continue;
      std::string &last = last_state_[m];
      if (last != text) {
         last = text;
         log("%s%04x %s = %s\n", compiler ? "~" : "  ", m, stream_method_name(m), text.c_str());
      }
   }
   const std::string zcull = model_.zcull_changes();
   if (!zcull.empty())
      log("  ZCULL subregions %s\n", zcull.c_str());
}

void
Check::draw_seen(const StreamDraw &d)
{
   if (failed())
      return;
   for (const std::string &e : model_.events)
      log("event %s\n", e.c_str());
   if (!vertex_programs_.count(model_.reg3d(NVB197_SET_PIPELINE_PROGRAM(1)))) {
      internal_draw_seen(d);
      return;
   }
   if (next_expected_ >= expected_.size()) {
      error("unexpected draw");
      return;
   }
   const ExpectedDraw &want = expected_[next_expected_];
   log("draw indexed %d first %u count %u instances %u topology %x\n", d.indexed, d.first, d.count,
       d.instances, d.topology);
   if (d.indexed != want.indexed || d.first != want.first || d.count != want.count ||
       d.instances != want.instances)
      error("draw parameters differ from the API call");
   if (model_.reg3d(NVB197_SET_GLOBAL_BASE_VERTEX_INDEX) != (uint32_t)(want.indexed ? want.vertex_offset : 0) ||
       model_.reg3d(NVB197_SET_GLOBAL_BASE_INSTANCE_INDEX) != want.first_instance)
      error("base vertex/instance %x/%x, API %x/%x", model_.reg3d(NVB197_SET_GLOBAL_BASE_VERTEX_INDEX),
            model_.reg3d(NVB197_SET_GLOBAL_BASE_INSTANCE_INDEX), want.vertex_offset, want.first_instance);
   const std::string wrong = passes_->check(model_, *want.pass, want.samples);
   if (!wrong.empty())
      error("%s (render pass %s)", wrong.c_str(), want.pass->text().c_str());
   if (!views_seen_)
      check_barriers(want.state.needs);

   const Expected &e = want.state;
   for (unsigned i = 0; i < STAGES; i++) {
      const uint32_t setup = model_.reg3d(NVB197_SET_PIPELINE_SHADER(i + 1));
      const bool on = NVVAL_GET(setup, NVB197, SET_PIPELINE_SHADER, ENABLE);
      if (!e.stages[i]) {
         if (on)
            error("stage %u is on without a shader", i);
         continue;
      }
      const StageShader &shader = *e.stages[i];
      if (!on || NVVAL_GET(setup, NVB197, SET_PIPELINE_SHADER, TYPE) != i + 1 ||
          model_.reg3d(NVB197_SET_PIPELINE_PROGRAM(i + 1)) != shader.probe.program)
         error("%s is not bound", shader.name.c_str());
      if (model_.reg3d(NVB197_SET_PIPELINE_REGISTER_COUNT(i + 1)) != shader.probe.registers)
         error("%s does not have %u registers", shader.name.c_str(), shader.probe.registers);
      bindings_.check_data(shader.probe);
      for (unsigned b = 0; b < SCENE_MANY_UBOS; b++) {
         if (shader.ubos >> b & 1)
            check_ubo(shader, 0, b, 0, e.ubo[b]);
      }
      if (shader.flags & READS_TEXTURES)
         check_textures(shader.probe);
      for (unsigned i = 0; i < EXTRA_UBOS && (shader.flags & READS_ARRAY); i++)
         check_ubo(shader, EXTRA_SET, 0, i, e.array[i]);
      if (shader.flags & READS_IMAGE) {
         const uint32_t offset = nvk_probe_binding_offset(programs_->layout(e.mode).sets[EXTRA_SET], 1, 0);
         const uint32_t handle = bindings_.set_word(shader.probe, EXTRA_SET, offset);
         if (handle != e.image)
            error("%s sees image %x, API bound %x", shader.name.c_str(), handle, e.image);
      }
      for (unsigned c = 0; c < 16; c++) {
         if (!(shader.flags & (c < 4 ? READS_PUSH : c >= 8 && c < 12 ? READS_LATE_PUSH : 0)))
            continue;
         uint32_t bits;
         memcpy(&bits, &e.push[c], 4);
         if (bindings_.root_word(shader.probe.group, nvk_probe_root_push() + c * 4) != bits)
            error("push constant %u is stale", c);
      }
   }

   const nvk_probe_shader &vs = e.stages[STAGE_VERTEX]->probe;
   if (bindings_.base_vertex(vs.group) != (want.indexed ? (uint32_t)want.vertex_offset : want.first) ||
       bindings_.base_instance(vs.group) != want.first_instance)
      error("shaders see base vertex/instance %x/%x", bindings_.base_vertex(vs.group), bindings_.base_instance(vs.group));
   uint32_t views = want.pass->view_mask;
   for (unsigned i = 0; i < views_seen_; i++)
      views &= views - 1;
   const uint32_t view = views ? __builtin_ctz(views) : 0;
   const StageShader *const last = e.stages[STAGE_GEOMETRY] ? e.stages[STAGE_GEOMETRY] :
                                   e.stages[STAGE_EVALUATION] ? e.stages[STAGE_EVALUATION] : e.stages[STAGE_VERTEX];
   const uint32_t layer = last->flags & SETS_LAYER ? NVDEF(NVB197, SET_RT_LAYER, CONTROL, GEOMETRY_SHADER_SELECTS_LAYER)
                                                   : view;
   if (model_.reg3d(NVB197_SET_RT_LAYER) != layer ||
       bindings_.root_word(vs.group, nvk_probe_root_view_index()) != view)
      error("renders to layer %x and sees view %x instead of %x", model_.reg3d(NVB197_SET_RT_LAYER),
            bindings_.root_word(vs.group, nvk_probe_root_view_index()), view);

   const uint32_t format = model_.reg3d(NVB197_SET_VERTEX_STREAM_A_FORMAT(0));
   const uint64_t nowhere = model_.address3d(nvk_probe_empty_buffer_register());
   const uint64_t want_vb = e.vb ? e.vb : nowhere, want_ib = e.ib ? e.ib : nowhere;
   const uint64_t vb = model_.address3d(NVB197_SET_VERTEX_STREAM_A_LOCATION_A(0));
   const uint64_t limit = model_.address3d(NVB197_SET_VERTEX_STREAM_LIMIT_A_A(0));
   if (!NVVAL_GET(format, NVB197, SET_VERTEX_STREAM_A_FORMAT, ENABLE) ||
       NVVAL_GET(format, NVB197, SET_VERTEX_STREAM_A_FORMAT, STRIDE) != e.vb_stride ||
       !vb || vb != want_vb || limit != want_vb + e.vb_size - 1)
      error("vertex buffer %s..%s stride %u, API %s size %" PRIx64 " stride %u", address(vb).c_str(),
            address(limit).c_str(), (unsigned)NVVAL_GET(format, NVB197, SET_VERTEX_STREAM_A_FORMAT, STRIDE),
            address(e.vb).c_str(), e.vb_size, e.vb_stride);
   if (want.indexed) {
      const uint64_t ib = model_.address3d(NVB197_SET_INDEX_BUFFER_A);
      const uint64_t end = model_.address3d(NVB197_SET_INDEX_BUFFER_C);
      const uint32_t size = model_.reg3d(NVB197_SET_INDEX_BUFFER_E);
      const uint32_t want_size = e.index_type == VK_INDEX_TYPE_UINT32 ? NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_FOUR_BYTES :
                                 e.index_type == VK_INDEX_TYPE_UINT16 ? NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_TWO_BYTES :
                                                                        NVB197_SET_INDEX_BUFFER_E_INDEX_SIZE_ONE_BYTE;
      if (!ib || ib != want_ib || end != want_ib + e.ib_size - 1 || size != want_size ||
          model_.reg3d(NVB197_SET_DA_PRIMITIVE_RESTART_INDEX) != ~0u >> (32 - (8 << want_size)))
         error("index buffer %s..%s type %u restart %x, API %s size %" PRIx64 " type %x", address(ib).c_str(),
               address(end).c_str(), size, model_.reg3d(NVB197_SET_DA_PRIMITIVE_RESTART_INDEX), address(e.ib).c_str(),
               e.ib_size, e.index_type);
   }
   if (!bindings_.error.empty())
      error("%s", bindings_.error.c_str());
   log_state(&e, &d);
   if (!error_.empty()) {
      error_ += " (";
      for (const StageShader *stage : e.stages)
         error_ += stage ? stage->name + ", " : "";
      error_ += (e.pipeline ? e.pipeline->name : std::string("shader objects")) +
                (want.secondary ? ", in a secondary command buffer" : "") + ")";
   }
   checked_draws++;
   views_seen_++;
   if (views & (views - 1))
      return; /* the same for another view */
   views_seen_ = 0;
   next_expected_++;
}

void
Check::barrier_seen(uint32_t m, uint32_t v)
{
   uint32_t seen = 0;
   switch (m) {
   case NVB06F_WFI:
      seen = v == NVB06F_WFI_SCOPE_ALL ? NEED_WAIT | NEED_FRONT_END : 0;
      break;
   case NVB197_WAIT_FOR_IDLE: /* these methods are the same for compute */
      seen = NEED_WAIT;
      break;
   case NVB197_INVALIDATE_SHADER_CACHES:
      seen = NEED_WAIT | (NVVAL_GET(v, NVB197, INVALIDATE_SHADER_CACHES, FLUSH_DATA) ? NEED_WRITE_BACK : 0);
      break;
   case NVB197_INVALIDATE_SHADER_CACHES_NO_WFI: case NVB1C0_INVALIDATE_SHADER_CACHES_NO_WFI:
      seen = (NVVAL_GET(v, NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, GLOBAL_DATA) ? NEED_LOADS : 0) |
             (NVVAL_GET(v, NVB197, INVALIDATE_SHADER_CACHES_NO_WFI, CONSTANT) ? NEED_CONSTANTS : 0);
      break;
   case NVB197_INVALIDATE_TEXTURE_DATA_CACHE: case NVB197_INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI:
      seen = NVVAL_GET(v, NVB197, INVALIDATE_TEXTURE_DATA_CACHE, LINES) ==
             NVB197_INVALIDATE_TEXTURE_DATA_CACHE_LINES_ALL ? NEED_TEXTURES : 0;
      break;
   case NVB1C0_INVALIDATE_SKED_CACHES:
      seen = NEED_DISPATCHES;
      break;
   case NVB0B5_LAUNCH_DMA: /* without data; other engines wait for this one when they take over */
      seen = NVVAL_GET(v, NVB0B5, LAUNCH_DMA, DATA_TRANSFER_TYPE) ==
             NVB0B5_LAUNCH_DMA_DATA_TRANSFER_TYPE_NON_PIPELINED &&
             NVVAL_GET(v, NVB0B5, LAUNCH_DMA, FLUSH_ENABLE) ? NEED_WAIT : 0;
      break;
   }
   seen_.any |= seen;
   if ((seen | seen_.after_wait) & NEED_WAIT)
      seen_.after_wait |= seen;
   if (seen & NEED_WAIT) {
      cached_.insert(cached_.end(), running_.begin(), running_.end());
      running_.clear();
   }
   if (seen & NEED_CONSTANTS)
      cached_.clear();
}

void
Check::check_barriers(const BarrierNeeds &needs)
{
   const uint32_t missing = (needs.any & ~seen_.any) | (needs.after_wait & ~seen_.after_wait);
   if (missing)
      error("a barrier before this did not do %x", missing);
   seen_ = {};
}

/* Linear images which the hardware cannot render to */
void
Check::copy_seen(const StreamCopy &c)
{
   if (failed())
      return;
   const std::string src = address(c.src), dst = address(c.dst);
   if (src.rfind("image", 0) && dst.rfind("image", 0))
      return;
   log("copy %s%s -> %s%s, %u lines of %u bytes\n", src.c_str(), c.src_linear ? " linear" : "", dst.c_str(),
       c.dst_linear ? " linear" : "", c.lines, c.src_line_bytes);
}

/* The driver resolves, copies and blits with draws of its own. */
void
Check::internal_draw_seen(const StreamDraw &d)
{
   const InternalPipeline *pipeline = internal_->graphics(model_);
   log("internal draw first %u count %u instances %u topology %x with %s\n", d.first, d.count, d.instances, d.topology,
       pipeline ? pipeline->name.c_str() : "unknown shaders");
   log_state(nullptr, &d);
   internal_draws++;
   /* Only the resolve fragment shader from vk_meta_blit_resolve.c
    * satisfies a resolve. A copy or blit draws rectangles too.
    */
   if (pipeline && pipeline->name.find("vk-meta-resolve ") != std::string::npos)
      resolve_draws_++;
   if (!pipeline) {
      error("a draw with shaders nobody has bound");
      return;
   }
   const auto name = [this](uint64_t va) { return known_address(va); };
   log("%s", internal_->inputs(*pipeline, model_, bindings_, name).c_str());
   if (!internal_->error.empty()) {
      error("%s", internal_->error.c_str());
      return;
   }
   /* Corners of rectangles: x, y, z and the layer */
   const uint32_t stride = NVVAL_GET(model_.reg3d(NVB197_SET_VERTEX_STREAM_A_FORMAT(0)), NVB197,
                                     SET_VERTEX_STREAM_A_FORMAT, STRIDE);
   const uint64_t vertices = model_.address3d(NVB197_SET_VERTEX_STREAM_A_LOCATION_A(0));
   for (uint32_t i = d.first; i < d.first + d.count; i++) {
      const auto *v = static_cast<const float *>(nvk_stream_map(vertices + i * stride, 16));
      if (!v || stride != 16) {
         error("no vertices for a draw of the driver");
         return;
      }
      log("  vertex %g %g %g %g\n", v[0], v[1], v[2], v[3]);
   }
   if (!bindings_.error.empty())
      error("%s: %s", pipeline->name.c_str(), bindings_.error.c_str());
}

void
Check::dispatch_seen(const uint32_t *qmd)
{
   if (failed())
      return;
   for (const std::string &e : model_.events)
      log("event %s\n", e.c_str());
   const uint32_t groups[3] = {
      uint32_t(NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CTA_RASTER_WIDTH)),
      uint32_t(NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CTA_RASTER_HEIGHT)),
      uint32_t(NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, CTA_RASTER_DEPTH)),
   };
   const auto name = [this](uint64_t va) { return known_address(va); };
   const StreamCbuf &root = model_.cbuf(NVK_PROBE_COMPUTE_GROUP, 0);
   if (root.valid)
      running_.push_back({root.address, root.address + root.size - 1, ""});

   /* Conditional rendering is for the application's dispatches only. */
   const InternalPipeline *pipeline = internal_->compute(NVVAL_MW_GET(qmd, NVB1C0, QMDV00_06, PROGRAM_OFFSET));
   if (model_.regcs(NVB1C0_SET_RENDER_ENABLE_OVERRIDE) !=
       (pipeline ? NVB1C0_SET_RENDER_ENABLE_OVERRIDE_MODE_ALWAYS_RENDER :
                   NVB1C0_SET_RENDER_ENABLE_OVERRIDE_MODE_USE_RENDER_ENABLE))
      error("a dispatch %s conditional rendering", pipeline ? "of the driver depends on" : "ignores");
   if (pipeline) {
      internal_dispatches++;
      log("internal dispatch %u %u %u with %s\n%s%s", groups[0], groups[1], groups[2], pipeline->name.c_str(),
          describe_qmd(qmd, name).c_str(), internal_->inputs(*pipeline, model_, bindings_, name).c_str());
      uint32_t push[8];
      for (unsigned i = 0; i < 8; i++)
         push[i] = bindings_.root_word(NVK_PROBE_COMPUTE_GROUP, nvk_probe_root_push() + 4 * i);
      std::string wrong = !internal_->error.empty() ? internal_->error : bindings_.error;
      const nvk_probe_shader &probe = pipeline->shaders[0].probe;
      for (unsigned i = 0; i < 3 && wrong.empty(); i++) {
         const uint32_t base = nvk_probe_root_base_group() + 4 * i, count = nvk_probe_root_group_count() + 4 * i;
         if (nvk_probe_root_read_known(&probe, base, 4) && bindings_.root_word(probe.group, base) != 0)
            wrong = "it does not start with the first group";
         if (nvk_probe_root_read_known(&probe, count, 4) && bindings_.root_word(probe.group, count) != groups[i])
            wrong = "it reads another number of groups";
      }
      if (wrong.empty())
         wrong = transfers_->run(pipeline->name, push, groups);
      if (!wrong.empty())
         error("%s: %s", pipeline->name.c_str(), wrong.c_str());
      return;
   }

   if (next_dispatch_ >= expected_dispatches_.size()) {
      error("unexpected dispatch");
      return;
   }
   const auto &[want, needs] = expected_dispatches_[next_dispatch_++];
   check_barriers(needs);
   log("dispatch %u %u %u with %s\n%s", groups[0], groups[1], groups[2], want.state.shader->name,
       describe_qmd(qmd, name).c_str());
   std::string wrong = dispatches_->check(want, qmd, bindings_);
   if (wrong.empty())
      wrong = bindings_.error;
   if (!wrong.empty())
      error("dispatch %zu: %s", next_dispatch_, wrong.c_str());
}

/* An indirect dispatch writes its size into a root table, but not into one
 * which another dispatch has used. */
void
Check::store_seen(uint64_t address, uint32_t bytes)
{
   const auto hit = [&](const Range &r) { return address <= r.end && address + bytes > r.base; };
   if (std::any_of(running_.begin(), running_.end(), hit))
      error("the root table of a dispatch changes while it may still run");
   if (std::any_of(cached_.begin(), cached_.end(), hit))
      error("a root table changes but the constant buffer cache may keep it");
}

VkDescriptorBufferInfo
Check::random_buffer(UboState &want)
{
   switch (pick(8)) {
   case 0: /* null descriptor */
      want = {};
      return {VK_NULL_HANDLE, 0, VK_WHOLE_SIZE};
   case 1: { /* whatever is left of the buffer */
      const uint32_t range = (1 + pick(60)) * SCENE_STEP, offset = s_.constants.size - range;
      want = {constant(offset), range};
      return {s_.constants.handle, offset, VK_WHOLE_SIZE};
   }
   case 2: { /* a size which is not a multiple of the 256-byte bind granularity */
      const uint32_t range = 16 + 16 * pick(63), offset = pick(4 * SCENE_SETS) * 256;
      want = {constant(offset), (range + 255) & ~255u};
      return {s_.constants.handle, offset, range};
   }
   default: {
      const uint32_t offset = pick(SCENE_SETS) * SCENE_STEP;
      want = {constant(offset), SCENE_STEP};
      return {s_.constants.handle, offset, SCENE_STEP};
   }
   }
}

/* Applications of Direct3D often go back to the buffer a slot had before, or
 * have another part of the same one there. */
void
Check::next_direct_buffer(unsigned slot)
{
   UboState &now = now_.ubo[slot], next;
   switch (pick(6)) {
   case 0:
      next = direct_before_[slot];
      break;
   case 1:
      next = {now.address, now.size ? 256 * (1 + pick(now.size / 256)) : 0};
      break;
   default:
      random_buffer(next);
      break;
   }
   direct_before_[slot] = now;
   now = next;
}

/* All ways to change the uniform buffers of a set. */
void
Check::write_set(unsigned set, bool all)
{
   VkDescriptorBufferInfo infos[SCENE_UBOS];
   VkWriteDescriptorSet writes[SCENE_UBOS] = {};
   for (unsigned b = 0; b < SCENE_UBOS; b++) {
      writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[b].dstSet = s_.ubo_sets[set];
      writes[b].descriptorCount = 1;
      writes[b].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
   }
   UboState (&want)[SCENE_UBOS] = sets_[set];
   set_updates++;
   switch (pick(all ? 3 : 5)) {
   case 0: { /* one write per binding */
      unsigned n = 0;
      for (unsigned b = 0; b < SCENE_UBOS; b++) {
         if (!all && pick(2))
            continue;
         infos[n] = random_buffer(want[b]);
         writes[n].dstBinding = b;
         writes[n].pBufferInfo = &infos[n];
         n++;
      }
      vk_.UpdateDescriptorSets(vk_.device, n, writes, 0, nullptr);
      break;
   }
   case 1: { /* one write which runs over into the following bindings */
      const unsigned first = all ? 0 : pick(SCENE_UBOS), count = all ? SCENE_UBOS : 1 + pick(SCENE_UBOS - first);
      for (unsigned i = 0; i < count; i++)
         infos[i] = random_buffer(want[first + i]);
      writes[0].dstBinding = first;
      writes[0].descriptorCount = count;
      writes[0].pBufferInfo = infos;
      vk_.UpdateDescriptorSets(vk_.device, 1, writes, 0, nullptr);
      break;
   }
   case 2:
      for (unsigned b = 0; b < SCENE_UBOS; b++)
         infos[b] = random_buffer(want[b]);
      vk_.UpdateDescriptorSetWithTemplate(vk_.device, s_.ubo_sets[set], s_.ubo_template, infos);
      break;
   default: { /* copy, possibly to another binding and over several */
      const unsigned count = 1 + pick(SCENE_UBOS), from = pick(SCENE_SETS);
      const unsigned src = pick(SCENE_UBOS + 1 - count), dst = pick(SCENE_UBOS + 1 - count);
      if (from == set)
         break; /* the ranges could overlap */
      VkCopyDescriptorSet copy = {};
      copy.sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET;
      copy.srcSet = s_.ubo_sets[from];
      copy.srcBinding = src;
      copy.dstSet = s_.ubo_sets[set];
      copy.dstBinding = dst;
      copy.descriptorCount = count;
      vk_.UpdateDescriptorSets(vk_.device, 0, nullptr, 1, &copy);
      for (unsigned i = 0; i < count; i++)
         want[dst + i] = sets_[from][src + i];
      break;
   }
   }
}

/* Between command buffers, when no set is in use. */
void
Check::change_sets()
{
   for (unsigned n = pick(4); n; n--) {
      const unsigned set = pick(SCENE_SETS);
      const VkDescriptorPool pool = scene_ubo_set_pool(&s_, set);
      if (pool == s_.reset_pool) {
         NVK_HOST_VK(vk_.ResetDescriptorPool(vk_.device, pool, 0));
         for (unsigned i = 0; i < SCENE_RESET_SETS; i++) {
            scene_allocate_ubo_set(&s_, i);
            write_set(i, true);
         }
      } else if (pool == s_.free_pool && pick(2)) {
         NVK_HOST_VK(vk_.FreeDescriptorSets(vk_.device, pool, 1, &s_.ubo_sets[set]));
         scene_allocate_ubo_set(&s_, set);
         write_set(set, true);
      } else {
         write_set(set, false);
      }
   }
}

/* Something else takes the place of the pushed set or has another layout. */
void
Check::lose_pushed_ubos()
{
   for (auto &slot : pushed_)
      slot.valid = false;
}

/* Pushes all buffers, or about one in "skip", or only those which a command
 * of the private interface has to set again.
 */
static constexpr unsigned PUSH_LOST = ~0u;

unsigned
Check::push_ubos(VkPipelineLayout layout, unsigned bindings, unsigned skip)
{
   VkDescriptorBufferInfo infos[SCENE_MANY_UBOS];
   VkWriteDescriptorSet writes[SCENE_MANY_UBOS];
#ifdef NVK_TGD3D_BINDING_VERSION
   nvk_tgd3d_constant_buffer buffers[NVK_TGD3D_MAX_CONSTANT_BUFFERS];
#endif
   if (now_.mode != SCENE_UBO_DIRECT && !skip)
      lose_pushed_ubos();
   unsigned n = 0;
   for (unsigned b = 0; b < bindings; b++) {
      if (skip == PUSH_LOST) {
         if (pushed_[b].valid || !pushed_[b].ever) {
            now_.ubo[b] = pushed_[b].buffer;
            continue;
         }
      } else if (skip && pick(skip)) {
         continue;
      }
      if (now_.mode != SCENE_UBO_DIRECT) {
         infos[n] = random_buffer(now_.ubo[b]);
      } else if (!skip && !pushed_[b].ever && pick(2)) {
         /* tgd3d relies on constant buffers it never set to read as zeros */
         now_.ubo[b] = {};
         continue;
      } else {
         next_direct_buffer(b);
      }
      pushed_[b].ever = pushed_[b].valid = true;
      pushed_[b].buffer = now_.ubo[b];
      writes[n] = {};
      writes[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      writes[n].dstBinding = b;
      writes[n].descriptorCount = 1;
      writes[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      writes[n].pBufferInfo = &infos[n];
#ifdef NVK_TGD3D_BINDING_VERSION
      buffers[n] = {now_.ubo[b].address, now_.ubo[b].size, b};
#endif
      n++;
   }
   if (!n)
      return 0;
   if (now_.mode == SCENE_UBO_DIRECT) {
#ifdef NVK_TGD3D_BINDING_VERSION
      if (!pick(16)) { /* the slots which no shader reads as well */
         for (unsigned b = bindings; b < NVK_TGD3D_MAX_CONSTANT_BUFFERS; b++) {
            buffers[n++] = {constant(pick(SCENE_SETS) * SCENE_STEP), SCENE_STEP, b};
            if (b < SCENE_MANY_UBOS) {
               pushed_[b].ever = pushed_[b].valid = true;
               pushed_[b].buffer = {buffers[n - 1].address, SCENE_STEP};
            }
         }
      }
      /* They come in any order and in one call or two. */
      for (unsigned i = n - 1; i > 0; i--)
         std::swap(buffers[i], buffers[pick(i + 1)]);
      const unsigned first = n > 1 && pick(2) ? 1 + pick(n - 1) : n;
      vk_.binding.set_constant_buffers(cmd_, 0, first, buffers);
      if (first < n)
         vk_.binding.set_constant_buffers(cmd_, 0, n - first, buffers + first);
#endif
   } else {
      vk_.CmdPushDescriptorSetKHR(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, n, writes);
   }
   return n;
}

void
Check::bind_ubos()
{
   const VkPipelineLayout layout = programs_->layout(now_.mode).pipeline;
   if (now_.mode == SCENE_UBO_SET || now_.mode == SCENE_UBO_DYNAMIC)
      lose_pushed_ubos();
   switch (now_.mode) {
   case SCENE_UBO_SET: {
      const unsigned i = pick(SCENE_SETS);
      if (!bound_[i] && !pick(4))
         write_set(i, false);
      bound_[i] = true;
      vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &s_.ubo_sets[i], 0, nullptr);
      for (unsigned b = 0; b < SCENE_UBOS; b++)
         now_.ubo[b] = sets_[i][b];
      break;
   }
   case SCENE_UBO_DYNAMIC: {
      uint32_t offsets[SCENE_UBOS];
      for (unsigned b = 0; b < SCENE_UBOS; b++) {
         /* Often leave some offsets alone: that is what a driver can skip. */
         offsets[b] = pick(2) && now_.ubo[b].address ? now_.ubo[b].address - constant(0) : pick(SCENE_SETS) * SCENE_STEP;
         now_.ubo[b] = {constant(offsets[b]), SCENE_STEP};
      }
      vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &s_.dynamic_set,
                                SCENE_UBOS, offsets);
      break;
   }
   default:
      push_ubos(layout, SCENE_UBOS, 2);
      break;
   }
}

void
Check::bind_textures()
{
   if (now_.mode != SCENE_UBO_DIRECT) {
      const unsigned set = pick(SCENE_TEXTURES);
      vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, programs_->layout(now_.mode).pipeline, 1, 1,
                                &s_.texture_sets[set], 0, nullptr);
      now_.handles[0] = texture_handles_[set][0];
      now_.handles[1] = texture_handles_[set][1];
      return;
   }
#ifdef NVK_TGD3D_BINDING_VERSION
   const unsigned first = handles_known_ ? pick(SCENE_HANDLES) : 0;
   const unsigned count = handles_known_ ? 1 + pick(SCENE_HANDLES - first) : +SCENE_HANDLES;
   for (unsigned b = first; b < first + count; b++) {
      uint32_t handles[SCENE_HANDLES];
      scene_handles(&s_, pick(SCENE_TEXTURES), handles);
      direct_handles_[b] = pick(8) ? handles[b] : 0;
   }
   vk_.binding.set_handles(cmd_, first, count, direct_handles_ + first);
   handles_known_ = true;
#endif
   memcpy(now_.handles, direct_handles_, sizeof(now_.handles));
}

/* What EXTRA_SET has unless it is pushed: buffers with these indices, plus the
 * dynamic offsets if there are any */
static unsigned
extra_buffer(unsigned set, unsigned element)
{
   return 40 + set * EXTRA_UBOS + element;
}

void
Check::create_extra_sets()
{
   const VkDescriptorPoolSize sizes[] = {
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, SCENE_UBO_MODES * EXTRA_SETS * EXTRA_UBOS},
      {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, EXTRA_SETS * EXTRA_UBOS},
      {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, SCENE_UBO_MODES * EXTRA_SETS},
   };
   VkDescriptorPoolCreateInfo pool = {};
   pool.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
   pool.maxSets = SCENE_UBO_MODES * EXTRA_SETS;
   pool.poolSizeCount = 3;
   pool.pPoolSizes = sizes;
   NVK_HOST_VK(vk_.CreateDescriptorPool(vk_.device, &pool, nullptr, &extra_pool_));
   for (unsigned mode = 0; mode < s_.modes; mode++) {
      for (unsigned i = 0; i < EXTRA_SETS && mode != SCENE_UBO_SET; i++) {
         VkDescriptorSetAllocateInfo info = {};
         info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
         info.descriptorPool = extra_pool_;
         info.descriptorSetCount = 1;
         info.pSetLayouts = &programs_->layout(scene_ubo_mode(mode)).sets[EXTRA_SET];
         NVK_HOST_VK(vk_.AllocateDescriptorSets(vk_.device, &info, &extra_sets_[mode][i]));
         VkDescriptorBufferInfo buffers[EXTRA_UBOS];
         for (unsigned e = 0; e < EXTRA_UBOS; e++)
            buffers[e] = {s_.constants.handle, extra_buffer(i, e) * SCENE_STEP, SCENE_STEP};
         const VkDescriptorImageInfo image = extra_image(i);
         VkWriteDescriptorSet writes[2] = {};
         writes[0].sType = writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
         writes[0].dstSet = writes[1].dstSet = extra_sets_[mode][i];
         writes[0].descriptorCount = EXTRA_UBOS;
         writes[0].descriptorType = mode == SCENE_UBO_DYNAMIC ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC :
                                                                VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
         writes[0].pBufferInfo = buffers;
         writes[1].dstBinding = 1;
         writes[1].descriptorCount = 1;
         writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
         writes[1].pImageInfo = &image;
         vk_.UpdateDescriptorSets(vk_.device, 2, writes, 0, nullptr);
      }
   }
}

/* The first texture of the scene's set, whose handle is known */
VkDescriptorImageInfo
Check::extra_image(unsigned texture) const
{
   return {s_.samplers[texture & 1], s_.textures[texture].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
}

void
Check::bind_extra()
{
   const VkPipelineLayout layout = programs_->layout(now_.mode).pipeline;
   if (now_.mode != SCENE_UBO_SET) {
      const unsigned set = pick(EXTRA_SETS);
      uint32_t offsets[EXTRA_UBOS] = {};
      for (unsigned i = 0; i < EXTRA_UBOS; i++) {
         if (now_.mode == SCENE_UBO_DYNAMIC)
            offsets[i] = pick(3) * SCENE_STEP;
         now_.array[i] = {constant(extra_buffer(set, i) * SCENE_STEP + offsets[i]), SCENE_STEP};
      }
      vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, EXTRA_SET, 1,
                                &extra_sets_[now_.mode][set], now_.mode == SCENE_UBO_DYNAMIC ? EXTRA_UBOS : 0, offsets);
      now_.image = texture_handles_[set][0];
      return;
   }
   VkDescriptorBufferInfo buffers[EXTRA_UBOS];
   VkDescriptorImageInfo image;
   VkWriteDescriptorSet writes[EXTRA_UBOS + 1] = {};
   unsigned n = 0;
   for (unsigned i = 0; i < EXTRA_UBOS + 1; i++) {
      if (extra_known_ && pick(2))
         continue;
      VkWriteDescriptorSet &write = writes[n++];
      write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      write.descriptorCount = 1;
      if (i < EXTRA_UBOS) {
         buffers[i] = random_buffer(now_.array[i]);
         write.dstArrayElement = i;
         write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
         write.pBufferInfo = &buffers[i];
      } else {
         const unsigned texture = pick(SCENE_TEXTURES);
         image = extra_image(texture);
         now_.image = texture_handles_[texture][0];
         write.dstBinding = 1;
         write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
         write.pImageInfo = &image;
      }
   }
   if (n)
      vk_.CmdPushDescriptorSetKHR(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, EXTRA_SET, n, writes);
   extra_known_ = true;
}

/* Shader objects, NULL for stages which are not used.  In any order, not always
 * in a single call, and the compute shader may have to go along with them.
 */
void
Check::bind_stages(unsigned mask)
{
   constexpr unsigned COMPUTE = STAGES;
   unsigned order[STAGES + 1], n = 0;
   for (unsigned i = 0; i < STAGES; i++) {
      if (mask >> i & 1)
         order[n++] = i;
   }
   if (!pick(8)) {
      order[n++] = COMPUTE;
      dispatches_->unbind();
   }
   for (unsigned i = n; i > 1; i--) {
      const unsigned other = pick(i);
      std::swap(order[i - 1], order[other]);
   }

   for (unsigned first = 0; first < n;) {
      const unsigned count = pick(3) ? n - first : 1 + pick(n - first);
      VkShaderStageFlagBits stages[STAGES + 1];
      VkShaderEXT objects[STAGES + 1];
      bool any = false;
      for (unsigned i = 0; i < count; i++) {
         const unsigned stage = order[first + i];
         const StageShader *shader = stage == COMPUTE ? nullptr : now_.stages[stage];
         stages[i] = stage == COMPUTE ? VK_SHADER_STAGE_COMPUTE_BIT : stage_bits[stage];
         objects[i] = shader ? shader->object : VK_NULL_HANDLE;
         any |= shader != nullptr;
      }
      /* Leaving out the list means the same as nothing but NULL in it. */
      vk_.CmdBindShadersEXT(cmd_, count, stages, any || pick(2) ? objects : nullptr);
      first += count;
   }
   state_.bound(nullptr, now_.stages);
   state_.object_stages |= mask;
}

void
Check::bind_objects()
{
   const bool had_pipeline = now_.pipeline;
   now_.pipeline = nullptr;
   now_.stages = {};
   now_.stages[STAGE_VERTEX] = programs_->shader(now_.mode, STAGE_VERTEX, rng_);
   now_.stages[STAGE_FRAGMENT] = programs_->shader(now_.mode, STAGE_FRAGMENT, rng_);

   /* All shaders of a pipeline go when objects are bound, and stages don't
    * have to be mentioned once more to remain unused. */
   const unsigned all = (1 << STAGES) - 1;
   if (had_pipeline && state_.object_stages == all && pick(2))
      bind_stages(now_.stages[STAGE_FRAGMENT] ? 1 << STAGE_VERTEX | 1 << STAGE_FRAGMENT : 1 << STAGE_VERTEX);
   else
      bind_stages(all);
}

/* If there are any for the render pass */
bool
Check::bind_pipeline(const Pipeline *again)
{
   const PassKind kind = passes_->kind(*pass_);
   if (kind == PASS_OTHER || (again && again->kind != kind))
      return false;
   if (again) {
      now_.pipeline = again;
   } else {
      /* Like applications, mostly go back to one of a few. */
      const Pipeline *&recent = recent_pipelines_[now_.mode][kind][pick(3)];
      if (!recent || !pick(4))
         recent = programs_->pipeline(now_.mode, kind, rng_);
      now_.pipeline = recent;
   }
   now_.stages = now_.pipeline->stages;
   vk_.CmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, now_.pipeline->handle);
   state_.bound(now_.pipeline, now_.stages);
   return true;
}

/* Shaders and state stay as they are if they go with the pass, except for the
 * number of samples, which may have to wait for the first draw. */
void
Check::begin_pass(const RenderPass &pass, VkRenderingFlags flags)
{
   used_passes_.push_back(pass);
   pass_ = &used_passes_.back();
   passes++;
   /* Without attachments the count comes from the command buffer. */
   samples_ = pass.samples ? pass.samples : state_.samples() && pick(2) ? state_.samples() : 1u << pick(4);
   const unsigned when = pick(4);
   if (now_.pipeline && passes_->kind(pass) != now_.pipeline->kind && (pick(2) || !bind_pipeline()))
      bind_objects();
   if (when == 0 && state_.need_samples(samples_))
      state_.set_samples();
   passes_->begin(cmd_, pass, flags);
   if (when == 1 && state_.need_samples(samples_))
      state_.set_samples();
}

/* A few draws with a shader which has to read some of its uniform buffers
 * through descriptors in memory. */
void
Check::bind_many()
{
   const unsigned push = now_.mode != SCENE_UBO_SET;
   const scene_many &many = s_.many[push];
   if (now_.mode == SCENE_UBO_DYNAMIC)
      now_.mode = SCENE_UBO_PUSH;
   now_.many = true;
   now_.pipeline = nullptr;
   now_.stages = {};
   now_.stages[STAGE_VERTEX] = &many_[push][0];
   now_.stages[STAGE_FRAGMENT] = &many_[push][1];
   const unsigned all = (1 << STAGES) - 1;
   const bool last = pick(2); /* after what they read */
   if (!last)
      bind_stages(all);
   if (now_.mode == SCENE_UBO_SET) {
      if (!many_set_bound_) {
         VkDescriptorBufferInfo infos[SCENE_MANY_UBOS];
         for (unsigned b = 0; b < SCENE_MANY_UBOS; b++)
            infos[b] = random_buffer(many_set_[b]);
         VkWriteDescriptorSet write = {};
         write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
         write.dstSet = s_.many_set;
         write.descriptorCount = SCENE_MANY_UBOS;
         write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
         write.pBufferInfo = infos;
         vk_.UpdateDescriptorSets(vk_.device, 1, &write, 0, nullptr);
         many_set_bound_ = true;
      }
      vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, many.pipeline, 0, 1, &s_.many_set, 0, nullptr);
      lose_pushed_ubos();
      memcpy(now_.ubo, many_set_, sizeof(now_.ubo));
      if (last)
         bind_stages(all);
      draw();
   } else {
      /* Slots of the private interface keep their buffers when shaders which
       * read others get bound. */
      const bool keep = now_.mode == SCENE_UBO_DIRECT && !pick(3) &&
                        std::any_of(std::begin(pushed_), std::end(pushed_), [](auto &slot) { return slot.ever; });
      push_ubos(many.pipeline, SCENE_MANY_UBOS, keep ? PUSH_LOST : 0);
      if (last)
         bind_stages(all);
      draw();
      for (unsigned n = pick(4); n; n--) {
         if (private_ && !pick(4)) { /* another set takes the place in between */
            const unsigned i = pick(SCENE_SETS);
            vk_.CmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, programs_->layout(SCENE_UBO_SET).pipeline,
                                      0, 1, &s_.ubo_sets[i], 0, nullptr);
            bound_[i] = true;
            lose_pushed_ubos();
            push_ubos(many.pipeline, SCENE_MANY_UBOS, now_.mode == SCENE_UBO_DIRECT && pick(2) ? PUSH_LOST : 0);
         } else if (pass_fixed_ || pick(2)) {
            push_ubos(many.pipeline, SCENE_MANY_UBOS, 8);
         } else { /* the driver pushes descriptors for its own work as well */
            const RenderPass pass = *pass_;
            end_pass();
            work();
            begin_pass(pass);
         }
         draw();
      }
   }
   now_.many = false;
   bind_all();
}

/* The same pipeline as before, if there was one, or anything */
void
Check::bind_all(const Expected *before)
{
   const Pipeline *const again = before ? before->pipeline : nullptr;
   if (again) {
      now_.mode = before->mode;
   } else if (private_) {
      /* A tgd3d device has no dynamic buffers: handles use their place. */
      static const scene_ubo_mode modes[4] = {SCENE_UBO_DIRECT, SCENE_UBO_DIRECT, SCENE_UBO_PUSH, SCENE_UBO_SET};
      now_.mode = modes[pick(4)];
   } else {
      now_.mode = scene_ubo_mode(pick(SCENE_UBO_VULKAN_MODES));
   }
   for (auto &u : now_.ubo)
      u = {};
   const VkPipelineLayout layout = programs_->layout(now_.mode).pipeline;
   const auto bind_shaders = [&] {
      if ((!again && pick(state_.avoid_pipelines() ? 16 : 4)) || !bind_pipeline(again))
         bind_objects();
   };
   const bool last = pick(2); /* after what they read */
   if (!last)
      bind_shaders();
   if (now_.mode == SCENE_UBO_PUSH || now_.mode == SCENE_UBO_DIRECT) {
      push_ubos(layout, SCENE_UBOS, 0);
   } else {
      bind_ubos();
   }
   bind_textures();
   extra_known_ = false;
   bind_extra();
   for (unsigned i = 0; i < std::size(now_.push); i += 4) {
      const bool zeros = !pick(3); /* as in the driver's own copy when a command buffer starts */
      for (unsigned c = i; c < i + 4; c++)
         now_.push[c] = zeros ? 0 : pick(1000);
   }
   push_constants(0, std::size(now_.push));
   if (last)
      bind_shaders();
}

void
Check::push_constants(unsigned first, unsigned count)
{
   const VkPipelineLayout layout = programs_->layout(now_.mode).pipeline;
   if (pick(4)) {
      vk_.CmdPushConstants(cmd_, layout, push_stages, first * 4, count * 4, now_.push + first);
      return;
   }
   VkPushConstantsInfoKHR info = {};
   info.sType = VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO_KHR;
   info.layout = layout;
   info.stageFlags = push_stages;
   info.offset = first * 4;
   info.size = count * 4;
   info.pValues = now_.push + first;
   vk_.CmdPushConstants2KHR(cmd_, &info);
}

/* These bytes of the geometry buffer, or sometimes none */
void
Check::bind_indices(uint64_t offset, uint64_t size)
{
   static const VkIndexType types[] = {VK_INDEX_TYPE_UINT16, VK_INDEX_TYPE_UINT16, VK_INDEX_TYPE_UINT32,
                                       VK_INDEX_TYPE_UINT8_KHR};
   now_.index_type = types[pick(4)];
   if (!pick(6)) {
      vk_.CmdBindIndexBuffer2KHR(cmd_, VK_NULL_HANDLE, 0, 0, now_.index_type);
      now_.ib = now_.ib_size = 0;
      return;
   }
   if (pick(4)) {
      vk_.CmdBindIndexBuffer2KHR(cmd_, s_.geometry.handle, offset, size, now_.index_type);
   } else {
      vk_.CmdBindIndexBuffer(cmd_, s_.geometry.handle, offset, now_.index_type);
      size = s_.geometry.size - offset;
   }
   now_.ib = s_.geometry.address + offset;
   now_.ib_size = size;
}

void
Check::end_pass(bool suspend)
{
   vk_.CmdEndRendering(cmd_);
   if (!suspend)
      resolves_ += pass_->resolves();
}

/* The command buffer starts with nothing, or has nothing left from before it
 * executed another one. */
void
Check::forget_state()
{
   now_ = {};
   state_.begin(cmd_);
   dispatches_->begin(cmd_);
}

/* Everything a draw needs then */
void
Check::start_state(const Expected *before)
{
   now_ = {};
   for (auto &slot : pushed_)
      slot = {};
   handles_known_ = false;
   bind_all(before && pick(2) ? before : nullptr);
   state_.vertex_buffer(0, 65536);
   bind_indices(65536, 65536);
}

void
Check::begin()
{
   VkCommandBufferBeginInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
   info.flags = usage_;
   NVK_HOST_VK(vk_.BeginCommandBuffer(cmd_, &info));
   command_buffers++;
   forget_state();
   if (!pick(4))
      work();
   begin_pass(passes_->next());
   start_state();
}

VkCommandBuffer
Check::secondary()
{
   VkCommandBuffer inner;
   VkCommandBufferAllocateInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
   info.commandPool = s_.commands;
   info.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
   info.commandBufferCount = 1;
   NVK_HOST_VK(vk_.AllocateCommandBuffers(vk_.device, &info, &inner));
   secondaries_.push_back(inner);
   secondaries++;
   return inner;
}

/* Replaces the render pass with one which is recorded in a secondary command
 * buffer.  Neither of the two inherits any state from the other. */
void
Check::execute_secondary()
{
   VkCommandBuffer primary = cmd_, inner = secondary();
   const Expected before = now_;
   end_pass();
   used_passes_.push_back(passes_->next());
   pass_ = &used_passes_.back();
   passes++;
   samples_ = pass_->samples ? pass_->samples : 1u << pick(4);

   cmd_ = inner;
   in_secondary_ = pass_fixed_ = true;
   passes_->begin_secondary(cmd_, *pass_, samples_);
   forget_state();
   start_state(&before);
   for (unsigned i = 1 + pick(8); i; i--) {
      for (unsigned n = pick(3); n; n--)
         step();
      draw();
   }
   NVK_HOST_VK(vk_.EndCommandBuffer(cmd_));
   in_secondary_ = pass_fixed_ = false;
   cmd_ = primary;

   passes_->begin(cmd_, *pass_, VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT);
   vk_.CmdExecuteCommands(cmd_, 1, &inner);
   end_pass();
   forget_state();
   begin_pass(passes_->next());
   start_state(&before);
}

/* The same with a secondary command buffer which has render passes itself */
void
Check::execute_whole_passes()
{
   VkCommandBuffer primary = cmd_, inner = secondary();
   const Expected before = now_;
   end_pass();

   cmd_ = inner;
   in_secondary_ = true;
   VkCommandBufferInheritanceInfo inheritance = {};
   inheritance.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
   VkCommandBufferBeginInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
   info.flags = usage_;
   info.pInheritanceInfo = &inheritance;
   NVK_HOST_VK(vk_.BeginCommandBuffer(cmd_, &info));
   forget_state();
   begin_pass(passes_->next());
   start_state(&before);
   for (unsigned i = 1 + pick(16); i; i--) {
      for (unsigned n = pick(4); n; n--)
         step();
      draw();
   }
   end_pass();
   NVK_HOST_VK(vk_.EndCommandBuffer(cmd_));
   in_secondary_ = false;
   cmd_ = primary;

   vk_.CmdExecuteCommands(cmd_, 1, &inner);
   forget_state();
   begin_pass(passes_->next());
   start_state(&before);
}

/* One render pass in two parts */
void
Check::suspend_and_resume()
{
   end_pass();
   begin_pass(passes_->next(), VK_RENDERING_SUSPENDING_BIT);
   pass_fixed_ = true;
   for (unsigned i = pick(4); i; i--) {
      step();
      draw();
   }
   pass_fixed_ = false;
   end_pass(true);
   passes_->begin(cmd_, *pass_, VK_RENDERING_RESUMING_BIT);
}

/* A render pass whose draws go to two layers.  Shader objects can't. */
void
Check::draw_views()
{
   end_pass();
   begin_pass(passes_->multiview());
   bind_pipeline();
   for (unsigned i = pick(4); i; i--) {
      if (!pick(3))
         bind_pipeline();
      bind_ubos();
      bind_textures();
      draw();
   }
   end_pass();
   begin_pass(passes_->next());
   draw();
}

/* What render passes without a draw have changed shows in a later one, best of
 * all in one which has no attachments of its own. */
void
Check::draw_nothing()
{
   for (unsigned i = 1 + pick(3); i; i--) {
      end_pass();
      begin_pass(passes_->next());
   }
   if (pick(2)) {
      end_pass();
      begin_pass(passes_->no_attachments());
   }
}

void
Check::draw()
{
   state_.match_lines();
   if (state_.need_samples(samples_))
      state_.set_samples();
   now_.vb = state_.vb;
   now_.vb_size = state_.vb_size;
   now_.vb_stride = state_.vb_stride;
   ExpectedDraw d = {now_, pass_, samples_, in_secondary_, pick(3) != 0, pick(4), 3 + 3 * pick(8), pick(4) ? 1u : 2u, 0, pick(4) ? 0u : 5u};
   if (d.indexed) {
      d.vertex_offset = pick(4) ? 0 : 7;
      vk_.CmdDrawIndexed(cmd_, d.count, d.instances, d.first, d.vertex_offset, d.first_instance);
   } else {
      vk_.CmdDraw(cmd_, d.count, d.instances, d.first, d.first_instance);
   }
   d.state.needs = needs_;
   needs_ = {};
   expected_.push_back(d);
}

/* Dispatches and transfers, outside of a render pass */
void
Check::work()
{
   if (!pick(4))
      dispatches_->begin_query();
   for (unsigned n = 1 + pick(10); n; n--) {
      while (!pick(3))
         dispatches_->change();
      if (!pick(3)) {
         log("record: %s\n", transfers_->record(cmd_).c_str());
         continue;
      }
      expected_dispatches_.push_back({dispatches_->dispatch(), needs_});
      needs_ = {};
   }
   dispatches_->end_query();
}

/* One or more barriers in one command, each for one or more things which can
 * happen before and after it */
void
Check::barrier()
{
   const auto side = [this](const BarrierScope *table, size_t entries, VkPipelineStageFlags2 &stages,
                            VkAccessFlags2 &access) {
      uint32_t needs = 0;
      for (unsigned n = pick(2) ? 1 : 1 + pick(3); n; n--) {
         const BarrierScope &scope = table[pick(entries)];
         stages |= scope.stages;
         access |= scope.access;
         needs |= scope.needs;
      }
      return needs;
   };
   const auto scopes = [&](auto &b) {
      const uint32_t before = side(before_barriers, std::size(before_barriers), b.srcStageMask, b.srcAccessMask);
      const uint32_t needs = before | side(after_barriers, std::size(after_barriers), b.dstStageMask, b.dstAccessMask);
      needs_.any |= needs;
      if (before & NEED_WAIT)
         needs_.after_wait |= needs;
   };
   const auto queues = [&](auto &b) {
      b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      const unsigned foreign = pick(8); /* something outside of Vulkan gives or takes it */
      if (foreign >= 2)
         return;
      b.srcQueueFamilyIndex = foreign ? VK_QUEUE_FAMILY_FOREIGN_EXT : 0;
      b.dstQueueFamilyIndex = foreign ? 0 : VK_QUEUE_FAMILY_FOREIGN_EXT;
      needs_.any |= NEED_FRONT_END;
   };

   VkMemoryBarrier2 memory[2] = {};
   VkBufferMemoryBarrier2 buffers[2] = {};
   VkImageMemoryBarrier2 images[2] = {};
   VkDependencyInfo dep = {};
   dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
   dep.pMemoryBarriers = memory;
   dep.pBufferMemoryBarriers = buffers;
   dep.pImageMemoryBarriers = images;
   for (unsigned n = pick(2) ? 1 : 1 + pick(4); n; n--) {
      switch (pick(4)) {
      case 0: case 1:
         if (dep.memoryBarrierCount == std::size(memory))
            break;
         memory[dep.memoryBarrierCount].sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
         scopes(memory[dep.memoryBarrierCount++]);
         break;
      case 2: {
         if (dep.bufferMemoryBarrierCount == std::size(buffers))
            break;
         VkBufferMemoryBarrier2 &b = buffers[dep.bufferMemoryBarrierCount++];
         b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
         b.buffer = pick(2) ? s_.storage.handle : s_.constants.handle;
         b.size = VK_WHOLE_SIZE;
         scopes(b);
         queues(b);
         break;
      }
      case 3: {
         if (dep.imageMemoryBarrierCount == std::size(images))
            break;
         const auto &all = passes_->images();
         const PassImage &image = *std::next(all.begin(), pick(all.size()));
         VkImageMemoryBarrier2 &b = images[dep.imageMemoryBarrierCount++];
         b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
         b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
         b.image = image.handle;
         b.subresourceRange = {image.aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
         scopes(b);
         queues(b);
         break;
      }
      }
   }
   vk_.CmdPipelineBarrier2(cmd_, &dep);
   barriers++;
}

void
Check::step()
{
   unsigned op = pick(36);
   if ((pass_fixed_ && (op == 23 || op == 24 || (op >= 28 && op < 32))) || (in_secondary_ && op == 28))
      op = 0;
   switch (op) {
   case 0: case 1: case 2: case 3: bind_ubos(); break;
   case 4: bind_textures(); break;
   case 5: bind_extra(); break;
   case 6: state_.vertex_buffer(pick(3) * 256, 32768); break; /* same or different */
   case 7: bind_indices(65536 + pick(3) * 256, 32768); break;
   case 8: case 9: /* another shader for one stage, or all of them */
      if (now_.pipeline) {
         bind_pipeline();
      } else {
         const unsigned stage = op == 8 ? STAGE_VERTEX : STAGE_FRAGMENT;
         const StageShader *shader = programs_->shader(now_.mode, stage, rng_);
         /* Keep the same Xfb stage order as in the pipeline generator. */
         if (stage == STAGE_VERTEX && (shader->flags & WRITES_XFB) &&
             (now_.stages[STAGE_CONTROL] || now_.stages[STAGE_GEOMETRY]))
            break;
         now_.stages[stage] = shader;
         bind_stages(1 << stage);
      }
      break;
   case 10: bind_all(); break;
   case 11:
      if (!state_.avoid_pipelines() || !pick(8))
         bind_pipeline();
      break;
   case 12:
      if (now_.pipeline)
         bind_objects();
      break;
   case 13: {
      const unsigned first = pick(2) ? 0 : pick(16), count = pick(2) ? std::min(4u, 16 - first) : 1 + pick(16 - first);
      for (unsigned i = first; i < first + count; i++)
         now_.push[i] = pick(3);
      push_constants(first, count);
      break;
   }
   case 14: case 15: case 16: case 17: case 18: case 19: case 20: case 21:
      for (unsigned n = 1 + pick(4); n; n--)
         state_.change();
      break;
   case 22: /* tessellation and geometry shaders come and go */
      if (now_.pipeline || (now_.stages[STAGE_VERTEX]->flags & WRITES_XFB))
         break;
      if (pick(2)) {
         const bool on = !now_.stages[STAGE_CONTROL];
         for (unsigned i : {STAGE_CONTROL, STAGE_EVALUATION})
            now_.stages[i] = on ? programs_->shader(now_.mode, i, rng_) : nullptr;
         bind_stages(1 << STAGE_CONTROL | 1 << STAGE_EVALUATION);
      } else {
         now_.stages[STAGE_GEOMETRY] = now_.stages[STAGE_GEOMETRY] ? nullptr :
                                       programs_->shader(now_.mode, STAGE_GEOMETRY, rng_);
         bind_stages(1 << STAGE_GEOMETRY);
      }
      break;
   case 23:
      end_pass();
      if (pick(2))
         work();
      begin_pass(passes_->next());
      break;
   case 24:
      end_pass();
      for (unsigned n = 1 + pick(3); n; n--) {
         barrier();
         if (!pick(3))
            work();
      }
      begin_pass(pick(2) ? passes_->next() : RenderPass(*pass_));
      break;
   case 25: {
      VkClearAttachment clears[2] = {};
      unsigned n = 0;
      const unsigned slot = pick(2) ? 0 : pick(8);
      if (slot < pass_->colors && pass_->color[slot].view) {
         clears[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
         clears[n].colorAttachment = slot;
         clears[n++].clearValue.color.float32[0] = pick(3) / 2.0f;
      }
      if ((pass_->depth.view || pass_->stencil.view) && (!n || !pick(4))) {
         clears[n].aspectMask = (pass_->depth.view ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                                (pass_->stencil.view ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
         clears[n].clearValue.depthStencil.depth = pick(3) / 2.0f;
         clears[n++].clearValue.depthStencil.stencil = pick(3);
      }
      if (!n)
         break;
      VkClearRect rect = {pass_->area, 0, 1};
      rect.rect.extent.width = std::min(rect.rect.extent.width, 64u + 64u * pick(2));
      rect.rect.extent.height = std::min(rect.rect.extent.height, 64u);
      if (!pass_->view_mask) {
         rect.baseArrayLayer = pick(pass_->layers);
         rect.layerCount = 1 + pick(pass_->layers - rect.baseArrayLayer);
      }
      vk_.CmdClearAttachments(cmd_, n, clears, 1, &rect);
      break;
   }
   case 27:
      if (!pick(4))
         bind_many();
      break;
   case 28:
      if (!pick(4))
         pick(3) ? execute_secondary() : execute_whole_passes();
      break;
   case 29:
      if (!pick(3))
         suspend_and_resume();
      break;
   case 30:
      if (!pick(3))
         draw_views();
      break;
   case 31:
      if (!pick(3))
         draw_nothing();
      break;
   case 32: case 33: dispatches_->change(); break;
   default: /* the same again */
      if (now_.pipeline)
         vk_.CmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, now_.pipeline->handle);
      else
         bind_stages(1 + pick((1 << STAGES) - 1));
#ifdef NVK_TGD3D_BINDING_VERSION
      if (now_.mode == SCENE_UBO_DIRECT)
         vk_.binding.set_handles(cmd_, 0, SCENE_HANDLES, now_.handles);
#endif
      break;
   }
}

/* With one or more batches in one call */
void
Check::submit(const VkCommandBuffer *cmds, unsigned count)
{
   std::vector<VkCommandBufferSubmitInfo> infos(count);
   std::vector<VkSubmitInfo2> batches;
   for (unsigned i = 0; i < count; i++) {
      infos[i].sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
      infos[i].commandBuffer = cmds[i];
      if (!i || !pick(3)) {
         batches.push_back({});
         batches.back().sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
         batches.back().pCommandBufferInfos = &infos[i];
      }
      batches.back().commandBufferInfoCount++;
   }
   submission_goes_on_ = false;
   running_.clear();
   cached_.clear();
   NVK_HOST_VK(vk_.QueueSubmit2(vk_.queue, batches.size(), batches.data(), VK_NULL_HANDLE));
   NVK_HOST_VK(vk_.DeviceWaitIdle(vk_.device));
   if (failed())
      return;
   for (const std::string &wrong : {transfers_->check(), dispatches_->check_queries()}) {
      if (!wrong.empty())
         error("%s", wrong.c_str());
   }
}

/* One cold and one cached copy/fill. The primary counts the application's
 * non-empty compute dispatch in each secondary, never the two internal ones.
 */
void
Check::transfer_queries()
{
   VkCommandBuffer primary = nvk_host_command_buffer(&vk_, s_.commands);
   nvk_host_begin(&vk_, primary);
   const auto &src = transfers_->buffer(0);
   const auto &dst = transfers_->buffer(1);
   constexpr uint32_t pattern = 0xbabecafe;
   memset(src.map, 0x3c, 32);
   memset(dst.map, 0, 64);
   rng_.seed(1);
   for (unsigned i = 0; i < 2; i++) {
      dispatches_->begin(primary);
      dispatches_->begin_query();

      VkCommandBuffer inner = secondary();
      VkCommandBufferInheritanceInfo inheritance = {};
      inheritance.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
      inheritance.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
      VkCommandBufferBeginInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
      info.pInheritanceInfo = &inheritance;
      NVK_HOST_VK(vk_.BeginCommandBuffer(inner, &info));
      const VkBufferCopy region = {16 * i, 32 * i, 16};
      vk_.CmdCopyBuffer(inner, src.handle, dst.handle, 1, &region);
      vk_.CmdFillBuffer(inner, dst.handle, 32 * i + 16, 16, pattern);
      dispatches_->begin(inner);
      expected_dispatches_.push_back({dispatches_->dispatch(true), {}});
      NVK_HOST_VK(vk_.EndCommandBuffer(inner));
      vk_.CmdExecuteCommands(primary, 1, &inner);
      dispatches_->begin(primary);
      dispatches_->end_query();
   }
   NVK_HOST_VK(vk_.EndCommandBuffer(primary));
   submission_goes_on_ = false;
   nvk_host_submit(&vk_, primary);
   NVK_HOST_VK(vk_.DeviceWaitIdle(vk_.device));
   if (!failed()) {
      const std::string wrong = dispatches_->check_queries();
      if (!wrong.empty())
         error("inherited compute statistics: %s", wrong.c_str());
      if (next_dispatch_ != 2 || internal_dispatches != 4)
         error("expected two application and four transfer dispatches");
      for (unsigned i = 0; i < 16; ++i) {
         const uint32_t expected = i & 4 ? pattern : 0x3c3c3c3c;
         if (static_cast<const uint32_t *>(dst.map)[i] != expected)
            error("transfer result differs at word %u", i);
      }
   }
   vk_.FreeCommandBuffers(vk_.device, s_.commands, 1, &primary);
   vk_.FreeCommandBuffers(vk_.device, s_.commands, secondaries_.size(), secondaries_.data());
   secondaries_.clear();
}

void
Check::run(unsigned seed, unsigned ops, bool use_private)
{
   rng_.seed(seed);
   passes_->restart();
   private_ = use_private;
   log("== seed %u\n", seed);
   VkCommandBuffer primaries[4];
   for (VkCommandBuffer &cmd : primaries)
      cmd = nvk_host_command_buffer(&vk_, s_.commands);
   for (unsigned done = 0; done < ops && !failed();) {
      expected_.clear();
      expected_dispatches_.clear();
      used_passes_.clear();
      next_expected_ = next_dispatch_ = 0;
      views_seen_ = 0;
      resolves_ = 0;
      needs_ = seen_ = {};
      memset(bound_, 0, sizeof(bound_));
      many_set_bound_ = false;
      change_sets();
      dispatches_->restart();
      transfers_->restart();

      /* Often one long command buffer, sometimes several which go together,
       * and what has been recorded can be submitted more than once. */
      const unsigned count = pick(3) ? 1 : 2 + pick(std::size(primaries) - 1);
      const bool twice = !pick(6);
      usage_ = twice ? 0 : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      for (unsigned c = 0; c < count; c++) {
         cmd_ = primaries[c];
         begin();
         const unsigned length = 1 + pick(count > 1 ? 50 : 400);
         for (unsigned i = 0; i < length && done < ops; i++, done++) {
            for (unsigned n = pick(4); n; n--)
               step();
            draw();
         }
         end_pass();
         if (!pick(4))
            work();
         NVK_HOST_VK(vk_.EndCommandBuffer(cmd_));
      }
      /* Check each execution before resetting the cursors for a replay. */
      for (unsigned pass = 0; pass < (twice ? 2u : 1u) && !failed(); pass++) {
         if (pass) {
            log("again\n");
            next_expected_ = next_dispatch_ = 0;
         }
         const uint64_t internal = internal_draws;
         const uint64_t before = resolve_draws_;
         submit(primaries, count);
         if (!failed() && next_expected_ != expected_.size())
            error("%zu of %zu draws reached the hardware", next_expected_, expected_.size());
         if (!failed() && next_dispatch_ != expected_dispatches_.size())
            error("%zu of %zu dispatches reached the hardware", next_dispatch_, expected_dispatches_.size());
         const uint64_t observed = resolve_draws_ - before;
         const unsigned required = resolves_ + transfers_->resolves;
         if (!failed() && (observed < required || (!required && observed)))
            error("submission %u: %" PRIu64 " resolve draws for %u resolves", pass + 1, observed, required);
         if (!failed() && !transfers_->draws && !required && internal_draws != internal)
            error("submission %u: unexpected internal draws", pass + 1);
      }
      if (!secondaries_.empty())
         vk_.FreeCommandBuffers(vk_.device, s_.commands, secondaries_.size(), secondaries_.data());
      secondaries_.clear();
   }
   vk_.FreeCommandBuffers(vk_.device, s_.commands, std::size(primaries), primaries);
}

}

/* What both accounts of a shader say about instructions whose reads are known,
 * and that no difference between two of them goes unnoticed. */
static bool
root_read_examples()
{
   const auto ldc = [](uint64_t type, uint64_t offset, uint64_t buffer = 0, uint64_t reg = 0xff) {
      return UINT64_C(0xef90) << 48 | type << 48 | buffer << 36 | offset << 20 | reg << 8 | 1;
   };
   const auto operand = [](uint64_t op, uint64_t offset, uint64_t buffer = 0, uint64_t from = 2) {
      return op << 48 | buffer << 34 | offset / 4 << 20 | from << 10 | 1;
   };
   const uint32_t part = nvk_probe_root_dynamic_buffer(0, 0), rest = nvk_probe_root_part_end(part) - part;
   char indirect[80];
   snprintf(indirect, sizeof(indirect), "r1 = ldc.b32 c[0x0][r2+0x%x] // delay=1\n", part);
   const struct { std::string listing; uint64_t code; std::vector<RootRead> reads; } examples[] = {
      {"r1 = ldc.u8 c[0x0][+0x3] // delay=1\n", ldc(0, 3), {{3, 1}}},
      {"r1 = ldc.i8 c[0x0][+0x1d] // delay=1\n", ldc(1, 0x1d), {{0x1d, 1}}},
      {"r1 = ldc.u16 c[0x0][+0x16] // delay=1\n", ldc(2, 0x16), {{0x16, 2}}},
      {"@p0 r1 = ldc.i16 c[0x0][+0x2] // delay=1\n", ldc(3, 2), {{2, 2}}},
      {"r1 = ldc.b32 c[0x0][+0x44] // delay=1\n", ldc(4, 0x44), {{0x44, 4}}},
      {"r1..3 = ldc.b64 c[0x0][+0x38] // delay=1\n", ldc(5, 0x38), {{0x38, 8}}},
      {"r1..5 = ldc.b128 c[0x0][+0x40] // delay=1\n", ldc(6, 0x40), {{0x40, 16}}},
      {"r1 = ldc.il.u8 c[0x0][+0x5] // delay=1\n", ldc(0, 5) | UINT64_C(1) << 44, {{5, 1}}},
      {indirect, ldc(4, part, 0, 2), {{part, rest}}},
      {"r1 = ldc.b32 c[0x3][+0x44] // delay=1\n", ldc(4, 0x44, 3), {}},
      {"r1 = fadd r2 c[0x0][0x24] // delay=1\n", operand(0x4c58, 0x24), {{0x24, 4}}},
      {"r1 = ffma r2 r3 c[0x0][0x28] // delay=1\n", operand(0x5180, 0x28), {{0x28, 4}}},
      {"r1 = fadd r2 c[0x2][0x24] // delay=1\n", operand(0x4c58, 0x24, 2), {}},
      {"r1..3 = dadd.rz r2..4 -c[0x0][0x28] // delay=1\n", operand(0x4c71, 0x28), {{0x28, 8}}},
      {"r1..3 = dfma r2..4 r4..6 c[0x0][0x30] // delay=1\n", operand(0x5370, 0x30), {{0x30, 8}}},
      {"p0 = dsetp.lt r2..4 c[0x0][0x30] // delay=1\n", operand(0x4b81, 0x30), {{0x30, 8}}},
      {"r1 = f2f.f32.f64.re c[0x0][0x30] // delay=1\n", operand(0x4ca8, 0x30, 0, 3), {{0x30, 8}}},
      {"r1..3 = f2f.f64.f32.re c[0x0][0x34] // delay=1\n", operand(0x4ca8, 0x34), {{0x34, 4}}},
      {"r1 = i2f.f32.u64.re c[0x0][0x30] // delay=1\n", operand(0x4cb8, 0x30, 0, 3), {{0x30, 8}}},
      {"r1 = i2f.f32.u8.re c[0x0][0x30] // delay=1\n", operand(0x4cb8, 0x30, 0, 0), {{0x30, 4}}},
      {"r1 = iadd2 r2 r3 // delay=1\n", UINT64_C(0x5c10) << 48, {}},
   };
   std::string text;
   std::vector<uint64_t> words;
   std::vector<RootRead> all;
   for (const auto &e : examples) {
      const uint64_t code[4] = {ldc(4, 0) /* as a schedule it reads nothing */, e.code};
      if (root_reads_of_listing(e.listing.c_str()) != e.reads || root_reads_of_code(code, sizeof(code)) != e.reads) {
         printf("FAIL: wrong reads of %s", e.listing.c_str());
         return false;
      }
      text += e.listing;
      words.insert(words.end(), code, code + 4);
      all.insert(all.end(), e.reads.begin(), e.reads.end());
   }
   const std::vector<RootRead> listing = root_reads_of_listing(text.c_str()), code = root_reads_of_code(words.data(), words.size() * 8);
   const std::vector<RootRead> a{{16, 4}}, ab{{16, 4}, {20, 4}}, aa{{16, 4}, {16, 4}}, aab{{16, 4}, {16, 4}, {20, 4}},
                               abb{{20, 4}, {16, 4}, {20, 4}}, ba{{20, 4}, {16, 4}}, narrow{{16, 1}}, moved{{17, 1}};
   const struct { const std::vector<RootRead> &one, &other; bool same; } pairs[] = {
      {listing, code, true}, {all, code, true}, {ab, ba, true}, {{}, {}, true}, {ab, aa, false}, {aab, abb, false}, {ab, aab, false},
      {ab, a, false}, {a, {}, false}, {a, narrow, false}, {narrow, moved, false}};
   for (const auto &p : pairs) {
      if (root_reads_differ(p.one, p.other).empty() != p.same || root_reads_differ(p.other, p.one).empty() != p.same) {
         printf("FAIL: pair %zu of reads\n", size_t(&p - pairs));
         return false;
      }
   }
   return true;
}

/* A shader without any texture or sampler is no reason to look away. */
static bool
handle_examples()
{
   using Reads = std::vector<RootRead>;
   const uint32_t begin = nvk_probe_root_dynamic_buffer(0, 0), end = nvk_probe_root_part_end(begin);
   const uint32_t a = begin + 16, vertex = nvk_probe_root_base_vertex();
   const Reads none, other{{vertex, 4}, {begin - 4, 4}, {end, 4}}, one{{a, 4}}, byte{{a + 3, 1}}, two{{a, 4}, {a + 4, 4}}, pair{{a, 8}},
               all{{begin, end - begin}}, last{{end - 4, 4}}, across{{begin - 4, 8}};
   std::vector<uint32_t> every;
   for (uint32_t at = begin; at < end; at += 4)
      every.push_back(at);
   /* `foreign` ones have no listing: there the second one is what is read. */
   const struct { const char *what; const Reads *listing, *code; bool foreign; std::vector<uint32_t> handles; bool right; } examples[] = {
      {"no slot, no read", &none, &none, false, {}, true},
      {"no slot, no read, foreign", nullptr, &none, true, {}, true},
      {"no slot, reads of other parts", &other, &other, false, {}, true},
      {"no slot, reads of other parts, foreign", nullptr, &other, true, {}, true},
      {"no slot, no listing", nullptr, &none, false, {}, false},
      {"no slot, no code", &none, nullptr, false, {}, false},
      {"no slot, neither", nullptr, nullptr, false, {}, false},
      {"no slot, no code, foreign", nullptr, nullptr, true, {}, false},
      {"no slot, a handle", &one, &one, false, {}, false},
      {"no slot, a handle, foreign", nullptr, &one, true, {}, false},
      {"no slot, a part of a handle", &byte, &byte, false, {}, false},
      {"no slot, a part of a handle, foreign", nullptr, &byte, true, {}, false},
      {"no slot, the last handle, foreign", nullptr, &last, true, {}, false},
      {"no slot, the first handle and the word before, foreign", nullptr, &across, true, {}, false},
      {"no slot, a handle which only the code has", &none, &one, false, {}, false},
      {"no slot, a handle which only the listing has", &one, &none, false, {}, false},
      {"its slot", &one, &one, false, {a}, true},
      {"its slot, foreign", nullptr, &one, true, {a}, true},
      {"a part of its slot", &byte, &byte, false, {a}, true},
      {"a slot which is not read", &none, &none, false, {a}, true},
      {"both slots at once, foreign", nullptr, &pair, true, {a, a + 4}, true},
      {"any slot, foreign", nullptr, &all, true, every, true},
      {"another slot", &one, &one, false, {a + 4}, false},
      {"another slot, foreign", nullptr, &one, true, {a - 4}, false},
      {"a slot and the next one", &two, &two, false, {a}, false},
      {"a slot and the next one, foreign", nullptr, &two, true, {a}, false},
      {"a slot and the next one at once, foreign", nullptr, &pair, true, {a}, false},
      {"a slot, read twice at once by the code", &two, &pair, false, {a, a + 4}, false},
   };
   for (const auto &e : examples) {
      if (root_handles_wrong(e.listing, e.code, e.foreign, begin, end, e.handles).empty() != e.right) {
         printf("FAIL: handles, %s\n", e.what);
         return false;
      }
   }
   /* Without direct bindings the same words are for dynamic buffers. */
   if (!root_handles_wrong(&one, &one, false, begin, begin, {}).empty() ||
       !root_handles_wrong(nullptr, &one, true, begin, begin, {}).empty() ||
       root_handles_wrong(&none, &one, false, begin, begin, {}).empty() ||
       root_handles_wrong(nullptr, nullptr, true, begin, begin, {}).empty()) {
      printf("FAIL: handles where there are none\n");
      return false;
   }
   return true;
}

static int
run_checks(int argc, char **argv)
{
   if (!root_read_examples() || !handle_examples())
      return 1;
   if (argc < 4 || argc > 7) {
      fprintf(stderr, "usage: %s <driver> <spirv-dir> <log> [seeds] [draws] [bind:N|constant:N|state:N]\n"
                      "       %s <driver> <spirv-dir> <log> --transfer-queries\n", argv[0], argv[0]);
      return 2;
   }
   const bool transfer = argc == 5 && !strcmp(argv[4], "--transfer-queries");
   const unsigned seeds = transfer ? 0 : host_count(argc, argv, 4, 20);
   const unsigned draws = host_count(argc, argv, 5, 2000);
   StreamFault fault;
   if (argc > 6 && !fault.parse(argv[6])) {
      fprintf(stderr, "unknown fault %s\n", argv[6]);
      return 2;
   }
   Check check(argv[1], argv[2], argv[3], fault);
   if (transfer) {
      check.transfer_queries();
      if (check.failed()) {
         printf("FAIL: %s\n", check.message().c_str());
         return 1;
      }
      printf("PASS: inherited compute statistics with cold and cached transfers\n");
      return 0;
   }
   for (unsigned seed = 0; seed < seeds && !check.failed(); seed++)
      check.run(seed + 1, draws, false);
   const auto report = [&](const char *what) {
      const StreamCounters &c = check.counters();
      printf("%s: draws %" PRIu64 ", dispatches %" PRIu64 ", clears %" PRIu64 ", submissions %" PRIu64 ", words %" PRIu64
             ", constant-buffer binds %" PRIu64 ", validated %" PRIu64 " bytes\n", what, c.draws, c.dispatches, c.clears,
             c.submissions, c.words, c.cbuf_binds, c.validated_bytes);
   };
   report("Vulkan");
   if (check.has_private() && !check.failed()) {
      check.open_log(std::string(argv[3]) + ".private");
      for (unsigned seed = 1; seed <= seeds - seeds / 2 && !check.failed(); seed++)
         check.run(1000 + seed, draws, true);
      report("with the private interface");
   }
   printf("uniform buffers checked %" PRIu64 ", read through hardware slots %" PRIu64 ", root table reads in listings %"
          PRIu64 ", set updates %" PRIu64 "\n",
          check.checked_ubos, check.promoted_ubos, check.checked_root_reads, check.set_updates);
   printf("read from sets in hardware slots %" PRIu64 ", through set addresses %" PRIu64 ", from dynamic buffers in the "
          "root table %" PRIu64 ", with the start of the set's %" PRIu64 "\n", check.bindings().set_slots,
          check.bindings().set_addresses, check.bindings().dynamic_buffers, check.bindings().dynamic_starts);
   printf("render passes %" PRIu64 ", internal draws %" PRIu64 ", barriers %" PRIu64 ", command buffers %" PRIu64
          " and secondary ones %" PRIu64 "\n",
          check.passes, check.internal_draws, check.barriers, check.command_buffers, check.secondaries);
   printf("direct dispatches %" PRIu64 ", indirect %" PRIu64 ", counted queries %" PRIu64 ", transfers %" PRIu64
          ", internal dispatches %" PRIu64 "\n",
          check.dispatches().direct, check.dispatches().indirect, check.dispatches().queries, check.transfers(),
          check.internal_dispatches);
   printf("counted queries including indirect dispatches: %" PRIu64 "\n",
          check.dispatches().indirect_queries);
   printf("fault points: bind %" PRIu64 ", constant %" PRIu64 ", state %" PRIu64 "\n",
          check.fault_points()[StreamFault::BIND], check.fault_points()[StreamFault::CONSTANT],
          check.fault_points()[StreamFault::STATE]);
   if (!check.lost().empty())
      printf("lost: %s\n", check.lost().c_str());
   if (check.failed()) {
      printf("FAIL: %s\n", check.message().c_str());
      return 1;
   }
   return 0;
}

int
main(int argc, char **argv)
{
   /* Destroy Check first. Closing the device can report outstanding work
    * or leaked allocations to the Windows kernel model.
    */
   const int result = run_checks(argc, argv);
   if (result != 0)
      return result;

   const uint32_t failures = nvk_stream_failures();
   if (failures) {
      printf("FAIL: %u shim failures\n", failures);
      return 1;
   }
   if (nvk_host_allocations()) {
      printf("FAIL: %" PRId64 " blocks of host memory are left\n", nvk_host_allocations());
      return 1;
   }
   printf("PASS\n");
   return 0;
}
