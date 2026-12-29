/* SPDX-License-Identifier: MIT
 * Shader objects bypass Vulkan pipeline caches. Persist their opaque binaries
 * through Mesa's existing Win32 blob cache. Identical live programs may share
 * a handle within one device; the last owner retains the normal fence lifetime.
 */
#include "tgd3d_shader_shortcut.h"
#include "tgd3d_legacy9_shader.h"
#include "ir/ir.h"
#include "util/disk_cache.h"
#include "util/hex.h"
#include "util/mesa-blake3.h"

#include <algorithm>
#include <malloc.h>
#include <new>
#include <stdio.h>

namespace tgd3d {

/* Threads which compile shaders: how many of them, for how many shaders at
 * most, how large their stacks may get, and how often those who wait for them
 * look whether they still exist. */
static constexpr uint32_t MAX_SHADER_THREADS = 3, MAX_WAITING_SHADERS = 64;
static constexpr SIZE_T SHADER_THREAD_STACK = 2u * 1024 * 1024;
static constexpr DWORD SHADER_THREAD_POLL = 100;

disk_cache *create_shader_cache(const VkPhysicalDeviceShaderObjectPropertiesEXT &properties)
{
   char uuid[VK_UUID_SIZE * 2 + 1], driver[96];
   mesa_bytes_to_hex(uuid, properties.shaderBinaryUUID, VK_UUID_SIZE);
   /* This version describes tgd3d's descriptor/push-constant layout, not
    * Vulkan's opaque format. Bump it when that layout's semantics change. */
   snprintf(driver, sizeof(driver), "tgd3d-layout-1-%s-%u", uuid, properties.shaderBinaryVersion);
   return disk_cache_create_custom("tgd3d", driver, 0, "tgd3d-shader-objects", 128u * 1024 * 1024);
}

static constexpr size_t maxBinary = 16u * 1024 * 1024;

/* The linker identity covers both the UMD and its statically linked DXBC
 * converter. Unidentified toolchains take the normal compile path. */
extern "C" IMAGE_DOS_HEADER __ImageBase;
static const uint8_t *shader_build_id()
{
   const auto *base = reinterpret_cast<const uint8_t *>(&__ImageBase);
   const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + __ImageBase.e_lfanew);
   const auto &h = nt->OptionalHeader;
   if (h.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG) return nullptr;
   const auto &dir = h.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
   if (!dir.VirtualAddress || dir.VirtualAddress > h.SizeOfImage ||
       dir.Size > h.SizeOfImage - dir.VirtualAddress) return nullptr;
   const auto *entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY *>(base + dir.VirtualAddress);
   for (size_t i = 0; i < dir.Size / sizeof(*entries); i++) {
      const auto &entry = entries[i];
      if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || entry.SizeOfData < 24 ||
          !entry.AddressOfRawData || entry.AddressOfRawData > h.SizeOfImage - 24) continue;
      const uint8_t *cv = base + entry.AddressOfRawData;
      const uint8_t zero[16] = {};
      if (!memcmp(cv, "RSDS", 4) && memcmp(cv + 4, zero, sizeof(zero))) return cv + 4;
   }
   return nullptr;
}

static GraphicsShaderRecord reflection_record(const Shader &s)
{
   GraphicsShaderRecord r{};
   r.stage = s.stage;
   r.cbMask = s.cbMask; r.samplerMask = s.samplerMask;
   r.inputRegisters = s.inputRegisters; r.outputRegisters = s.outputRegisters;
   memcpy(r.srvMask, s.srvMask, sizeof(r.srvMask));
   memcpy(r.srvBufferMask, s.srvBufferMask, sizeof(r.srvBufferMask));
   r.uavMask = s.uavMask; r.uavBufferMask = s.uavBufferMask;
   r.tessIoMask = s.tessIoMask;
   r.inputControlPoints = s.inputControlPoints; r.tessDomain = s.tessDomain;
   r.groupSize = s.groupSize; r.bindingCount = s.bindings.size();
   r.samples = s.sampleKey >> 32;
   return r;
}

static constexpr unsigned maxBindings = D3D_CB_SLOTS + D3D_SAMPLER_SLOTS + D3D_SRV_SLOTS + 2 * D3D_UAV_SLOTS;
static constexpr size_t maxRecordBytes = sizeof(GraphicsShaderRecord) + D3D_SRV_SLOTS + 3 * maxBindings;
static constexpr size_t maxLegacyBytes = 16384;

/* Keep the compact form inline, including if the optional D3D9 reflection
 * cannot be allocated. A queued job owns both forms after the DDI returns. */
struct ShaderCacheRecord {
   uint8_t bytes[maxRecordBytes];
   size_t length = 0;
   std::vector<uint8_t> extended;

   bool empty() const { return !length; }
   const uint8_t *data() const { return extended.empty() ? bytes : extended.data(); }
   size_t size() const { return extended.empty() ? length : extended.size(); }
};

/* What it takes to generate the code of a program. The shader which asked for
 * it may be gone by then, so everything is in here or lives as long as the
 * device. Belongs to whoever has taken it from the queue, else to the lock. */
struct ShaderJob {
   VkShaderCreateInfoEXT info;            /* of ShaderProgram::code[0] */
   VkDescriptorSetLayout computeSet = VK_NULL_HANDLE;
   bool cached = false;                   /* there is a cache, and `key` is that of the binary */
   cache_key key, shortcut;
   ShaderCacheRecord record;              /* goes with `shortcut` unless it is empty */
   bool waiting = false;                  /* in the queue */
   ShaderProgram *previous = nullptr, *next = nullptr;
};

struct ShaderProgram {
   std::vector<uint8_t> metadata, code[2]; /* 0 SPIR-V, 1 native binary */
   uint64_t hash[2] = {};
   VkShaderEXT shader = VK_NULL_HANDLE;
   uint32_t references = 1;
   Stage stage = STAGE_VS;
   uint64_t sequence = 0;
   ShaderProgram *next = nullptr;
   std::unique_ptr<ShaderJob> job;         /* until there is a shader, or `result` tells why not */
   VkResult result = VK_SUCCESS;
};

/* One of the threads which compile may have been ended inside. */
static void lock_programs(Device *dev)
{
   if (TryAcquireSRWLockExclusive(&dev->shaderProgramsLock)) return;
   end_process_if_exiting();
   AcquireSRWLockExclusive(&dev->shaderProgramsLock);
}

struct ProgramLock {
   Device *dev;
   explicit ProgramLock(Device *d) : dev(d) { if (dev) lock_programs(dev); }
   ~ProgramLock() { if (dev) ReleaseSRWLockExclusive(&dev->shaderProgramsLock); }
   ProgramLock(const ProgramLock &) = delete;
   ProgramLock &operator=(const ProgramLock &) = delete;
};

