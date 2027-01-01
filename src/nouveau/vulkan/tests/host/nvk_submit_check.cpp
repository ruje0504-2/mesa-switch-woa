/* SPDX-License-Identifier: MIT
 *
 * What a queue submission does to the kernel on Windows.  The driver is the
 * one which ships, kmt_model.c stands in for D3DKMT and for the contexts which
 * the D3D runtime lends to tgd3d.
 *
 *  - Exactly the recorded commands arrive, in their order and not before what
 *    they wait for, and the KMD's own code admits them.
 *  - They don't take more submissions than necessary.
 *  - Indirect calls also read what they need from memory which tgd3d has
 *    mapped by itself, but only as long as the driver knows about it.
 *  - What tgd3d submits to the driver's queue by itself arrives in its place
 *    among the driver's submissions, and behind what the queue needs first.
 *  - A kernel call which fails makes the Vulkan call fail, later ones don't
 *    get stuck, and nothing is left once the device is gone.
 *
 * With "counts" it only shows how many calls there are, so that this also
 * runs with an older driver.
 */
#include "kmt_model.h"
#include "nvk_probe.h"
#include "stream_shim.h"
#include "nouveau/vulkan/nvk_mme_slots.h"
#include "vulkan/util/vk_internal_exts.h"
#include "vulkan/util/vk_wsi_win32_runtime.h"

#define _Static_assert static_assert
extern "C" {
#include "nvk_scene.h"
#include "command_stream.h"
#include "submission.h"
#include "nouveau/vulkan/nvkmd/windows/exec_transport.h"
}

#include <windows.h>
#undef CreateSemaphore

#include <malloc.h>

#include <algorithm>
#include <cinttypes>
#include <cstdarg>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace {

/* STATUS_DEVICE_REMOVED, _NO_MEMORY and _GRAPHICS_NO_VIDEO_MEMORY */
const int32_t REMOVED = (int32_t)0xc00002b6, NO_MEMORY = (int32_t)0xc0000017,
              NO_VIDEO_MEMORY = (int32_t)0xc01e0100;

/* In the geometry buffer, behind what the draws use */
enum { ARGUMENTS = 512 * 1024, STEP = 64 };

unsigned failures;

void __attribute__((format(printf, 1, 2)))
error(const char *format, ...)
{
   if (failures++ < 20) {
      va_list args;
      va_start(args, format);
      printf("FAIL: ");
      vprintf(format, args);
      printf("\n");
      va_end(args);
   }
}

/* What an indirect call reads */
struct Arguments {
   size_t at; /* so many words of commands come before */
   uint64_t address;
   uint32_t bytes;

   bool operator==(const Arguments &o) const
   {
      return at == o.at && address == o.address && bytes == o.bytes;
   }
};

struct Commands {
   std::vector<uint32_t> words;
   std::vector<Arguments> arguments;
   unsigned submissions = 0;
};

bool
range_mapped(void *, uint64_t base, uint64_t end, enum tg_gpu_pitch_access)
{
   return nvk_stream_mapped(base, end);
}

/* What has run since the last clear() */
class Arrivals {
public:
   std::map<uint32_t, Commands> contexts;

   Arrivals() { nvk_stream_set_exec(exec, this); }
   ~Arrivals() { nvk_stream_set_exec(nullptr, nullptr); }
   void clear() { contexts.clear(); }

private:
   std::map<uint32_t, tg_gpu_program_state> programs_; /* which the KMD keeps for each context */

   static void exec(void *data, uint32_t context, const nvk_stream_push *pushes, uint32_t count)
   {
      auto *self = static_cast<Arrivals *>(data);
      Commands &to = self->contexts[context];
      std::vector<uint32_t> copy;
      tg_gpu_submit_indirect indirect = {};
      to.submissions++;
      for (uint32_t i = 0; i < count; i++) {
         const nvk_stream_push &push = pushes[i];
         if (push.no_prefetch) {
            to.arguments.push_back({to.words.size(), push.va, push.bytes});
            indirect.address = push.va;
            indirect.bytes = push.bytes;
            indirect.suffix_offset = i + 1 < count ? copy.size() * 4 : 0;
            continue;
         }
         copy.insert(copy.end(), push.words, push.words + push.bytes / 4);
         to.words.insert(to.words.end(), push.words, push.words + push.bytes / 4);
      }

      /* As the KMD does before it runs them */
      const tg_gpu_command_va va = {TG_GPU_VA_LIMIT, TG_GPU_VA_LIMIT - (1u << 20), TG_GPU_VA_LIMIT};
      const size_t bytes = copy.size() * 4;
      const tg_gpu_submit_indirect *range = indirect.bytes ? &indirect : nullptr;
      tg_gpu_command_info info = {};
      copy.reserve(copy.size() + 64); /* room to align a QMD */
      if (!(range ? tg_gpu_prepare_indirect_command_stream(copy.data(), bytes, range, &va, &info) :
                    tg_gpu_prepare_command_stream(copy.data(), bytes, &va, &info)))
         error("the KMD would reject a submission of %zu bytes", bytes);
      else if (!tg_gpu_check_stream_mappings(copy.data(), bytes, range, &self->programs_[context], range_mapped,
                                             nullptr))
         error("a submission of %zu bytes uses memory which is not mapped", bytes);
   }
};

