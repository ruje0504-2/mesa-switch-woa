/* SPDX-License-Identifier: MIT
 *
 * The layer between tgd3d and the NVK library of the same tree. Everything
 * passes straight through except what Windows provides around the driver: the
 * adapter LUID, the win32 semaphore extension and the monitored fences.
 * Submissions reach the real driver at once; when the fences signal is up to
 * the program, which makes work in flight reproducible.
 */
#include "host_support.h"

#include <deque>
#include <dlfcn.h>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

namespace host {

uint64_t submissions, counter_queries, counter_waits;
Hooks hooks;
MemoryCounters memory_counters;
/* host_memory.cpp knows better where it is linked in. */
__attribute__((weak)) bool MemoryCounters::enabled() const { return false; }

namespace {

VulkanConfig config;
void *library;
PFN_vkGetInstanceProcAddr driver_gipa;
VkInstance instance;
PFN_vkGetDeviceProcAddr driver_gdpa;
PFN_vkQueueSubmit2 driver_submit;

/* ------------------------------------------------------------------ */
/* Fences                                                               */

std::vector<Fence *> fences;

struct RenderWork {
   std::vector<std::pair<Fence *, uint64_t>> waits, signals;
   uint64_t number = 0;

   bool can_signal(Fence *f, uint64_t value) const
   {
      // Signals in one batch are unordered, even through different imports.
      for (const auto &other : signals)
         if (other.first == f) return false;
      return value > f->queued;
   }
};
struct RuntimeWork { Fence *fence; uint64_t value; bool wait; };
std::deque<RenderWork> render_queue;
std::deque<RuntimeWork> runtime_queue;

bool reached(const Fence *f, uint64_t value) { return f->value >= value; }

void run_runtime_queue()
{
   while (!runtime_queue.empty()) {
      const RuntimeWork &w = runtime_queue.front();
      if (w.wait && !reached(w.fence, w.value)) return;
      if (!w.wait) __atomic_store_n(&w.fence->value, w.value, __ATOMIC_RELEASE);
      runtime_queue.pop_front();
   }
}

/* ------------------------------------------------------------------ */
/* Faults                                                               */

Fault fault = Fault::None;
unsigned fault_after;
const char *fault_entry;

bool take(Fault kind)
{
   if (fault != kind || fault_after--) return false;
   fault = Fault::None;
   return true;
}

/* ------------------------------------------------------------------ */
/* Entry points                                                         */

struct Semaphore { Fence *fence; bool imported; };
Semaphore *S(VkSemaphore s) { return reinterpret_cast<Semaphore *>(s); }

VkResult VKAPI_PTR create_semaphore(VkDevice, const VkSemaphoreCreateInfo *, const VkAllocationCallbacks *, VkSemaphore *out)
{
   *out = reinterpret_cast<VkSemaphore>(new Semaphore{fence_create(), false});
   return VK_SUCCESS;
}
void VKAPI_PTR destroy_semaphore(VkDevice, VkSemaphore s, const VkAllocationCallbacks *)
{
   if (!s) return;
   if (!S(s)->imported) fence_destroy(S(s)->fence->handle);
   delete S(s);
}
VkResult VKAPI_PTR import_semaphore(VkDevice, const VkImportSemaphoreWin32HandleInfoKHR *info)
{
   const auto bits = reinterpret_cast<uintptr_t>(info->handle);
   HOST_CHECK(bits & 1);
   Semaphore *s = S(info->semaphore);
   if (!s->imported) fence_destroy(s->fence->handle);
   s->fence = reinterpret_cast<Fence *>(bits & ~uintptr_t(1));
   s->imported = true;
   return VK_SUCCESS;
}
VkResult VKAPI_PTR get_counter(VkDevice, VkSemaphore s, uint64_t *value)
{
   ++counter_queries;
   if (take(Fault::CounterError)) return VK_ERROR_DEVICE_LOST;
   if (take(Fault::CounterRemoved)) { *value = UINT64_MAX; return VK_SUCCESS; }
   *value = __atomic_load_n(&S(s)->fence->value, __ATOMIC_ACQUIRE);
   return VK_SUCCESS;
}
VkResult VKAPI_PTR wait_semaphores(VkDevice, const VkSemaphoreWaitInfo *info, uint64_t)
{
   ++counter_waits;
   HOST_CHECK(info->semaphoreCount == 1);
   const Fence *fence = S(info->pSemaphores[0])->fence;
   while (!reached(fence, info->pValues[0])) {
      const size_t before = render_queue.size();
      if (before) complete_submissions(before - 1);
      if (!before || render_queue.size() == before) return VK_TIMEOUT;
   }
   return VK_SUCCESS;
}
VkResult VKAPI_PTR signal_semaphore(VkDevice, const VkSemaphoreSignalInfo *info)
{
   Fence *f = S(info->semaphore)->fence;
   f->queued = std::max(f->queued, info->value);
   __atomic_store_n(&f->value, info->value, __ATOMIC_RELEASE);
   run_runtime_queue();
   return VK_SUCCESS;
}
VkResult VKAPI_PTR queue_submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2 *info, VkFence fence)
{
   HOST_CHECK(count == 1 && !fence);
   if (take(Fault::SubmitLost)) return VK_ERROR_DEVICE_LOST;
   RenderWork work;
   for (uint32_t i = 0; i < info->waitSemaphoreInfoCount; i++) {
      const auto &w = info->pWaitSemaphoreInfos[i];
      Fence *f = S(w.semaphore)->fence;
      HOST_CHECK(w.value <= f->queued); /* or this queue would never run again */
      work.waits.push_back({f, w.value});
   }
   for (uint32_t i = 0; i < info->signalSemaphoreInfoCount; i++) {
      const auto &s = info->pSignalSemaphoreInfos[i];
      Fence *f = S(s.semaphore)->fence;
      HOST_CHECK(work.can_signal(f, s.value));
      work.signals.push_back({f, s.value});
   }
   VkSubmitInfo2 plain = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
   plain.commandBufferInfoCount = info->commandBufferInfoCount;
   plain.pCommandBufferInfos = info->pCommandBufferInfos;
   if (hooks.submitting && info->commandBufferInfoCount) hooks.submitting(info->pCommandBufferInfos[0].commandBuffer);
   const VkResult result = driver_submit(queue, 1, &plain, VK_NULL_HANDLE);
   if (result != VK_SUCCESS) return result;
   for (const auto &signal : work.signals) signal.first->queued = signal.second;
   work.number = ++submissions;
   render_queue.push_back(std::move(work));
   if (hooks.accepted) hooks.accepted(submissions);
   complete_submissions(config.latency);
   return VK_SUCCESS;
}

/* Mapped memory, known only while counting. */
struct Memory { VkDeviceSize size; uintptr_t mapping; };
std::unordered_map<VkDeviceMemory, Memory> memories;
std::map<uintptr_t, uintptr_t> mappings; /* start, end */

int64_t living_memory;
PFN_vkAllocateMemory driver_allocate;
PFN_vkFreeMemory driver_free;
PFN_vkMapMemory driver_map;
VkResult VKAPI_PTR allocate_memory(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *a, VkDeviceMemory *out)
{
   if (take(Fault::OutOfMemory)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   const VkResult result = driver_allocate(device, info, a, out);
   if (config.count && result == VK_SUCCESS) memories[*out] = {info->allocationSize, 0};
   living_memory += result == VK_SUCCESS;
   return result;
}
void VKAPI_PTR free_memory(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *a)
{
   const auto it = memories.find(memory);
   if (it != memories.end()) {
      mappings.erase(it->second.mapping);
      memories.erase(it);
   }
   living_memory -= memory != VK_NULL_HANDLE;
   driver_free(device, memory, a);
}
VkResult VKAPI_PTR map_memory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, VkMemoryMapFlags flags, void **out)
{
   const VkResult result = driver_map(device, memory, offset, size, flags, out);
   const auto it = memories.find(memory);
   if (result == VK_SUCCESS && it != memories.end()) {
      HOST_CHECK(!offset);
      it->second.mapping = reinterpret_cast<uintptr_t>(*out);
      mappings[it->second.mapping] = it->second.mapping + it->second.size;
   }
   return result;
}

/* Recording, followed for the hooks. */
PFN_vkBeginCommandBuffer driver_begin;
PFN_vkCmdCopyBuffer driver_copy_buffer;
PFN_vkCmdFillBuffer driver_fill_buffer;
PFN_vkCmdCopyBufferToImage driver_upload;
PFN_vkCmdCopyImageToBuffer driver_download;
PFN_vkCmdCopyImage driver_copy_image;
PFN_vkCmdBlitImage driver_blit_image;
VkBuffer marker;
VkDeviceMemory marker_memory;
uint32_t marks;
VkResult VKAPI_PTR begin_command_buffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo *info)
{
   if (hooks.begin) hooks.begin(cmd);
   return driver_begin(cmd, info);
}
void VKAPI_PTR copy_buffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *regions)
{
   for (uint32_t i = 0; hooks.transfer && i < count; i++) {
      Transfer t = {Transfer::CopyBuffer, src, dst};
      t.range = regions[i];
      hooks.transfer(cmd, t);
   }
   driver_copy_buffer(cmd, src, dst, count, regions);
}
void VKAPI_PTR fill_buffer(VkCommandBuffer cmd, VkBuffer dst, VkDeviceSize offset, VkDeviceSize size, uint32_t value)
{
   if (hooks.transfer) {
      Transfer t = {Transfer::FillBuffer, VK_NULL_HANDLE, dst};
      t.range = {0, offset, size};
      t.value = value;
      hooks.transfer(cmd, t);
   }
   driver_fill_buffer(cmd, dst, offset, size, value);
}
void VKAPI_PTR upload(VkCommandBuffer cmd, VkBuffer src, VkImage dst, VkImageLayout layout, uint32_t count,
                      const VkBufferImageCopy *regions)
{
   for (uint32_t i = 0; hooks.transfer && i < count; i++) {
      Transfer t = {Transfer::BufferToImage, src, VK_NULL_HANDLE, dst};
      t.region = regions[i];
      hooks.transfer(cmd, t);
   }
   driver_upload(cmd, src, dst, layout, count, regions);
}
template<typename Record> void mark(VkCommandBuffer cmd, Transfer t, uint32_t count, const Record &record)
{
   if (!hooks.transfer) return record();
   HOST_CHECK(count == 1 && marker);
   t.marker = marker;
   t.value = ++marks;
   hooks.transfer(cmd, t);
   driver_fill_buffer(cmd, marker, 0, 4, 2 * t.value);
   record();
   driver_fill_buffer(cmd, marker, 0, 4, 2 * t.value + 1);
}
void VKAPI_PTR download(VkCommandBuffer cmd, VkImage src, VkImageLayout layout, VkBuffer dst, uint32_t count,
                        const VkBufferImageCopy *regions)
{
   Transfer t = {Transfer::ImageToBuffer, VK_NULL_HANDLE, dst, src};
   t.region = regions[0];
   mark(cmd, t, count, [&] { driver_download(cmd, src, layout, dst, count, regions); });
}
void VKAPI_PTR copy_image(VkCommandBuffer cmd, VkImage src, VkImageLayout src_layout, VkImage dst, VkImageLayout dst_layout,
                          uint32_t count, const VkImageCopy *regions)
{
   Transfer t = {Transfer::ImageToImage, VK_NULL_HANDLE, VK_NULL_HANDLE, src, dst};
   t.copy = regions[0];
   mark(cmd, t, count, [&] { driver_copy_image(cmd, src, src_layout, dst, dst_layout, count, regions); });
}
void VKAPI_PTR blit_image(VkCommandBuffer cmd, VkImage src, VkImageLayout src_layout, VkImage dst, VkImageLayout dst_layout,
                          uint32_t count, const VkImageBlit *regions, VkFilter filter)
{
   Transfer t = {Transfer::Blit, VK_NULL_HANDLE, VK_NULL_HANDLE, src, dst};
   t.blit = regions[0];
   mark(cmd, t, count, [&] { driver_blit_image(cmd, src, src_layout, dst, dst_layout, count, regions, filter); });
}
void create_marker(VkPhysicalDevice physical, VkDevice device)
{
#define CALL(n) reinterpret_cast<PFN_vk##n>(driver_gdpa(device, "vk" #n))
   VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
   info.size = 16;
   info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   HOST_CHECK(CALL(CreateBuffer)(device, &info, nullptr, &marker) == VK_SUCCESS);
   VkMemoryRequirements needs;
   CALL(GetBufferMemoryRequirements)(device, marker, &needs);
   VkMemoryAllocateInfo memory = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
   memory.allocationSize = needs.size;
   memory.memoryTypeIndex = __builtin_ctz(needs.memoryTypeBits);
   HOST_CHECK(CALL(AllocateMemory)(device, &memory, nullptr, &marker_memory) == VK_SUCCESS);
   HOST_CHECK(CALL(BindBufferMemory)(device, marker, marker_memory, 0) == VK_SUCCESS);
#undef CALL
}
void destroy_marker(VkDevice device)
{
   if (!marker) return;
   reinterpret_cast<PFN_vkDestroyBuffer>(driver_gdpa(device, "vkDestroyBuffer"))(device, marker, nullptr);
   reinterpret_cast<PFN_vkFreeMemory>(driver_gdpa(device, "vkFreeMemory"))(device, marker_memory, nullptr);
   marker = VK_NULL_HANDLE;
}