static uint64_t program_hash(const std::vector<uint8_t> &metadata, unsigned type, const void *data, size_t size)
{
   blake3_hasher h; blake3_hash digest;
   _mesa_blake3_init(&h);
   _mesa_blake3_update(&h, metadata.data(), metadata.size());
   _mesa_blake3_update(&h, &type, sizeof(type));
   _mesa_blake3_update(&h, data, size);
   _mesa_blake3_final(&h, digest);
   uint64_t result; memcpy(&result, digest, sizeof(result)); return result;
}

static void unindex_program(Device *dev, ShaderProgram *program)
{
   for (unsigned i = 0; i < 2; i++) {
      if (program->code[i].empty()) continue;
      auto range = dev->shaderPrograms.equal_range(program->hash[i]);
      for (auto it = range.first; it != range.second;) {
         if (it->second == program) it = dev->shaderPrograms.erase(it);
         else ++it;
      }
   }
}

static void destroy_program(Device *dev, ShaderProgram *program)
{
   if (program->shader) {
      trace(TGD3D_TRACE_SHADER_PROGRAM, S_OK, UINT64_C(6) << 32 | program->stage, (uint64_t)program->shader);
      dev->vk.DestroyShaderEXT(dev->vkdev, program->shader, nullptr);
   }
   delete program;
}

static void enqueue_program(ShaderCompiler &compiler, ShaderProgram *program)
{
   ShaderJob &job = *program->job;
   job.previous = compiler.last;
   (job.previous ? job.previous->job->next : compiler.first) = program;
   compiler.last = program;
   job.waiting = true;
   ++compiler.waiting;
}

static void dequeue_program(ShaderCompiler &compiler, ShaderProgram *program)
{
   ShaderJob &job = *program->job;
   (job.previous ? job.previous->job->next : compiler.first) = job.next;
   (job.next ? job.next->job->previous : compiler.last) = job.previous;
   job.previous = job.next = nullptr;
   job.waiting = false;
   --compiler.waiting;
}

void release_shader_program(Device *dev, ShaderProgram *program, uint64_t sequence)
{
   ProgramLock lock(dev);
   program->sequence = std::max(program->sequence, sequence);
   assert(program->references);
   if (--program->references) return;
   unindex_program(dev, program);
   if (program->job ? program->job->waiting : !program->shader) {
      // No command can have used it.
      if (program->job) dequeue_program(dev->shaderCompiler, program);
      destroy_program(dev, program);
      return;
   }
   // No allocation on last release, including under host OOM. This list is
   // drained only by retire()'s existing completed value, or final idle proof.
   program->next = dev->retiredShaderPrograms;
   dev->retiredShaderPrograms = program;
   trace(TGD3D_TRACE_SHADER_PROGRAM, S_OK, UINT64_C(5) << 32 | program->stage, (uint64_t)program->shader);
}

void retire_shader_programs(Device *dev, uint64_t completed)
{
   ProgramLock lock(dev);
   for (ShaderProgram **link = &dev->retiredShaderPrograms; *link;) {
      ShaderProgram *p = *link;
      // A thread may still be compiling what nobody wants any more.
      if (p->job || p->sequence > completed) { link = &p->next; continue; }
      *link = p->next;
      destroy_program(dev, p);
   }
}

bool seal_shader_programs(Device *dev)
{
   ShaderCompiler &compiler = dev->shaderCompiler;
   ProgramLock lock(dev);
   dev->shaderProgramsClosed = true;
   while (ShaderProgram *program = compiler.first) {
      dequeue_program(compiler, program);
      program->job.reset();
      program->result = VK_ERROR_DEVICE_LOST;
   }
   /* Threads without work leave by themselves. They only touch this structure,
    * which stays as long as any of them, so nobody needs to wait for them: that
    * could take the lock of the loader, which the caller may hold. */
   WakeAllConditionVariable(&compiler.work);
   while (compiler.compiling)
      if (!SleepConditionVariableSRW(&compiler.done, &dev->shaderProgramsLock, SHADER_THREAD_POLL, 0) &&
          process_is_exiting())
         return false;
   return true;
}

void destroy_shader_programs(Device *dev)
{
   ProgramLock lock(dev);
   assert(dev->shaderProgramsClosed && !dev->retiredShaderPrograms);
   // Normal DDI teardown has already released all shaders. Also dispose any
   // remaining children after idle, never on the undrained-device path.
   while (!dev->shaderPrograms.empty()) {
      ShaderProgram *p = dev->shaderPrograms.begin()->second;
      unindex_program(dev, p);
      destroy_program(dev, p);
   }
}

static void encode_shader_record(ShaderCacheRecord &out, const GraphicsShaderShortcut *s, const cache_key binary);

/* The lock covers lookup, import and publication. Another creator can neither
 * duplicate the import nor observe an object whose export may still report
 * device loss: it finds a program with a job and no handle. There is no
 * cross-device or zero-ref index. */
class ProgramTransaction {
   Device *dev;
   ShaderProgramRequest *request;
   bool enabled;
   ProgramLock lock;
   std::vector<uint8_t> metadata, code[2];
   uint64_t hashes[2] = {};
   VkShaderEXT owned = VK_NULL_HANDLE;
   bool shared = false;