/* Appends what a command buffer consists of.  The number of submissions is
 * the smallest one: the KMD takes 64 KiB and one range of arguments, and
 * nothing behind an indirect call but the rest of an indirect dispatch. */
class Recording {
public:
   Commands commands;

   void add(VkCommandBuffer cmd)
   {
      std::vector<nvk_probe_push> pushes(nvk_probe_pushes(cmd, nullptr, 0));
      nvk_probe_pushes(cmd, pushes.data(), pushes.size());
      std::vector<tg_win_exec_slice> slices;
      for (const nvk_probe_push &p : pushes) {
         slices.push_back({p.words ? 4096 : p.address, p.bytes, p.incomplete, !p.words});
         if (p.words)
            commands.words.insert(commands.words.end(), p.words, p.words + p.bytes / 4);
         else
            commands.arguments.push_back({commands.words.size(), p.address, p.bytes});
      }
      for (uint32_t i = 0; i < slices.size();) {
         const tg_win_exec_packet step = tg_win_exec_plan_step(slices.data(), i, slices.size(), pushes[i].words);
         if (step.status != TG_WIN_EXEC_LINEAR && step.status != TG_WIN_EXEC_INDIRECT) {
            error("recorded commands: %s", tg_win_exec_status_str(step.status));
            return;
         }
         if (!open_ || step.command_bytes > TG_GPU_SUBMIT_MAX_BYTES - bytes_) {
            commands.submissions++;
            bytes_ = 0;
         }
         bytes_ += step.command_bytes;
         open_ = step.status == TG_WIN_EXEC_LINEAR;
         i += step.consumed;
      }
   }
   /* What comes next is a submission of its own. */
   void end() { open_ = false; }

private:
   bool open_ = false;
   uint32_t bytes_ = 0;
};

/* Fails one allocation, and knows how many there are. */
struct HostMemory {
   int64_t left = INT64_MAX;
   int64_t live = 0;
   VkAllocationCallbacks callbacks = {this, allocate, reallocate, release, nullptr, nullptr};

private:
   static void *VKAPI_PTR allocate(void *data, size_t size, size_t alignment, VkSystemAllocationScope)
   {
      auto *self = static_cast<HostMemory *>(data);
      if (self->left-- <= 0)
         return nullptr;
      void *memory = _aligned_malloc(size, std::max<size_t>(alignment, 16));
      self->live += !!memory;
      return memory;
   }
   static void *VKAPI_PTR reallocate(void *data, void *old, size_t size, size_t alignment, VkSystemAllocationScope s)
   {
      auto *self = static_cast<HostMemory *>(data);
      if (!old)
         return allocate(data, size, alignment, s);
      return self->left-- <= 0 ? nullptr : _aligned_realloc(old, size, std::max<size_t>(alignment, 16));
   }
   static void VKAPI_PTR release(void *data, void *memory)
   {
      static_cast<HostMemory *>(data)->live -= !!memory;
      _aligned_free(memory);
   }
};

class Check {
public:
   /* On the driver's own contexts or, as for tgd3d, on the runtime's */
   Check(nvk_host &vk, const char *spirv, bool runtime, bool counts)
      : vk_(vk), spirv_(spirv), counts_(counts)
   {
      if (runtime) {
         info_.sType = VK_STRUCTURE_TYPE_WSI_WIN32_RUNTIME_DEVICE_INFO_MESA;
         info_.runtime = nvk_kmt_runtime();
         info_.accepted = &accepted_;
         next_ = &info_;
      }
   }

   void shapes();
   void foreign_memory();
   void own_submissions();
   void recording_failures();
   void submission_failures();
   void device_failures();

private:
   using Batch = std::vector<VkCommandBuffer>;

   /* A device of tgd3d's, which also gets the interface for its own commands */
   nvk_tgd3d_native_api create_native_device()
   {
      nvk_tgd3d_native_api native = {};
      native.version = NVK_TGD3D_NATIVE_VERSION;
      native.size = sizeof(native);
      native.macros = NVK_MME_COUNT;
      native.scratches = NVK_MME_NUM_SCRATCH;
      const nvk_tgd3d_native_query query = {VK_STRUCTURE_TYPE_NVK_TGD3D_NATIVE_QUERY_MESA, nullptr, &native};
      info_.pNext = &query;
      NVK_HOST_VK(create_device());
      info_.pNext = nullptr;
      NVK_HOST_CHECK(native.owner == vk_.device);
      return native;
   }

   VkResult create_device()
   {
      if (next_) {
         info_.runtime = nvk_kmt_runtime();
         accepted_ = false;
      }
      const VkResult result = nvk_host_create_device(&vk_, next_);
      if (next_ && accepted_ != (result == VK_SUCCESS))
         error("the driver returned %d, but %s the runtime's contexts", result, accepted_ ? "accepted" : "refused");
      return result;
   }