/* The work of the driver is the same as for results which are there. */
PFN_vkGetQueryPoolResults driver_results;
VkResult VKAPI_PTR unwritten_results(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count, size_t bytes,
                                     void *data, VkDeviceSize stride, VkQueryResultFlags flags)
{
   return driver_results(device, pool, first, count, bytes, data, stride, flags | VK_QUERY_RESULT_PARTIAL_BIT);
}

/* ------------------------------------------------------------------ */
/* Objects of the device                                                */

#define HOST_OBJECTS(X) \
   X(Buffer) X(BufferView) X(Image) X(ImageView) X(Sampler) X(QueryPool) X(DescriptorPool) X(DescriptorSetLayout) \
   X(PipelineLayout) X(CommandPool)
enum : unsigned {
#define X(n) OBJECT_##n,
   HOST_OBJECTS(X)
#undef X
   OBJECT_Shader, OBJECT_KINDS
};
const char *const object_names[OBJECT_KINDS] = {
#define X(n) #n,
   HOST_OBJECTS(X)
#undef X
   "Shader"
};
std::atomic<int64_t> living[OBJECT_KINDS]; // shaders may come from threads of the driver
std::mutex images_lock;
std::set<VkImage> images;

template<unsigned kind, typename Create, typename Destroy> struct Object;
template<unsigned kind, typename Info, typename Handle>
struct Object<kind, VkResult (VKAPI_PTR *)(VkDevice, const Info *, const VkAllocationCallbacks *, Handle *),
              void (VKAPI_PTR *)(VkDevice, Handle, const VkAllocationCallbacks *)> {
   static inline VkResult (VKAPI_PTR *driver_create)(VkDevice, const Info *, const VkAllocationCallbacks *, Handle *);
   static inline void (VKAPI_PTR *driver_destroy)(VkDevice, Handle, const VkAllocationCallbacks *);
   static VkResult VKAPI_PTR create(VkDevice device, const Info *info, const VkAllocationCallbacks *a, Handle *out)
   {
      const VkResult result = driver_create(device, info, a, out);
      living[kind] += result == VK_SUCCESS;
      if constexpr (kind == OBJECT_Image) {
         std::lock_guard<std::mutex> lock(images_lock);
         if (result == VK_SUCCESS) images.insert(*out);
      }
      return result;
   }
   static void VKAPI_PTR destroy(VkDevice device, Handle object, const VkAllocationCallbacks *a)
   {
      living[kind] -= object != VK_NULL_HANDLE;
      if constexpr (kind == OBJECT_Image) {
         std::lock_guard<std::mutex> lock(images_lock);
         images.erase(object);
      }
      driver_destroy(device, object, a);
   }
};