   void bytes(const void *p, size_t n) {
      const auto *b = static_cast<const uint8_t *>(p);
      if (n) metadata.insert(metadata.end(), b, b + n);
   }
   template<typename T> void value(T v) { bytes(&v, sizeof(v)); }
public:
   ProgramTransaction(Device *d, const VkShaderCreateInfoEXT &info, ShaderProgramRequest *r,
                      const GraphicsShaderShortcut *reflection = nullptr)
      : dev(d), request(r), enabled(r && d->adapter->vk.shaderProgramInterning && shader_build_id() &&
         !info.pNext && !info.pSpecializationInfo && !info.pushConstantRangeCount &&
         info.pName && !strcmp(info.pName, "main")), lock(enabled ? d : nullptr)
   {
      if (r) *r->program = nullptr;
      if (!enabled) return;
      const auto &caps = *dev->caps;
      const auto &vk = dev->adapter->vk;
      const auto &s = *r->source;
      // Format/layout version, device lifetime, module build, driver/compiler
      // identities, complete compilation options and reflection. Handles for
      // equivalent descriptor layouts are deliberately not semantic identity.
      value(uint32_t(1)); value(uint64_t(uintptr_t(dev))); value(uint64_t(uintptr_t(dev->vkdev)));
      bytes(shader_build_id(), 20);
      bytes(caps.deviceUUID, VK_UUID_SIZE); bytes(caps.driverUUID, VK_UUID_SIZE);
      bytes(vk.shaderBinaryUUID, VK_UUID_SIZE); value(vk.shaderBinaryVersion);
      const uint32_t options[] = {uint32_t(info.flags), uint32_t(info.stage), uint32_t(info.nextStage), info.setLayoutCount,
         uint32_t(s.stage), caps.apiVersion, caps.driverVersion, caps.cbSlots, caps.graphicsSetCount(),
         caps.graphicsUavSlots, caps.graphicsUavStages, caps.geometryShader, caps.tessellationShader,
         caps.roundRTE, caps.roundRTZ, caps.denormPreserve, caps.denormFlush, caps.zeroInfNanPreserve,
         caps.compute, caps.downlevelCompute, caps.transformFeedback, caps.scalarBlockLayout,
         D3D_CB_SLOTS, D3D_SRV_SLOTS, D3D_SAMPLER_SLOTS, D3D_UAV_SLOTS, SET1_STRIDE, binding_model(dev)};
      bytes(options, sizeof(options)); value(r->variant);
      value(uint32_t(r->capture != nullptr));
      if (r->capture) {
         value(uint32_t(r->capture->stride)); value(uint32_t(r->capture->discardRaster));
         value(uint64_t(r->capture->fields.size()));
         for (auto f : r->capture->fields) { value(f.reg); value(f.mask); value(f.offset); }
      }
      auto record = reflection ? reflection->record : reflection_record(s);
      memset(record.binaryKey, 0, sizeof(record.binaryKey)); // opaque bytes are compared below
      bytes(&record, sizeof(record));
      bytes(reflection ? reflection->srvKind : s.srvKind, D3D_SRV_SLOTS);
      const auto &bindings = reflection ? reflection->bindings : s.bindings;
      for (auto b : bindings) { value(b.binding); value(b.slot); value(uint32_t(b.type)); value(b.kind); }
   }
   ~ProgramTransaction() {
      if (owned) dev->vk.DestroyShaderEXT(dev->vkdev, owned, nullptr);
   }
   bool closed() const { return enabled && dev->shaderProgramsClosed; }
   bool find(VkShaderCodeTypeEXT type, const void *data, size_t size, VkShaderEXT *out) {
      if (!enabled) return false;
      unsigned i = type == VK_SHADER_CODE_TYPE_BINARY_EXT;
      hashes[i] = program_hash(metadata, i, data, size);
      auto range = dev->shaderPrograms.equal_range(hashes[i]);
      for (auto it = range.first; it != range.second; ++it) {
         ShaderProgram *p = it->second;
         if (p->metadata != metadata || p->code[i].size() != size ||
             memcmp(p->code[i].data(), data, size)) continue;
         if (p->references == UINT32_MAX) throw std::bad_alloc();
         ++p->references; *out = p->shader; *request->program = p; shared = true;
         trace(TGD3D_TRACE_SHADER_PROGRAM, S_OK, uint64_t(i + 3) << 32 | request->source->stage,
               (uint64_t)*out);
         return true;
      }
      const auto *b = static_cast<const uint8_t *>(data);
      code[i].assign(b, b + size);
      return false;
   }
   void forget_binary() { code[1].clear(); }
   /* Publishes the program and puts it into the queue: there is no code for it
    * yet. Null if only its creator can use this shader. */
   ShaderProgram *announce(const VkShaderCreateInfoEXT &info, const uint8_t *key,
                           const GraphicsShaderShortcut *shortcut) {
      if (!enabled || info.codeType != VK_SHADER_CODE_TYPE_SPIRV_EXT) return nullptr;
      std::unique_ptr<ShaderProgram> p(new ShaderProgram);
      p->job.reset(new ShaderJob);
      ShaderJob &job = *p->job;
      if (key) {
         job.cached = true; memcpy(job.key, key, sizeof(job.key));
         encode_shader_record(job.record, shortcut, key);
         if (!job.record.empty()) memcpy(job.shortcut, shortcut->key, sizeof(job.shortcut));
      }
      p->metadata = std::move(metadata); p->stage = request->source->stage;
      p->code[0] = std::move(code[0]); p->hash[0] = hashes[0];
      job.info = info; job.info.pCode = p->code[0].data();
      if (request->source->stage == STAGE_CS) { // see detach_shader_program()
         job.computeSet = *info.pSetLayouts; job.info.pSetLayouts = &job.computeSet;
      }
      dev->shaderPrograms.emplace(p->hash[0], p.get());
      enqueue_program(dev->shaderCompiler, p.get());
      return *request->program = p.release();
   }
   void created(VkShaderCodeTypeEXT type, VkShaderEXT shader) {
      if (enabled) owned = shader;
      if (request)
         trace(TGD3D_TRACE_SHADER_PROGRAM, S_OK,
               uint64_t(type == VK_SHADER_CODE_TYPE_BINARY_EXT ? 2 : 1) << 32 | request->source->stage,
               (uint64_t)shader);
   }
   VkResult finish(VkShaderEXT *out) {
      if (!enabled || shared) return VK_SUCCESS;
      std::unique_ptr<ShaderProgram> p(new ShaderProgram);
      p->metadata = std::move(metadata);
      p->shader = *out; p->stage = request->source->stage;
      for (unsigned i = 0; i < 2; i++) { p->code[i] = std::move(code[i]); p->hash[i] = hashes[i]; }
      try {
         for (unsigned i = 0; i < 2; i++)
            if (!p->code[i].empty()) dev->shaderPrograms.emplace(p->hash[i], p.get());
      } catch (...) {
         unindex_program(dev, p.get());
         throw;
      }
      *request->program = p.release(); owned = VK_NULL_HANDLE;
      return VK_SUCCESS;
   }
};