   /* What indirect calls are going to read from now on: 64 times STEP bytes */
   void set_arguments(VkBuffer buffer, uint32_t offset, void *map)
   {
      arguments_ = buffer;
      first_argument_ = offset;
      for (unsigned i = 0; i < 64; i++) {
         const uint32_t arguments[5] = {36, 1, 36 * i, 0, 0};
         memcpy((char *)map + offset + i * STEP, arguments, sizeof(arguments));
      }
   }
   void set_arguments() { set_arguments(s_.geometry.handle, ARGUMENTS, s_.geometry.map); }

   void begin(VkCommandBuffer cmd, VkCommandBufferUsageFlags usage = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT)
   {
      VkCommandBufferBeginInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
      info.flags = usage;
      NVK_HOST_VK(vk_.BeginCommandBuffer(cmd, &info));
   }
   VkCommandBuffer record(const std::function<void(VkCommandBuffer)> &body, VkCommandBufferUsageFlags usage = 0)
   {
      VkCommandBuffer cmd = nvk_host_command_buffer(&vk_, s_.commands);
      begin(cmd, usage);
      body(cmd);
      NVK_HOST_VK(vk_.EndCommandBuffer(cmd));
      if (!counts_ && (usage & VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT)) {
         std::vector<nvk_probe_push> pushes(nvk_probe_pushes(cmd, nullptr, 0));
         nvk_probe_pushes(cmd, pushes.data(), pushes.size());
         for (const auto &p : pushes) {
            if (p.has_header)
               error("simultaneous-use commands have a writable submission header");
         }
      }
      recorded_.push_back(cmd);
      return cmd;
   }
   Batch record(unsigned count, const std::function<void(VkCommandBuffer)> &body)
   {
      Batch batch;
      for (unsigned i = 0; i < count; i++)
         batch.push_back(record(body));
      return batch;
   }

   /* Alternating, as long as there are any */
   void draws(VkCommandBuffer cmd, unsigned direct, unsigned indirect)
   {
      scene_begin_rendering(&s_, cmd, 0);
      scene_default_state(&s_, cmd);
      scene_bind(&s_, cmd, SCENE_UBO_SET);
      for (unsigned i = 0; i < std::max(direct, indirect); i++) {
         if (i < direct)
            vk_.CmdDraw(cmd, 36, 1, 36 * i, 0);
         if (i < indirect)
            vk_.CmdDrawIndirect(cmd, arguments_, first_argument_ + i % 64 * STEP, 1, STEP);
      }
      vk_.CmdEndRendering(cmd);
   }
   void dispatches(VkCommandBuffer cmd, unsigned direct, unsigned indirect)
   {
      vk_.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_.compute[0]);
      vk_.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, s_.compute_layout, 0, 1, &s_.compute_sets[0],
                                0, nullptr);
      for (unsigned i = 0; i < std::max(direct, indirect); i++) {
         if (i < direct)
            vk_.CmdDispatch(cmd, 8, 8, 1);
         if (i < indirect)
            vk_.CmdDispatchIndirect(cmd, arguments_, first_argument_ + i % 64 * STEP);
      }
   }

   VkSemaphore semaphore(bool timeline, uint64_t value = 0)
   {
      VkSemaphoreTypeCreateInfo type = {};
      type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
      type.semaphoreType = timeline ? VK_SEMAPHORE_TYPE_TIMELINE : VK_SEMAPHORE_TYPE_BINARY;
      type.initialValue = value;
      VkSemaphoreCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
      info.pNext = &type;
      VkSemaphore handle;
      NVK_HOST_VK(vk_.CreateSemaphore(vk_.device, &info, nullptr, &handle));
      return handle;
   }
   VkFence fence()
   {
      VkFenceCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
      VkFence handle;
      NVK_HOST_VK(vk_.CreateFence(vk_.device, &info, nullptr, &handle));
      return handle;
   }

   /* The first batch waits for these, the last one signals. */
   struct Sync {
      std::vector<VkSemaphoreSubmitInfo> waits, signals;
      void add(std::vector<VkSemaphoreSubmitInfo> &to, VkSemaphore semaphore, uint64_t value)
      {
         VkSemaphoreSubmitInfo info = {};
         info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
         info.semaphore = semaphore;
         info.value = value;
         info.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
         to.push_back(info);
      }
   };
   VkResult submit(const std::vector<Batch> &batches, const Sync &sync, VkFence fence)
   {
      std::vector<std::vector<VkCommandBufferSubmitInfo>> buffers(batches.size());
      std::vector<VkSubmitInfo2> infos(batches.size());
      for (size_t b = 0; b < batches.size(); b++) {
         for (VkCommandBuffer cmd : batches[b]) {
            VkCommandBufferSubmitInfo info = {};
            info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO;
            info.commandBuffer = cmd;
            buffers[b].push_back(info);
         }
         infos[b].sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2;
         infos[b].commandBufferInfoCount = buffers[b].size();
         infos[b].pCommandBufferInfos = buffers[b].data();
      }
      infos.front().waitSemaphoreInfoCount = sync.waits.size();
      infos.front().pWaitSemaphoreInfos = sync.waits.data();
      infos.back().signalSemaphoreInfoCount = sync.signals.size();
      infos.back().pSignalSemaphoreInfos = sync.signals.data();
      return vk_.QueueSubmit2(vk_.queue, infos.size(), infos.data(), fence);
   }

   void shape(const char *name, const std::vector<Batch> &batches, const Sync &sync = {},
              const std::function<void()> &go = nullptr);
   void discard()
   {
      vk_.FreeCommandBuffers(vk_.device, s_.commands, recorded_.size(), recorded_.data());
      recorded_.clear();
   }

   nvk_host &vk_;
   const char *spirv_;
   bool counts_;
   bool accepted_ = false;
   wsi_win32_runtime_device_info info_ = {};
   const void *next_ = nullptr;
   scene s_ = {};
   VkBuffer arguments_ = VK_NULL_HANDLE;
   uint32_t first_argument_ = 0;
   Batch recorded_;
   Arrivals arrivals_;
   bool first_ = true;
};