PFN_vkCreateShadersEXT driver_create_shaders;
PFN_vkDestroyShaderEXT driver_destroy_shader;
VkResult VKAPI_PTR create_shaders(VkDevice device, uint32_t count, const VkShaderCreateInfoEXT *infos,
                                  const VkAllocationCallbacks *a, VkShaderEXT *out)
{
   std::vector<VkShaderCreateInfoEXT> kept(infos, infos + count);
   for (auto &info : kept)
      if (config.listings) info.flags |= VK_SHADER_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_MESA;
   const VkResult result = driver_create_shaders(device, count, kept.data(), a, out);
   if (result == VK_SUCCESS) {
      living[OBJECT_Shader] += count;
      compiled[driver_thread] += count;
   }
   return result;
}
std::mutex programs_lock;
std::set<VkShaderEXT> programs; /* UAM's */
void VKAPI_PTR destroy_shader(VkDevice device, VkShaderEXT shader, const VkAllocationCallbacks *a)
{
   living[OBJECT_Shader] -= shader != VK_NULL_HANDLE;
   {
      std::lock_guard<std::mutex> lock(programs_lock);
      programs.erase(shader);
   }
   driver_destroy_shader(device, shader, a);
}
#ifdef NVK_TGD3D_GM20B_SHADER_VERSION
/* UAM's come through the driver's own interface. */
PFN_nvk_tgd3d_gm20b_shader driver_upload_program;
VkResult VKAPI_PTR upload_program(VkDevice device, const tgd3d_gm20b_program *program, VkShaderEXT *out)
{
   const VkResult result = driver_upload_program(device, program, out);
   if (result == VK_SUCCESS) {
      living[OBJECT_Shader]++;
      std::lock_guard<std::mutex> lock(programs_lock);
      programs.insert(*out);
   }
   return result;
}
void count_programs(const VkDeviceCreateInfo *info)
{
   for (auto *s = static_cast<const VkBaseInStructure *>(info->pNext); s; s = s->pNext) {
      if (s->sType != VK_STRUCTURE_TYPE_NVK_TGD3D_GM20B_SHADER_QUERY_MESA) continue;
      auto *api = reinterpret_cast<const nvk_tgd3d_gm20b_shader_query *>(s)->api;
      if (!api->upload) continue;
      driver_upload_program = api->upload;
      api->upload = upload_program;
   }
}
#else
void count_programs(const VkDeviceCreateInfo *) {}
#endif