static VkResult import_binary(Device *dev, const VkShaderCreateInfoEXT &info,
                              const cache_key key, VkShaderEXT *shader, ProgramTransaction &program)
{
   disk_cache *cache = dev->adapter->vk.shaderCache;
   *shader = VK_NULL_HANDLE;
   size_t size = 0;
   bool outOfMemory = false;
   std::unique_ptr<void, decltype(&_aligned_free)> stored(
      disk_cache_get_aligned(cache, key, maxBinary, &size, &outOfMemory), _aligned_free);
   if (outOfMemory) return VK_ERROR_OUT_OF_HOST_MEMORY;
   if (stored && size && size <= maxBinary) {
      // A live complete-identity match skips both import preparations. A miss
      // retains the independent identity bytes owned by ProgramTransaction.
      if (program.find(VK_SHADER_CODE_TYPE_BINARY_EXT, stored.get(), size, shader)) return VK_SUCCESS;
      // The cache validates key/length/digest and reads directly into aligned,
      // immutable owned storage. NVK consumes it synchronously and retains
      // its own code/data; the temporary input never backs a shared program.
      assert(!((uintptr_t)stored.get() & 15));
      VkShaderCreateInfoEXT binary = info;
      binary.codeType = VK_SHADER_CODE_TYPE_BINARY_EXT;
      binary.codeSize = size;
      binary.pCode = stored.get();
      auto release = [](void *p) { ::operator delete(p); };
      std::unique_ptr<void, decltype(release)> copy(nullptr, release);
      const bool copyInput = !dev->adapter->vk.nativeShaderImport;
      if (copyInput) {
         // Same-binary reference path; maxBinary bounds size+15 on every ABI.
         try { copy.reset(::operator new(size + 15)); }
         catch (const std::bad_alloc &) { return VK_ERROR_OUT_OF_HOST_MEMORY; }
         void *aligned = reinterpret_cast<void *>((uintptr_t(copy.get()) + 15) & ~uintptr_t(15));
         memcpy(aligned, stored.get(), size);
         binary.pCode = aligned;
      }
      trace(TGD3D_TRACE_SHADER_IMPORT, S_OK, copyInput, size);
      VkResult result = dev->vk.CreateShadersEXT(dev->vkdev, 1, &binary, nullptr, shader);
      if (result == VK_SUCCESS) {
         program.created(binary.codeType, *shader);
         trace(TGD3D_TRACE_SHADER_CACHE, S_OK, 1, size);
         return result;
      }
      // Only an incompatible binary is a cache miss. OOM/device loss must
      // reach the original error path without eviction or another compile.
      if (result != VK_INCOMPATIBLE_SHADER_BINARY_EXT) return result;
      disk_cache_remove(cache, key);
   }
   program.forget_binary();
   return VK_INCOMPATIBLE_SHADER_BINARY_EXT;
}

using ResourceKind = dxbc_spv::ir::ResourceKind;
using PrimitiveType = dxbc_spv::ir::PrimitiveType;