void
Check::shape(const char *name, const std::vector<Batch> &batches, const Sync &sync,
             const std::function<void()> &go)
{
   Recording recording;
   for (const Batch &batch : batches) {
      for (VkCommandBuffer cmd : batch)
         recording.add(cmd); /* there is no semaphore between batches */
   }
   const Commands &want = recording.commands;

   VkFence done = fence();
   arrivals_.clear();
   const nvk_kmt_counts before = nvk_kmt_get_counts();
   const VkResult result = submit(batches, sync, done);
   const nvk_kmt_counts after = nvk_kmt_get_counts();
   if (result != VK_SUCCESS)
      error("%s: vkQueueSubmit2 returned %d", name, result);
   if (go)
      go();
   NVK_HOST_VK(vk_.WaitForFences(vk_.device, 1, &done, VK_TRUE, UINT64_MAX));
   vk_.DestroyFence(vk_.device, done, nullptr);

   const unsigned submissions = after.submissions - before.submissions;
   printf("   %-32s %5u %5u %5u %5u %8zu %8" PRIu64 "\n", name, submissions, want.submissions,
          (unsigned)(after.gpu_waits - before.gpu_waits), (unsigned)(after.gpu_signals - before.gpu_signals),
          want.words.size() * 4, after.mapped_bytes - before.mapped_bytes);

   /* The queue sets up its own state first if that has changed. */
   unsigned found = 0, own = 0;
   for (const auto &[context, got] : arrivals_.contexts) {
      if (got.words.size() < want.words.size())
         continue;
      const size_t extra = got.words.size() - want.words.size();
      std::vector<Arguments> arguments = want.arguments;
      for (Arguments &a : arguments)
         a.at += extra;
      if (!std::equal(want.words.begin(), want.words.end(), got.words.begin() + extra) || arguments != got.arguments)
         continue;
      found++;
      own = extra;
   }
   if (want.words.empty() ? !arrivals_.contexts.empty() : found != 1)
      error("%s: what arrived is not what was recorded", name);
   if (own && !first_)
      error("%s: %u words of the queue's own although nothing changed", name, own);
   if (!counts_ && !own && submissions != want.submissions)
      error("%s: %u submissions, but %u are enough", name, submissions, want.submissions);
   if (!counts_ && !first_ && after.gpu_waits - before.gpu_waits > (sync.waits.empty() ? 0 : 1))
      error("%s: waits which nobody asked for", name);
   if (!counts_ && !first_ && after.gpu_signals - before.gpu_signals > 1)
      error("%s: more signals than necessary", name);
   if (!counts_ && after.mapped_bytes != before.mapped_bytes)
      error("%s: commands were read back from memory of the GPU", name);
   first_ = first_ && want.words.empty();
   discard();
}