PFN_vkDestroyDevice driver_destroy_device;
void VKAPI_PTR destroy_device(VkDevice device, const VkAllocationCallbacks *a)
{
   for (unsigned i = 0; config.objects && i < OBJECT_KINDS; i++) {
      if (!living[i]) continue;
      fprintf(stderr, "%lld objects of the kind %s are left when their device goes\n", (long long)living[i], object_names[i]);
      abort();
   }
   HOST_CHECK(!config.objects || !living_memory);
   destroy_marker(device);
   driver_destroy_device(device, a);
}

/* ------------------------------------------------------------------ */
/* Counting                                                             */

enum : unsigned {
#define X(n) CALL_##n,
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   CALLS
};
CallCount counts[CALLS] = {
#define X(n) {#n, 0},
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
};
PFN_vkVoidFunction targets[CALLS];

template<typename F> struct Counted;
template<typename R, typename... A> struct Counted<R (VKAPI_PTR *)(A...)> {
   template<unsigned index> static R VKAPI_PTR call(A... args)
   {
      __atomic_fetch_add(&counts[index].calls, 1, __ATOMIC_RELAXED);
      return reinterpret_cast<R (VKAPI_PTR *)(A...)>(targets[index])(args...);
   }
};

PFN_vkVoidFunction counted(const char *name, PFN_vkVoidFunction target)
{
   if (!config.count || !target) return target;
#define X(n) \
   if (!strcmp(name, "vk" #n)) { \
      targets[CALL_##n] = target; \
      return reinterpret_cast<PFN_vkVoidFunction>(&Counted<PFN_vk##n>::template call<CALL_##n>); \
   }
   TGD3D_VK_DEVICE_FUNCS(X)
   TGD3D_VK_OPTIONAL_DEVICE_FUNCS(X)
#undef X
   return target;
}

/* ------------------------------------------------------------------ */

PFN_vkVoidFunction VKAPI_PTR get_device_proc_addr(VkDevice device, const char *name)
{
#define REPLACE(n, function) \
   if (!strcmp(name, "vk" #n)) \
      return counted(name, reinterpret_cast<PFN_vkVoidFunction>(static_cast<PFN_vk##n>(function)))
   REPLACE(CreateSemaphore, create_semaphore);
   REPLACE(DestroySemaphore, destroy_semaphore);
   REPLACE(ImportSemaphoreWin32HandleKHR, import_semaphore);
   REPLACE(GetSemaphoreCounterValue, get_counter);
   REPLACE(WaitSemaphores, wait_semaphores);
   REPLACE(SignalSemaphore, signal_semaphore);
   REPLACE(QueueSubmit2, queue_submit2);
#define FOLLOW(n, function, original) \
   if (!strcmp(name, "vk" #n)) original = reinterpret_cast<PFN_vk##n>(driver_gdpa(device, name)); \
   REPLACE(n, function)
   FOLLOW(AllocateMemory, allocate_memory, driver_allocate);
   FOLLOW(FreeMemory, free_memory, driver_free);
   FOLLOW(MapMemory, map_memory, driver_map);
   FOLLOW(BeginCommandBuffer, begin_command_buffer, driver_begin);
   FOLLOW(CmdCopyBuffer, copy_buffer, driver_copy_buffer);
   FOLLOW(CmdFillBuffer, fill_buffer, driver_fill_buffer);
   FOLLOW(CmdCopyBufferToImage, upload, driver_upload);
   FOLLOW(CmdCopyImageToBuffer, download, driver_download);
   FOLLOW(CmdCopyImage, copy_image, driver_copy_image);
   FOLLOW(CmdBlitImage, blit_image, driver_blit_image);
   FOLLOW(CreateShadersEXT, create_shaders, driver_create_shaders);
   FOLLOW(DestroyShaderEXT, destroy_shader, driver_destroy_shader);
   FOLLOW(DestroyDevice, destroy_device, driver_destroy_device);
   if (config.dry) {
      FOLLOW(GetQueryPoolResults, unwritten_results, driver_results);
   }
#undef FOLLOW
#define X(n) { \
      using O = Object<OBJECT_##n, PFN_vkCreate##n, PFN_vkDestroy##n>; \
      if (config.objects && !strcmp(name, "vkCreate" #n)) \
         O::driver_create = reinterpret_cast<PFN_vkCreate##n>(driver_gdpa(device, name)); \
      if (config.objects && !strcmp(name, "vkDestroy" #n)) \
         O::driver_destroy = reinterpret_cast<PFN_vkDestroy##n>(driver_gdpa(device, name)); \
      if (config.objects) { \
         REPLACE(Create##n, O::create); \
         REPLACE(Destroy##n, O::destroy); \
      } \
   }
   HOST_OBJECTS(X)
#undef X
#undef REPLACE
   return counted(name, driver_gdpa(device, name));
}

VkResult VKAPI_PTR enumerate_extensions(VkPhysicalDevice device, const char *layer, uint32_t *count, VkExtensionProperties *out)
{
   auto real = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
      driver_gipa(instance, "vkEnumerateDeviceExtensionProperties"));
   uint32_t have = 0;
   VkResult result = real(device, layer, &have, nullptr);
   if (result != VK_SUCCESS) return result;
   if (!out) { *count = have + 1; return VK_SUCCESS; }
   HOST_CHECK(*count == have + 1);
   result = real(device, layer, &have, out);
   out[have] = {VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME, 1};
   return result;
}

void VKAPI_PTR get_properties(VkPhysicalDevice device, VkPhysicalDeviceProperties2 *props)
{
   reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      driver_gipa(instance, "vkGetPhysicalDeviceProperties2"))(device, props);
   for (auto *s = static_cast<VkBaseOutStructure *>(props->pNext); s; s = s->pNext) {
      if (s->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES) continue;
      auto *id = reinterpret_cast<VkPhysicalDeviceIDProperties *>(s);
      memcpy(id->deviceLUID, &adapter_luid, sizeof(adapter_luid));
      id->deviceLUIDValid = VK_TRUE;
   }
}

VkResult VKAPI_PTR create_device(VkPhysicalDevice physical, const VkDeviceCreateInfo *info,
                                 const VkAllocationCallbacks *a, VkDevice *out)
{
   std::vector<const char *> extensions;
   for (uint32_t i = 0; i < info->enabledExtensionCount; i++)
      if (strcmp(info->ppEnabledExtensionNames[i], VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME))
         extensions.push_back(info->ppEnabledExtensionNames[i]);
   VkDeviceCreateInfo real = *info;
   real.enabledExtensionCount = extensions.size();
   real.ppEnabledExtensionNames = extensions.data();
   const VkResult result = reinterpret_cast<PFN_vkCreateDevice>(
      driver_gipa(instance, "vkCreateDevice"))(physical, &real, a, out);
   if (result == VK_SUCCESS) {
      driver_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(driver_gipa(instance, "vkGetDeviceProcAddr"));
      driver_submit = reinterpret_cast<PFN_vkQueueSubmit2>(driver_gdpa(*out, "vkQueueSubmit2"));
      if (hooks.transfer) create_marker(physical, *out);
      count_programs(info);
   }
   return result;
}

VkResult VKAPI_PTR create_instance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a, VkInstance *out)
{
   const VkResult result = reinterpret_cast<PFN_vkCreateInstance>(
      driver_gipa(nullptr, "vkCreateInstance"))(info, a, out);
   if (result == VK_SUCCESS) instance = *out;
   return result;
}

}

/* ------------------------------------------------------------------ */

void vulkan_configure(const VulkanConfig &value)
{
   config = value;
   if (library) return;
   library = dlopen(config.library, RTLD_NOW | RTLD_LOCAL);
   if (!library) {
      fprintf(stderr, "%s\n", dlerror());
      abort();
   }
   driver_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vk_icdGetInstanceProcAddr"));
   HOST_CHECK(driver_gipa);
}

void vulkan_latency(unsigned submissions) { config.latency = submissions; }
std::atomic<uint64_t> compiled[2];
bool compiled_by_uam(VkShaderEXT shader)
{
   std::lock_guard<std::mutex> lock(programs_lock);
   return programs.count(shader);
}

bool any_image(const std::function<bool(VkImage)> &wanted)
{
   std::lock_guard<std::mutex> lock(images_lock);
   return std::any_of(images.begin(), images.end(), wanted);
}

PFN_vkVoidFunction VKAPI_PTR get_instance_proc_addr(VkInstance i, const char *name)
{
#define REPLACE(n, function) \
   if (!strcmp(name, "vk" #n)) \
      return reinterpret_cast<PFN_vkVoidFunction>(static_cast<PFN_vk##n>(function))
   REPLACE(CreateInstance, create_instance);
   REPLACE(EnumerateDeviceExtensionProperties, enumerate_extensions);
   REPLACE(GetPhysicalDeviceProperties2, get_properties);
   REPLACE(CreateDevice, create_device);
   REPLACE(GetDeviceProcAddr, get_device_proc_addr);
#undef REPLACE
   return driver_gipa(i, name);
}

bool mapped_gpu_memory(const void *address)
{
   const auto at = reinterpret_cast<uintptr_t>(address);
   auto it = mappings.upper_bound(at);
   return it != mappings.begin() && at < (--it)->second;
}

const CallCount *call_counts(unsigned *count) { *count = CALLS; return counts; }
void reset_call_counts() { for (auto &c : counts) c.calls = 0; }

Fence *fence_create()
{
   auto *f = new Fence;
   for (size_t i = 0; i < fences.size(); i++) {
      if (!fences[i]) { fences[i] = f; f->handle = 0x40000000u + i; return f; }
   }
   f->handle = 0x40000000u + fences.size();
   fences.push_back(f);
   return f;
}
Fence *fence_from_handle(uint32_t handle)
{
   const uint32_t i = handle - 0x40000000u;
   return i < fences.size() ? fences[i] : nullptr;
}
void fence_destroy(uint32_t handle)
{
   Fence *f = fence_from_handle(handle);
   HOST_CHECK(f);
   for (const auto &w : render_queue) {
      for (const auto &p : w.waits) HOST_CHECK(p.first != f);
      for (const auto &p : w.signals) HOST_CHECK(p.first != f);
   }
   for (const auto &w : runtime_queue) HOST_CHECK(w.fence != f);
   fences[handle - 0x40000000u] = nullptr;
   delete f;
}
void runtime_signal(uint32_t handle, uint64_t value)
{
   Fence *f = fence_from_handle(handle);
   HOST_CHECK(f && value > f->queued);
   f->queued = value;
   runtime_queue.push_back({f, value, false});
   run_runtime_queue();
}
void runtime_wait(uint32_t handle, uint64_t value)
{
   Fence *f = fence_from_handle(handle);
   HOST_CHECK(f && value <= f->queued);
   runtime_queue.push_back({f, value, true});
   run_runtime_queue();
}

void complete_submissions(size_t owed)
{
   run_runtime_queue();
   while (render_queue.size() > owed) {
      const RenderWork &w = render_queue.front();
      for (const auto &p : w.waits)
         if (!reached(p.first, p.second)) return;
      if (hooks.completing) hooks.completing(w.number);
      for (const auto &p : w.signals)
         __atomic_store_n(&p.first->value, p.second, __ATOMIC_RELEASE);
      render_queue.pop_front();
      run_runtime_queue();
   }
}
size_t outstanding_submissions() { return render_queue.size(); }

void inject(Fault kind, const char *entry, unsigned after)
{
   fault = kind;
   fault_entry = entry;
   fault_after = after;
}

}