VkResult create_compute_shader_layout(Device *dev, const std::vector<ShaderBinding> &bindings,
                                      VkDescriptorSetLayout &outSet, VkPipelineLayout &outLayout)
{
   std::vector<VkDescriptorSetLayoutBinding> entries;
   entries.reserve(bindings.size());
   for (const auto &b : bindings)
      entries.push_back({b.binding, b.type, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
   VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
   info.bindingCount = static_cast<uint32_t>(entries.size());
   info.pBindings = entries.data();
   DeferredReserveScope deferredReserve(dev, 2);
   if (!deferredReserve.ok())
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   VkDescriptorSetLayout set = VK_NULL_HANDLE;
   VkResult rc = dev->vk.CreateDescriptorSetLayout(dev->vkdev, &info, nullptr, &set);
   if (rc != VK_SUCCESS)
      return rc;
   VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   layout.setLayoutCount = 1;
   layout.pSetLayouts = &set;
   VkPipelineLayout pipeline = VK_NULL_HANDLE;
   rc = dev->vk.CreatePipelineLayout(dev->vkdev, &layout, nullptr, &pipeline);
   if (rc != VK_SUCCESS) {
      dev->vk.DestroyDescriptorSetLayout(dev->vkdev, set, nullptr);
      return rc;
   }
   deferredReserve.commit();
   outSet = set;
   outLayout = pipeline;
   return VK_SUCCESS;
}

static bool buffer_kind(uint32_t k)
{
   return k == uint32_t(ResourceKind::eBufferTyped) || k == uint32_t(ResourceKind::eBufferRaw) ||
          k == uint32_t(ResourceKind::eBufferStructured);
}

static uint32_t binding_number(Stage stage, VkDescriptorType type, uint32_t slot)
{
   if (stage != STAGE_CS) return graphics_uav_binding(stage, slot, type);
   switch (type) {
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return slot;
   case VK_DESCRIPTOR_TYPE_SAMPLER: return D3D_CB_SLOTS + slot;
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: return D3D_CB_SLOTS + D3D_SAMPLER_SLOTS + slot;
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return D3D_CB_SLOTS + D3D_SAMPLER_SLOTS + D3D_SRV_SLOTS + slot;
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return D3D_CB_SLOTS + D3D_SAMPLER_SLOTS + D3D_SRV_SLOTS + D3D_UAV_SLOTS + slot;
   default: return UINT32_MAX;
   }
}

static bool valid_record(const GraphicsShaderRecord &r, const uint8_t *kinds,
                         const std::vector<ShaderBinding> &bindings, const Shader &shader)
{
   const Stage stage = shader.stage;
   const auto &caps = *shader.dev->caps;
   const bool compute = stage == STAGE_CS;
   const bool tess = stage == STAGE_HS || stage == STAGE_DS;
   const unsigned cbLimit = compute ? D3D_CB_SLOTS : std::min<uint32_t>(caps.cbSlots, D3D_CB_SLOTS);
   const uint32_t samplesBits = PS_SAMPLES_BITS >> 32, coverageBit = PS_FORCED_SINGLE_COVERAGE_BIT >> 32;
   if (r.stage != stage || stage >= STAGE_COUNT || (r.samples & ~(samplesBits | coverageBit)) ||
       ((r.samples & samplesBits) && (r.samples & samplesBits) != samplesBits) || (stage != STAGE_PS && r.samples) ||
       r.bindingCount != bindings.size() || r.bindingCount > maxBindings ||
       (r.cbMask >> cbLimit) || (r.samplerMask >> D3D_SAMPLER_SLOTS) ||
       (r.inputRegisters >> 16) || (r.outputRegisters >> 8) ||
       (stage != STAGE_VS && r.inputRegisters) || (stage != STAGE_PS && r.outputRegisters) ||
       (compute ? !r.groupSize || r.groupSize > 1024 : r.groupSize != 0))
      return false;
   if (tess) {
      const auto domain = static_cast<PrimitiveType>(r.tessDomain);
      if (!caps.tessellationShader || (domain != PrimitiveType::eLines &&
          domain != PrimitiveType::eTriangles && domain != PrimitiveType::eQuads) ||
          r.inputControlPoints > 32 || (stage == STAGE_HS && !r.inputControlPoints)) return false;
   } else if (r.tessIoMask || r.inputControlPoints || r.tessDomain) return false;

   for (unsigned word = 0; word < 4; word++) {
      if (r.srvBufferMask[word] & ~r.srvMask[word]) return false;
      for (uint32_t bits = r.srvMask[word]; bits; bits &= bits - 1) {
         const unsigned bit = __builtin_ctz(bits);
         const uint8_t k = kinds[word * 32 + bit];
         if (k > uint32_t(ResourceKind::eImage3D) ||
             buffer_kind(k) != bool(r.srvBufferMask[word] & (1u << bit))) return false;
      }
   }

   uint64_t uavs = 0, buffers = 0, counters = 0;
   uint32_t cbs = 0, samplers = 0, srvs[4] = {};
   for (const auto &b : bindings) {
      if (b.binding != binding_number(stage, b.type, b.slot) || b.kind > uint32_t(ResourceKind::eImage3D))
         return false;
      switch (b.type) {
      case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
         if (!compute || b.slot >= D3D_CB_SLOTS || b.kind || (cbs & (1u << b.slot))) return false;
         cbs |= 1u << b.slot;
         break;
      case VK_DESCRIPTOR_TYPE_SAMPLER:
         if (!compute || b.slot >= D3D_SAMPLER_SLOTS || b.kind || (samplers & (1u << b.slot))) return false;
         samplers |= 1u << b.slot;
         break;
      case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
      case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: {
         if (!compute || b.slot >= D3D_SRV_SLOTS || kinds[b.slot] != b.kind ||
             (b.type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER) != buffer_kind(b.kind)) return false;
         const uint32_t bit = 1u << (b.slot % 32);
         if (srvs[b.slot / 32] & bit) return false;
         srvs[b.slot / 32] |= bit;
         break;
      }
      case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
      case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
         if (b.slot >= D3D_UAV_SLOTS || (!compute && (b.slot >= caps.graphicsUavSlots ||
             !(caps.graphicsUavStages & graphics_stage_flag(stage))))) return false;
         const uint64_t bit = UINT64_C(1) << b.slot;
         if (b.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            if (b.kind || (counters & bit)) return false;
            counters |= bit;
         } else {
            if ((uavs & bit) || (b.type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) != buffer_kind(b.kind))
               return false;
            uavs |= bit;
            if (buffer_kind(b.kind)) buffers |= bit;
         }
         break;
      }
      default: return false;
      }
   }
   if (counters & ~buffers) return false;
   if (compute)
      return !r.uavMask && !r.uavBufferMask && cbs == r.cbMask && samplers == r.samplerMask &&
             !memcmp(srvs, r.srvMask, sizeof(srvs));
   return uavs == r.uavMask && buffers == r.uavBufferMask;
}

static bool decode_record(GraphicsShaderShortcut &s, const uint8_t *bytes, size_t size)
{
   if (size < sizeof(s.record) || size > maxRecordBytes + maxLegacyBytes) return false;
   memcpy(&s.record, bytes, sizeof(s.record));
   const auto &r = s.record;
   unsigned kindCount = 0;
   for (uint32_t mask : r.srvMask) kindCount += __builtin_popcount(mask);
   const size_t tail = kindCount + 3u * r.bindingCount;
   if (r.bindingCount > maxBindings || size < sizeof(r) + tail)
      return false;
   const size_t rest = size - sizeof(r) - tail;
   if (rest && (!s.source->legacy || rest > maxLegacyBytes)) return false;
   const uint8_t *p = bytes + sizeof(r);
   memset(s.srvKind, 0, sizeof(s.srvKind));
   for (unsigned word = 0; word < 4; word++)
      for (uint32_t bits = r.srvMask[word]; bits; bits &= bits - 1)
         s.srvKind[word * 32 + __builtin_ctz(bits)] = *p++;
   s.bindings.clear();
   s.bindings.reserve(r.bindingCount);
   for (unsigned i = 0; i < r.bindingCount; i++, p += 3) {
      const auto type = static_cast<VkDescriptorType>(p[0]);
      s.bindings.push_back({binding_number(s.source->stage, type, p[1]), p[1], type, p[2]});
   }
   if (!valid_record(r, s.srvKind, s.bindings, *s.source)) return false;
   if (rest) {
      s.legacy = legacy9::reflection_from_bytes(s.source->legacy->stage(), p, rest);
      if (!s.legacy) return false;
   }
   return true;
}

bool lookup_graphics_shader(Shader *shader, uint64_t variant, const StreamOutput *capture,
                            const std::vector<uint8_t> &container, GraphicsShaderShortcut &s)
{
   s.source = nullptr;
   s.legacy.reset();
   auto &vk = shader->dev->adapter->vk;
   // A null-geometry SO passthrough has no bytecode object of its own.
   if (!vk.graphicsShaderShortcut || !vk.shaderCache || shader->soPassthrough || shader->stage >= STAGE_COUNT)
      return false;
   // Passthrough SO resolves captures against the active VS or DS. The
   // normalized DXBC signature omits the producer's stream selectors, so
   // leave nonzero selectors to the converter's capture_semantic checks.
   if (capture && !capture->fields.empty()) {
      for (const auto &out : shader->outputs)
         if (out.Stream) return false;
   }
   static const uint8_t *const build = shader_build_id();
   if (!build) return false;
   const auto &caps = *shader->dev->caps;
   const uint32_t options[] = {2, uint32_t(shader->stage), caps.cbSlots, caps.graphicsSetCount(),
      caps.graphicsUavSlots, caps.graphicsUavStages, caps.geometryShader, caps.tessellationShader,
      caps.roundRTE, caps.roundRTZ, caps.denormPreserve, caps.denormFlush, caps.zeroInfNanPreserve,
      caps.compute, caps.downlevelCompute, shader->stage == STAGE_DS && shader->reflected,
      D3D_SRV_SLOTS, D3D_SAMPLER_SLOTS, SET1_STRIDE, capture ? 1u : 0u, binding_model(shader->dev)};
   static const char domain[] = "tgd3d-initial-v2";
   blake3_hasher hash;
   _mesa_blake3_init(&hash);
   _mesa_blake3_update(&hash, domain, sizeof(domain));
   _mesa_blake3_update(&hash, build, 20); /* CodeView GUID and age */
   _mesa_blake3_update(&hash, options, sizeof(options));
   _mesa_blake3_update(&hash, &variant, sizeof(variant));
   if (capture) {
      const uint32_t so[] = {capture->stride, capture->discardRaster, uint32_t(capture->fields.size())};
      _mesa_blake3_update(&hash, so, sizeof(so));
      static_assert(sizeof(SoCapture) == 4);
      if (!capture->fields.empty())
         _mesa_blake3_update(&hash, capture->fields.data(), capture->fields.size() * sizeof(SoCapture));
   }
   _mesa_blake3_update(&hash, container.data(), container.size());
   blake3_hash digest;
   _mesa_blake3_final(&hash, digest);
   disk_cache_compute_key(vk.shaderCache, digest, sizeof(digest), s.key);
   s.source = shader;
   // The shared index is a hint. Collisions only lose shortcut coverage, and
   // a stale positive still has to read and validate the uniquely keyed blob.
   if (!disk_cache_has_key(vk.shaderCache, s.key)) return false;
   size_t size = 0;
   void *data = disk_cache_get(vk.shaderCache, s.key, &size);
   if (!data) return false;
   bool valid = false;
   try {
      valid = decode_record(s, static_cast<const uint8_t *>(data), size);
   } catch (const std::bad_alloc &) {
      // Optional metadata allocations have not touched the live shader.
   }
   free(data);
   return valid;
}

VkResult import_graphics_shader(GraphicsShaderShortcut &s, const VkShaderCreateInfoEXT &info,
                                VkShaderEXT *handle, ShaderProgramRequest *request)
{
   Shader &shader = *s.source;
   const auto &r = s.record;
   VkShaderCreateInfoEXT binary = info;
   VkDescriptorSetLayout set = VK_NULL_HANDLE;
   VkPipelineLayout pipeline = VK_NULL_HANDLE;
   VkResult result;
   *handle = VK_NULL_HANDLE;
   try {
      ProgramTransaction program(shader.dev, info, request, &s);
      if (program.closed()) return VK_ERROR_DEVICE_LOST;
      if (shader.stage == STAGE_CS && !shader.reflected) {
         VkResult rc = create_compute_shader_layout(shader.dev, s.bindings, set, pipeline);
         if (rc != VK_SUCCESS) return rc;
         binary.pSetLayouts = &set;
      }
      result = import_binary(shader.dev, binary, r.binaryKey, handle, program);
      if (result == VK_SUCCESS) result = program.finish(handle);
   } catch (const std::bad_alloc &) {
      result = VK_ERROR_OUT_OF_HOST_MEMORY;
      *handle = VK_NULL_HANDLE;
   }
   if (result != VK_SUCCESS) {
      if (pipeline) {
         shader.dev->vk.DestroyPipelineLayout(shader.dev->vkdev, pipeline, nullptr);
         unreserve_deferred(shader.dev, 1);
      }
      if (set) {
         shader.dev->vk.DestroyDescriptorSetLayout(shader.dev->vkdev, set, nullptr);
         unreserve_deferred(shader.dev, 1);
      }
      return result;
   }
   // Variants reuse the base object's reflection and device-owned layouts,
   // just as the normal converter does. New handles are installed only after import.
   if (!shader.reflected) {
      shader.cbMask = r.cbMask;
      shader.samplerMask = r.samplerMask;
      shader.inputRegisters = r.inputRegisters;
      shader.outputRegisters = r.outputRegisters;
      shader.sampleKey = uint64_t(r.samples) << 32;
      shader.uavMask = r.uavMask;
      shader.uavBufferMask = r.uavBufferMask;
      shader.inputControlPoints = r.inputControlPoints;
      shader.tessDomain = r.tessDomain;
      shader.groupSize = r.groupSize;
      memcpy(shader.srvMask, r.srvMask, sizeof(r.srvMask));
      memcpy(shader.srvBufferMask, r.srvBufferMask, sizeof(r.srvBufferMask));
      memcpy(shader.srvKind, s.srvKind, sizeof(shader.srvKind));
      shader.srvs_known();
      shader.usesTexelBuffers = r.srvBufferMask[0] || r.srvBufferMask[1] || r.srvBufferMask[2] || r.srvBufferMask[3];
      shader.bindings.swap(s.bindings);
      shader.computeSet = set;
      shader.computeLayout = pipeline;
      shader.reflected = true;
      if (s.legacy) shader.legacy->remember(s.legacy);
   }
   if (shader.stage == STAGE_HS || shader.stage == STAGE_DS) shader.tessIoMask = r.tessIoMask;
   trace(TGD3D_TRACE_GRAPHICS_SHADER_SHORTCUT, S_OK, shader.stage, 0);
   return result;
}

/* What lookup_graphics_shader() is to find for this shader once its code is in
 * the cache. Empty if there is nothing to keep. */
static void encode_shader_record(ShaderCacheRecord &out, const GraphicsShaderShortcut *s, const cache_key binary)
{
   if (!s || !s->source) return;
   const Shader &shader = *s->source;
   if (!shader.reflected || shader.bindings.size() > maxBindings || shader.groupSize > 1024 ||
       shader.inputControlPoints > 32 || shader.tessDomain > UINT8_MAX) return;
   GraphicsShaderRecord r{};
   memcpy(r.binaryKey, binary, sizeof(r.binaryKey));
   r.stage = shader.stage;
   r.cbMask = shader.cbMask;
   r.samplerMask = shader.samplerMask;
   r.inputRegisters = shader.inputRegisters;
   r.outputRegisters = shader.outputRegisters;
   r.samples = shader.sampleKey >> 32;
   memcpy(r.srvMask, shader.srvMask, sizeof(r.srvMask));
   memcpy(r.srvBufferMask, shader.srvBufferMask, sizeof(r.srvBufferMask));
   r.uavMask = shader.uavMask;
   r.uavBufferMask = shader.uavBufferMask;
   r.tessIoMask = shader.tessIoMask;
   r.inputControlPoints = shader.inputControlPoints;
   r.tessDomain = shader.tessDomain;
   r.groupSize = shader.groupSize;
   r.bindingCount = shader.bindings.size();
   if (!valid_record(r, shader.srvKind, shader.bindings, shader)) return;

   uint8_t *const bytes = out.bytes;
   memcpy(bytes, &r, sizeof(r));
   uint8_t *p = bytes + sizeof(r);
   for (unsigned word = 0; word < 4; word++)
      for (uint32_t bits = r.srvMask[word]; bits; bits &= bits - 1)
         *p++ = shader.srvKind[word * 32 + __builtin_ctz(bits)];
   for (const auto &b : shader.bindings) {
      *p++ = uint8_t(b.type);
      *p++ = uint8_t(b.slot);
      *p++ = uint8_t(b.kind);
   }

   out.length = size_t(p - bytes);
   auto &extended = out.extended;
   if (shader.legacy) {
      if (const auto reflection = shader.legacy->known_reflection()) {
         try {
            extended = legacy9::reflection_bytes(*reflection);
            if (extended.size() > maxLegacyBytes) extended.clear();
            if (!extended.empty()) extended.insert(extended.begin(), bytes, p);
         } catch (const std::bad_alloc &) {
            extended.clear();
         }
      }
   }
}

static void remember_graphics_shader(disk_cache *cache, const cache_key key, const ShaderCacheRecord &record)
{
   if (record.empty()) return;
   disk_cache_put(cache, key, record.data(), record.size(), nullptr);
   disk_cache_put_key(cache, key);
}

/* Compiles a shader. With a key the code goes into the cache, and the record of
 * the shader with it. `native` gets a copy if there is memory for one. */
static VkResult generate_shader(Device *dev, const VkShaderCreateInfoEXT &info, const uint8_t *key,
                                const cache_key shortcut, const ShaderCacheRecord &record,
                                VkShaderEXT *shader, std::vector<uint8_t> *native)
{
   const VkResult result = dev->vk.CreateShadersEXT(dev->vkdev, 1, &info, nullptr, shader);
   if (result != VK_SUCCESS) {
      *shader = VK_NULL_HANDLE;
      return result;
   }
   if (!key) return result;
   disk_cache *cache = dev->adapter->vk.shaderCache;
   size_t size = 0;
   VkResult exported = dev->vk.GetShaderBinaryDataEXT(dev->vkdev, *shader, &size, nullptr);
   if (exported == VK_SUCCESS && size && size <= maxBinary) {
      const size_t capacity = size;
      std::unique_ptr<void, decltype(&_aligned_free)> binary(_aligned_malloc(capacity, 16), _aligned_free);
      if (binary) {
         exported = dev->vk.GetShaderBinaryDataEXT(dev->vkdev, *shader, &size, binary.get());
         if (exported == VK_SUCCESS && size && size <= capacity) {
            const auto *bytes = static_cast<const uint8_t *>(binary.get());
            try {
               if (native) native->assign(bytes, bytes + size);
            } catch (const std::bad_alloc &) {
               native->clear();
            }
            /* The cache copies the bytes before queueing its low-priority
             * writer. Neither a VkDevice nor a runtime callback is retained. */
            disk_cache_put(cache, key, binary.get(), size, nullptr);
            remember_graphics_shader(cache, shortcut, record);
            trace(TGD3D_TRACE_SHADER_CACHE, S_OK, 2, size);
         }
      }
   }
   if (exported == VK_ERROR_DEVICE_LOST) {
      /* The new object has never been submitted. Cache export is optional,
       * but discovering device loss must not turn into successful creation. */
      dev->vk.DestroyShaderEXT(dev->vkdev, *shader, nullptr);
      *shader = VK_NULL_HANDLE;
      return exported;
   }
   return result;
}

/* Generates the code of a program which is not in the queue but counted in
 * ShaderCompiler::compiling. Without the lock: nobody else touches the job. */
static VkResult compile_program(Device *dev, ShaderProgram *program)
{
   ShaderCompiler &compiler = dev->shaderCompiler;
   const ShaderJob &job = *program->job;
   VkShaderEXT shader = VK_NULL_HANDLE;
   std::vector<uint8_t> native;
   VkResult result = generate_shader(dev, job.info, job.cached ? job.key : nullptr, job.shortcut, job.record,
                                     &shader, &native);
   if (shader)
      trace(TGD3D_TRACE_SHADER_PROGRAM, S_OK, UINT64_C(1) << 32 | program->stage, (uint64_t)shader);
   else if (result == VK_SUCCESS)
      result = VK_ERROR_UNKNOWN;
   const uint64_t hash = native.empty() ? 0 : program_hash(program->metadata, 1, native.data(), native.size());

   ProgramLock lock(dev);
   program->shader = shader;
   program->result = result;
   if (!shader) {
      // The next one who creates such a shader tries again.
      unindex_program(dev, program);
   } else if (program->references && !native.empty()) {
      try {
         dev->shaderPrograms.emplace(hash, program);
         program->hash[1] = hash;
         program->code[1] = std::move(native);
      } catch (const std::bad_alloc &) {
         // Then only its SPIR-V leads to it.
      }
   }
   program->job.reset();
   --compiler.compiling;
   WakeAllConditionVariable(&compiler.done);
   return result;
}

static DWORD WINAPI shader_thread(void *context)
{
   Device *dev = static_cast<Device *>(context);
   ShaderCompiler &compiler = dev->shaderCompiler;
   AcquireSRWLockExclusive(&dev->shaderProgramsLock);
   for (;;) {
      if (ShaderProgram *program = compiler.first) {
         dequeue_program(compiler, program);
         ++compiler.compiling;
         ReleaseSRWLockExclusive(&dev->shaderProgramsLock);
         const uint64_t phase = UINT64_C(3) << 32 | program->stage, identity = (uintptr_t)program;
         trace(TGD3D_TRACE_SHADER_PHASE, E_PENDING, phase, identity);
         const VkResult result = compile_program(dev, program);
         trace(TGD3D_TRACE_SHADER_PHASE, shader_compile_status(result), phase, identity);
         AcquireSRWLockExclusive(&dev->shaderProgramsLock);
         continue;
      }
      if (dev->shaderProgramsClosed) break;
      ++compiler.idle;
      const bool woken = SleepConditionVariableSRW(&compiler.work, &dev->shaderProgramsLock, compiler.linger, 0);
      --compiler.idle;
      if (!woken && !compiler.first) break;
   }
   --compiler.threads;
   ReleaseSRWLockExclusive(&dev->shaderProgramsLock);
   if (InterlockedDecrement(&dev->ddiRefs) == 0)
      delete dev;
   FreeLibraryAndExitThread(reinterpret_cast<HMODULE>(&__ImageBase), 0);
   return 0;
}

/* The thread keeps the device structure and this module until it has left them. */
static void start_shader_thread(Device *dev)
{
   HMODULE module;
   if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&__ImageBase), &module))
      return;
   InterlockedIncrement(&dev->ddiRefs);
   ++dev->shaderCompiler.threads;
   if (const HANDLE thread = CreateThread(nullptr, SHADER_THREAD_STACK, shader_thread, dev,
                                          STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)) {
      CloseHandle(thread);
      return;
   }
   --dev->shaderCompiler.threads;
   InterlockedDecrement(&dev->ddiRefs);
   FreeLibrary(module);
}