void
Check::shapes()
{
   NVK_HOST_VK(create_device());
   scene_create(&s_, &vk_, spirv_);
   set_arguments();
   printf("   %-32s %5s %5s %5s %5s %8s %8s\n", next_ ? "contexts of the runtime" : "contexts of the driver",
          "calls", "least", "waits", "signs", "bytes", "readback");

   const auto some = [&](VkCommandBuffer cmd) { draws(cmd, 64, 0); };
   shape("nothing", {Batch()});
   shape("the first submission", {record(1, some)});
   shape("1 command buffer", {record(1, some)});
   shape("4 command buffers", {record(4, some)});
   shape("16 command buffers", {record(16, some)});

   VkSemaphore timeline[2] = {semaphore(true, 5), semaphore(true, 5)}, binary = semaphore(false);
   Sync sync;
   sync.add(sync.waits, timeline[0], 3);
   sync.add(sync.waits, timeline[1], 5);
   sync.add(sync.signals, timeline[0], 6);
   sync.add(sync.signals, binary, 0);
   shape("4 with semaphores", {record(4, some)}, sync);
   uint64_t value;
   NVK_HOST_VK(vk_.GetSemaphoreCounterValue(vk_.device, timeline[0], &value));
   if (value != 6)
      error("the semaphore is at %" PRIu64 ", not at 6", value);

   shape("2 batches of 2", {record(2, some), record(2, some)});
   sync = {};
   sync.add(sync.waits, binary, 0);
   sync.add(sync.waits, timeline[1], 9);
   shape("held back by the application", {record(2, some)}, sync, [&] {
      if (!arrivals_.contexts.empty())
         error("commands ran before the semaphore they wait for");
      VkSemaphoreSignalInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
      info.semaphore = timeline[1];
      info.value = 9;
      NVK_HOST_VK(vk_.SignalSemaphore(vk_.device, &info));
   });

   shape("8 indirect draws", {record(1, [&](VkCommandBuffer cmd) { draws(cmd, 64, 8); })});
   shape("4 command buffers, 2 indirect each", {record(4, [&](VkCommandBuffer cmd) { draws(cmd, 16, 2); })});
   shape("1 indirect draw, nothing behind", {record(1, [&](VkCommandBuffer cmd) { draws(cmd, 0, 1); })});
   shape("8 dispatches", {record(1, [&](VkCommandBuffer cmd) { dispatches(cmd, 8, 0); })});
   shape("8 indirect dispatches", {record(1, [&](VkCommandBuffer cmd) { dispatches(cmd, 0, 8); })});
   shape("4 buffers, dispatches and draws", {record(4, [&](VkCommandBuffer cmd) {
      dispatches(cmd, 2, 2);
      draws(cmd, 8, 1);
      dispatches(cmd, 1, 1);
   })});
   /* Whatever the driver puts into one piece of memory */
   shape("a long one between short ones", {{record(some), record([&](VkCommandBuffer cmd) { draws(cmd, 6000, 0); }),
                                           record(some)}});
   shape("40 of a third of the limit", {record(40, [&](VkCommandBuffer cmd) { draws(cmd, 900, 0); })});

   const VkCommandBuffer again = record(some, VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT);
   shape("the same one three times", {{again, again, again}});
   nvk_kmt_set_backlog(64); /* nothing has run when the next one comes */
   for (unsigned i = 0; i < 4; i++) {
      const VkCommandBuffer cmd = record([&](VkCommandBuffer c) { draws(c, 32 + i, i); },
                                         VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT);
      Recording recording;
      arrivals_.clear();
      for (unsigned n = 0; n < 5; n++) {
         recording.add(cmd);
         recording.end();
         NVK_HOST_VK(submit({{cmd}}, {}, VK_NULL_HANDLE));
      }
      if (!arrivals_.contexts.empty())
         error("the model did not keep the submissions back");
      NVK_HOST_VK(vk_.QueueWaitIdle(vk_.queue));
      if (arrivals_.contexts.size() != 1 || arrivals_.contexts.begin()->second.words != recording.commands.words ||
          arrivals_.contexts.begin()->second.arguments != recording.commands.arguments)
         error("a command buffer which is pending several times did not arrive as recorded");
      discard();
   }
   nvk_kmt_set_backlog(0);

   vk_.DestroySemaphore(vk_.device, timeline[0], nullptr);
   vk_.DestroySemaphore(vk_.device, timeline[1], nullptr);
   vk_.DestroySemaphore(vk_.device, binary, nullptr);
   scene_destroy(&s_);
   NVK_HOST_VK(vk_.DeviceWaitIdle(vk_.device));
   nvk_host_destroy_device(&vk_);
}

/* A buffer of tgd3d's own, with arguments */
void
Check::foreign_memory()
{
   const uint32_t live = nvk_kmt_live_objects();
   const nvk_tgd3d_native_api native = create_native_device();
   scene_create(&s_, &vk_, spirv_);
   first_ = true;

   VkBufferCreateInfo info = {};
   info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
   info.size = 64 * STEP;
   info.usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
   VkBuffer buffer;
   NVK_HOST_VK(vk_.CreateBuffer(vk_.device, &info, nullptr, &buffer));
   for (const uint64_t address : {UINT64_C(4096), native.first_address - 4096, native.end_address - 2048,
                                  native.end_address, UINT64_MAX - 4095}) {
      if (native.place_buffer(buffer, address) != VK_ERROR_INVALID_EXTERNAL_HANDLE)
         error("a buffer is at %" PRIx64 ", where the GPU has nothing", address);
   }
   nvk_kmt_foreign memory;
   NVK_HOST_CHECK(nvk_kmt_create_foreign(info.size, &memory));
   NVK_HOST_VK(native.place_buffer(buffer, memory.address));
   set_arguments(buffer, 0, memory.cpu);
   shape("8 indirect draws, tgd3d's memory", {record(1, [&](VkCommandBuffer cmd) { draws(cmd, 64, 8); })});
   shape("8 indirect dispatches, the same", {record(1, [&](VkCommandBuffer cmd) { dispatches(cmd, 0, 8); })});

   /* Nobody says that it still is there once the buffer is not. */
   const Batch late = record(1, [&](VkCommandBuffer cmd) { draws(cmd, 0, 1); });
   vk_.DestroyBuffer(vk_.device, buffer, nullptr);
   arrivals_.clear();
   const VkResult result = submit({late}, {}, VK_NULL_HANDLE);
   if (result != VK_ERROR_DEVICE_LOST)
      error("vkQueueSubmit2 returned %d for arguments in a buffer which is gone", result);
   for (const auto &[context, got] : arrivals_.contexts) {
      if (!got.arguments.empty())
         error("the GPU gets arguments from a buffer which is gone");
   }

   discard();
   scene_destroy(&s_);
   nvk_host_destroy_device(&vk_);
   nvk_kmt_destroy_foreign(&memory);
   if (nvk_kmt_live_objects() != live)
      error("%u kernel objects are left after memory of tgd3d's", nvk_kmt_live_objects() - live);
}