/* Tells the threads of a program in the queue. False if whoever put it there
 * had better compile it, because there is no thread or they are so far behind. */
static bool leave_to_threads(Device *dev)
{
   ShaderCompiler &compiler = dev->shaderCompiler;
   if (compiler.waiting > MAX_WAITING_SHADERS) return false;
   if (compiler.idle < compiler.waiting && compiler.threads < compiler.limit) start_shader_thread(dev);
   if (!compiler.threads) return false;
   WakeConditionVariable(&compiler.work);
   return true;
}

uint32_t shader_compiler_threads(const Adapter *adapter, bool allowed)
{
   using Threads = VulkanAdapter::ShaderThreads;
   const VulkanAdapter &vk = adapter->vk;
   // The environment cannot grant permission withheld by the application.
   if (!allowed || vk.shaderThreads == Threads::Never || !vk.shaderProgramInterning || !shader_build_id())
      return 0;
   DWORD_PTR process = 0, system = 0;
   if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system) || !process)
      return 0;
   // One processor is for the thread which creates the shaders.
   return std::min<uint32_t>(__builtin_popcountll(process) - 1, MAX_SHADER_THREADS);
}

VkResult finish_shader_program(Device *dev, ShaderProgram *program, VkShaderEXT *shader)
{
   ShaderCompiler &compiler = dev->shaderCompiler;
   *shader = VK_NULL_HANDLE;
   lock_programs(dev);
   VkResult result = VK_SUCCESS;
   while (program->job && result == VK_SUCCESS) {
      if (program->job->waiting) {
         dequeue_program(compiler, program);
         ++compiler.compiling;
         ReleaseSRWLockExclusive(&dev->shaderProgramsLock);
         compile_program(dev, program);
         AcquireSRWLockExclusive(&dev->shaderProgramsLock);
      } else if (!SleepConditionVariableSRW(&compiler.done, &dev->shaderProgramsLock, SHADER_THREAD_POLL, 0) &&
                 process_is_exiting()) {
         result = VK_ERROR_DEVICE_LOST; // its thread was ended in the middle of it
      }
   }
   if (!program->job) {
      result = program->result;
      *shader = program->shader;
   }
   ReleaseSRWLockExclusive(&dev->shaderProgramsLock);
   return result;
}