/* tgd3d records commands in memory of its own, and sends them to the context
 * of the driver's queue.  Here they are copies of a command buffer. */
void
Check::own_submissions()
{
   const uint32_t live = nvk_kmt_live_objects();
   const nvk_tgd3d_native_api native = create_native_device();
   const wsi_win32_runtime &runtime = *info_.runtime;
   scene_create(&s_, &vk_, spirv_);
   set_arguments();
   nvk_tgd3d_native_queue queue = {};
   NVK_HOST_CHECK(native.get_queue(vk_.queue, &queue) && queue.context && queue.address && queue.work);

   const auto some = [&](VkCommandBuffer cmd) { draws(cmd, 64, 0); };
   const auto send = [&](VkCommandBuffer cmd) {
      std::vector<nvk_probe_push> pushes(nvk_probe_pushes(cmd, nullptr, 0));
      nvk_probe_pushes(cmd, pushes.data(), pushes.size());
      for (const nvk_probe_push &p : pushes) {
         const uint32_t size = sizeof(tg_gpu_submit_request) + p.bytes;
         const tg_gpu_submit_request request = {TG_GPU_SUBMIT_ABI, size, p.bytes, 0};
         std::vector<uint8_t> payload(size);
         memcpy(payload.data(), &request, sizeof(request));
         memcpy(payload.data() + sizeof(request), p.words, p.bytes);
         NVK_HOST_VK(runtime.submit_payload(runtime.context, queue.context, queue.address, payload.data(), size, 0,
                                            nullptr));
      }
   };
   /* Exactly these, and in front of them as many words as the queue needs */
   const auto arrived = [&](const char *name, const Batch &batch, bool first) {
      Recording recording;
      for (VkCommandBuffer cmd : batch)
         recording.add(cmd);
      const std::vector<uint32_t> &want = recording.commands.words;
      if (arrivals_.contexts.size() != 1) {
         error("%s: %zu contexts have run", name, arrivals_.contexts.size());
         return;
      }
      const std::vector<uint32_t> &got = arrivals_.contexts.begin()->second.words;
      if (got.size() < want.size() || !std::equal(want.rbegin(), want.rend(), got.rbegin()))
         error("%s: what arrived is not what was sent", name);
      else if ((got.size() > want.size()) != first)
         error("%s: %zu words of the queue's own", name, got.size() - want.size());
   };
   const auto calls = [] {
      const nvk_kmt_counts c = nvk_kmt_get_counts();
      return c.submissions + c.gpu_waits + c.gpu_signals + c.cpu_waits;
   };

   /* Nobody has submitted anything yet: the tables are new.  The driver also
    * sets up its copy engine, in another context. */
   uint64_t work = *queue.work;
   if (!work)
      error("nothing to do before the first submission");
   Batch batch = {record(some)};
   NVK_HOST_VK(native.prepare(vk_.queue));
   const nvk_kmt_counts first = nvk_kmt_get_counts();
   NVK_HOST_VK(native.prepare(vk_.queue));
   if (calls() != first.submissions + first.gpu_waits + first.gpu_signals + first.cpu_waits)
      error("the queue is prepared twice");
   arrivals_.clear();
   send(batch[0]);
   arrived("the first submission", batch, false);

   /* Each one follows the one before, also if nothing has run yet. */
   nvk_tgd3d_native_queue same = {};
   if (!native.get_queue(vk_.queue, &same) || same.context != queue.context || *queue.work != work)
      error("the queue has changed");
   for (const unsigned backlog : {0, 64}) {
      nvk_kmt_set_backlog(backlog);
      batch = record(5, some);
      batch.push_back(record([&](VkCommandBuffer cmd) { dispatches(cmd, 3, 0); }));
      arrivals_.clear();
      for (size_t i = 0; i < batch.size(); i++) {
         if (i == 0 || i == 3)
            NVK_HOST_VK(submit({{batch[i]}}, {}, VK_NULL_HANDLE));
         else
            send(batch[i]);
      }
      if (arrivals_.contexts.empty() != !!backlog)
         error("the model did not keep %u operations back", backlog);
      NVK_HOST_VK(vk_.DeviceWaitIdle(vk_.device)); /* for what the driver does not know about as well */
      arrived("between submissions of the driver", batch, false);
   }

   /* tgd3d's own fence */
   wsi_win32_runtime_fence own = {};
   NVK_HOST_VK(runtime.create_fence(runtime.context, 0, &own));
   batch = {record(some)};
   const uint64_t one = 1;
   arrivals_.clear();
   send(batch[0]);
   NVK_HOST_VK(runtime.gpu_sync(runtime.context, queue.context, true, 1, &own.handle, &one));
   if (*own.value || !arrivals_.contexts.empty())
      error("the model did not keep a submission back");
   NVK_HOST_VK(runtime.wait_cpu(runtime.context, own.token, one, INFINITE));
   arrived("with a fence", batch, false);
   runtime.release_fence(runtime.context, own.token);
   nvk_kmt_set_backlog(0);

   /* The counter tells when there is something for the driver to do. */
   work = *queue.work;
   nvk_host_image image = nvk_host_image_create(&vk_, VK_FORMAT_R8G8B8A8_UNORM, 16, 16, VK_SAMPLE_COUNT_1_BIT,
                                                VK_IMAGE_USAGE_SAMPLED_BIT);
   std::vector<VkImageView> views;
   const auto grow = [&] {
      VkImageViewCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
      info.image = image.handle;
      info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      info.format = image.format;
      info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      do {
         views.emplace_back();
         NVK_HOST_VK(vk_.CreateImageView(vk_.device, &info, nullptr, &views.back()));
      } while (*queue.work == work && views.size() < 4096);
   };
   grow();
   if (*queue.work == work)
      error("%zu views, and nothing to do for the queue", views.size());
   batch = {record(some)};
   arrivals_.clear();
   NVK_HOST_VK(native.prepare(vk_.queue));
   send(batch[0]);
   arrived("after a table has grown", batch, true);

   /* If that fails nobody must submit anything. */
   work = *queue.work;
   grow();
   batch = {record(some)};
   arrivals_.clear();
   nvk_kmt_fail(NVK_KMT_SUBMIT, 0, REMOVED);
   VkResult result = native.prepare(vk_.queue);
   if (result != VK_ERROR_DEVICE_LOST || !nvk_kmt_failed(NVK_KMT_SUBMIT))
      error("prepare() returned %d after a failed submission", result);
   const uint64_t before = calls();
   result = native.prepare(vk_.queue);
   if (result != VK_ERROR_DEVICE_LOST || calls() != before)
      error("prepare() returned %d on a lost device", result);
   result = submit({batch}, {}, VK_NULL_HANDLE);
   if (result != VK_ERROR_DEVICE_LOST || !arrivals_.contexts.empty())
      error("vkQueueSubmit2 returned %d after prepare() had failed", result);

   for (VkImageView view : views)
      vk_.DestroyImageView(vk_.device, view, nullptr);
   nvk_host_image_finish(&vk_, &image);
   discard();
   scene_destroy(&s_);
   nvk_host_destroy_device(&vk_);
   if (nvk_kmt_live_objects() != live)
      error("%u kernel objects are left after submissions of tgd3d's", nvk_kmt_live_objects() - live);
   printf("   submissions of tgd3d's own, %zu views\n", views.size());
}

/* The memory for commands comes from the application's allocator. */
void
Check::recording_failures()
{
   NVK_HOST_VK(create_device());
   scene_create_compute(&s_, &vk_, spirv_);
   set_arguments();
   unsigned failed = 0;
   for (int64_t allocations = 0;; allocations++) {
      HostMemory memory;
      VkCommandPoolCreateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
      info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
      VkCommandPool pool;
      NVK_HOST_VK(vk_.CreateCommandPool(vk_.device, &info, &memory.callbacks, &pool));
      VkCommandBuffer cmd = nvk_host_command_buffer(&vk_, pool);
      bool complete = false;
      for (unsigned attempt = 0; attempt < 2; attempt++) {
         memory.left = attempt ? INT64_MAX : allocations;
         begin(cmd);
         dispatches(cmd, 400, 3); /* several pieces of memory */
         const VkResult result = vk_.EndCommandBuffer(cmd);
         if (result == VK_SUCCESS) {
            Recording recording;
            arrivals_.clear();
            recording.add(cmd);
            NVK_HOST_VK(submit({{cmd}}, {}, VK_NULL_HANDLE));
            NVK_HOST_VK(vk_.QueueWaitIdle(vk_.queue));
            size_t words = 0;
            for (const auto &[context, got] : arrivals_.contexts)
               words += got.words.size();
            if (words < recording.commands.words.size() || recording.commands.words.size() < 400 * 127)
               error("a recorded command buffer is incomplete");
            complete |= !attempt;
         } else {
            failed++;
            if (attempt)
               error("recording fails with %d although there is memory again", result);
            else if (result != VK_ERROR_OUT_OF_HOST_MEMORY)
               error("recording without memory ends with %d", result);
         }
      }
      vk_.DestroyCommandPool(vk_.device, pool, &memory.callbacks);
      if (memory.live)
         error("%" PRId64 " allocations of a command pool are left", memory.live);
      if (complete)
         break;
   }
   printf("   recording failed at each of %u allocations and worked again afterwards\n", failed);
   scene_destroy(&s_);
   NVK_HOST_VK(vk_.DeviceWaitIdle(vk_.device));
   nvk_host_destroy_device(&vk_);
}