void detach_shader_program(Device *dev, ShaderProgram *program)
{
   {
      ProgramLock lock(dev);
      if (!program->job) return;
      if (program->job->waiting && program->references == 1) {
         // Cancel before unlocking. Neither a worker nor another creator may
         // take the job with this layout between detach and the final release.
         dequeue_program(dev->shaderCompiler, program);
         unindex_program(dev, program);
         program->job.reset();
         program->result = VK_ERROR_UNKNOWN; // cancelled, only release remains
         return;
      }
   }
   VkShaderEXT shader;
   finish_shader_program(dev, program, &shader);
}

/* Hash SPIR-V after reflection/conversion so all float controls, IO
 * classes, dual-source outputs and resource mappings enter the key.
 * Layout handles are device-local and must never be hashed or persisted. */
static void binary_cache_key(const Device *dev, const VkShaderCreateInfoEXT &info, const Shader *compute, cache_key key)
{
   assert(info.codeType == VK_SHADER_CODE_TYPE_SPIRV_EXT && !info.pNext &&
          !info.pSpecializationInfo && !info.pushConstantRangeCount &&
          info.setLayoutCount == (compute ? 1u : dev->caps->graphicsSetCount()) && !strcmp(info.pName, "main"));
   const uint32_t state[] = {info.flags, info.stage, info.nextStage,
      info.setLayoutCount, dev->caps->cbSlots, D3D_SRV_SLOTS, D3D_SAMPLER_SLOTS, SET1_STRIDE, binding_model(dev)};
   blake3_hasher hash;
   _mesa_blake3_init(&hash);
   _mesa_blake3_update(&hash, state, sizeof(state));
   if (!compute && dev->caps->tessellationShader) {
      const uint32_t stages = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
      _mesa_blake3_update(&hash, &stages, sizeof(stages));
   }
   if (compute) {
      for (const ShaderBinding &b : compute->bindings) {
         const uint32_t layout[] = {b.binding, static_cast<uint32_t>(b.type)};
         _mesa_blake3_update(&hash, layout, sizeof(layout));
      }
   } else if (dev->caps->graphicsUavSlots) {
      // Version two shares buffer and counter descriptors among graphics stages.
      const uint32_t layout[] = {2, dev->caps->graphicsUavSlots, dev->caps->graphicsUavStages};
      _mesa_blake3_update(&hash, layout, sizeof(layout));
   }
   _mesa_blake3_update(&hash, info.pCode, info.codeSize);
   blake3_hash digest;
   _mesa_blake3_final(&hash, digest);
   disk_cache_compute_key(dev->adapter->vk.shaderCache, digest, sizeof(digest), key);
}