void
Check::submission_failures()
{
   static const struct {
      nvk_kmt_call call;
      const char *name;
   } calls[] = {{NVK_KMT_SUBMIT, "submit"}, {NVK_KMT_GPU_WAIT, "wait"}, {NVK_KMT_GPU_SIGNAL, "signal"}};
   for (const auto &c : calls) {
      unsigned n = 0;
      for (bool hit = true; hit; n++) {
         const uint32_t live = nvk_kmt_live_objects();
         NVK_HOST_VK(create_device());
         scene_create_compute(&s_, &vk_, spirv_);
         set_arguments();
         VkSemaphore timeline = semaphore(true, 1);
         VkFence done[2] = {fence(), fence()};
         Sync sync;
         sync.add(sync.waits, timeline, 1);
         sync.add(sync.signals, timeline, 2);
         const Batch first = record(3, [&](VkCommandBuffer cmd) { dispatches(cmd, 3, 2); });
         const Batch second = record(1, [&](VkCommandBuffer cmd) { dispatches(cmd, 3, 0); });

         nvk_kmt_fail(c.call, n, REMOVED);
         VkResult result = submit({first, second}, sync, done[0]);
         hit = nvk_kmt_failed(c.call);
         if (hit && result != VK_ERROR_DEVICE_LOST)
            error("vkQueueSubmit2 returned %d after a failed %s", result, c.name);
         if (!hit && result != VK_SUCCESS)
            error("vkQueueSubmit2 returned %d although no %s failed", result, c.name);
         if (hit) {
            result = submit({second}, {}, done[1]);
            if (result != VK_ERROR_DEVICE_LOST)
               error("vkQueueSubmit2 returned %d on a lost device", result);
            result = vk_.WaitForFences(vk_.device, 2, done, VK_TRUE, UINT64_MAX);
            if (result != VK_ERROR_DEVICE_LOST)
               error("vkWaitForFences returned %d on a lost device", result);
         } else {
            NVK_HOST_VK(vk_.WaitForFences(vk_.device, 1, done, VK_TRUE, UINT64_MAX));
         }

         discard();
         vk_.DestroySemaphore(vk_.device, timeline, nullptr);
         vk_.DestroyFence(vk_.device, done[0], nullptr);
         vk_.DestroyFence(vk_.device, done[1], nullptr);
         scene_destroy(&s_);
         nvk_host_destroy_device(&vk_);
         if (nvk_kmt_live_objects() != live)
            error("%u kernel objects are left after %s %u failed", nvk_kmt_live_objects() - live, c.name, n);
         if (nvk_host_allocations())
            error("%" PRId64 " blocks of host memory are left after %s %u failed", nvk_host_allocations(), c.name, n);
      }
      printf("   a failed %s loses the device and nothing else: %u calls\n", c.name, n - 1);
   }
}

void
Check::device_failures()
{
   static const struct {
      nvk_kmt_call call;
      const char *name;
      int32_t status;
   } calls[] = {
      {NVK_KMT_ALLOCATE, "allocation", NO_VIDEO_MEMORY}, {NVK_KMT_RESERVE, "reservation", NO_MEMORY},
      {NVK_KMT_MAP, "mapping", NO_MEMORY}, {NVK_KMT_LOCK, "lock", NO_MEMORY},
      {NVK_KMT_CREATE_CONTEXT, "context", NO_MEMORY}, {NVK_KMT_CREATE_FENCE, "fence", NO_MEMORY},
      {NVK_KMT_SUBMIT, "submit", REMOVED}, {NVK_KMT_GPU_WAIT, "wait", REMOVED},
      {NVK_KMT_GPU_SIGNAL, "signal", REMOVED},
   };
   for (const auto &c : calls) {
      unsigned n = 0;
      for (bool hit = true; hit; n++) {
         const uint32_t live = nvk_kmt_live_objects();
         nvk_kmt_fail(c.call, n, c.status);
         const VkResult result = create_device();
         hit = nvk_kmt_failed(c.call);
         if (result == VK_SUCCESS) {
            if (hit)
               error("a device was created although %s %u failed", c.name, n);
            nvk_host_destroy_device(&vk_);
         } else if (!hit) {
            error("no device (%d) although no %s failed", result, c.name);
         }
         if (nvk_kmt_live_objects() != live) {
            error("%u kernel objects are left after %s %u failed", nvk_kmt_live_objects() - live, c.name, n);
            break;
         }
         if (nvk_host_allocations()) {
            error("%" PRId64 " blocks of host memory are left after %s %u failed", nvk_host_allocations(), c.name, n);
            break;
         }
      }
      printf("   no device without each %s: %u calls\n", c.name, n - 1);
   }
}

} // namespace

int
main(int argc, char **argv)
{
   if (argc < 3) {
      fprintf(stderr, "usage: %s <driver> <spirv-dir> [counts]\n", argv[0]);
      return 2;
   }
   const bool counts = argc > 3 && !strcmp(argv[3], "counts");
   setvbuf(stdout, nullptr, _IONBF, 0);
   nvk_host vk;
   nvk_host_open_instance(&vk, argv[1]);
   vk.allocator = &nvk_host_counting_allocator;
   for (const bool runtime : {false, true}) {
      Check check(vk, argv[2], runtime, counts);
      check.shapes();
      if (counts)
         continue;
      if (runtime) {
         check.foreign_memory();
         check.own_submissions();
      }
      check.recording_failures();
      check.submission_failures();
      check.device_failures();
   }
   nvk_host_close_instance(&vk);
   if (nvk_stream_failures())
      error("%u failures in the kernel model", nvk_stream_failures());
   if (nvk_kmt_live_objects())
      error("%u kernel objects are left", nvk_kmt_live_objects());
   if (nvk_host_allocations())
      error("%" PRId64 " blocks of host memory are left", nvk_host_allocations());
   if (failures) {
      printf("FAIL: %u\n", failures);
      return 1;
   }
   printf(counts ? "done\n" : "PASS\n");
   return 0;
}