VkResult create_shader_cached(Device *dev, const VkShaderCreateInfoEXT &info, VkShaderEXT *shader,
                              const Shader *compute, const GraphicsShaderShortcut *shortcut,
                              ShaderProgramRequest *request) try
{
   *shader = VK_NULL_HANDLE;
   ShaderProgram *pending;
   {
      ProgramTransaction program(dev, info, request);
      if (program.closed()) return VK_ERROR_DEVICE_LOST;
      if (program.find(info.codeType, info.pCode, info.codeSize, shader)) {
         if (*shader || request->background) return VK_SUCCESS;
         pending = *request->program;
      } else {
         disk_cache *cache = dev->adapter->vk.shaderCache;
         cache_key key;
         if (cache) {
            binary_cache_key(dev, info, compute, key);
            const VkResult cached = import_binary(dev, info, key, shader, program);
            if (cached == VK_SUCCESS) {
               if (shortcut) {
                  ShaderCacheRecord record;
                  encode_shader_record(record, shortcut, key);
                  remember_graphics_shader(cache, shortcut->key, record);
               }
               return program.finish(shader);
            }
            if (cached != VK_INCOMPATIBLE_SHADER_BINARY_EXT) return cached;
            trace(TGD3D_TRACE_SHADER_CACHE, S_OK, 0, 0);
         }
         pending = program.announce(info, cache ? key : nullptr, shortcut);
         if (!pending) {
            ShaderCacheRecord record;
            if (cache) encode_shader_record(record, shortcut, key);
            const VkResult result = generate_shader(dev, info, cache ? key : nullptr, shortcut ? shortcut->key : nullptr,
               record, shader, nullptr);
            if (result != VK_SUCCESS) return result;
            program.created(info.codeType, *shader);
            return program.finish(shader);
         }
         if (request->background && leave_to_threads(dev)) return VK_SUCCESS;
      }
   }
   /* Not under the lock: compiling takes long, and the threads want to publish. */
   const VkResult result = finish_shader_program(dev, pending, shader);
   if (result != VK_SUCCESS) {
      release_shader_program(dev, pending, 0);
      *request->program = nullptr;
   }
   return result;
} catch (const std::bad_alloc &) {
   *shader = VK_NULL_HANDLE;
   return VK_ERROR_OUT_OF_HOST_MEMORY;
}

}
