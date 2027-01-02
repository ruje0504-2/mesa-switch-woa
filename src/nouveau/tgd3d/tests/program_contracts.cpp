/* SPDX-License-Identifier: MIT
 * Production interning/creation/retirement with a counting Vulkan backend.
 * No GPU execution; native image acceptance is a separate hardware fixture.
 */
#include "tgd3d_shader_shortcut.h"
#include "gallium/targets/d3d10umd/tests/tri_vs_4_0.h"
#include <atomic>
#include <climits>
#include <condition_variable>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <cstdio>
#include <cstdlib>
#ifdef __linux__
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef __linux__
namespace host {
extern bool exiting;
extern unsigned processors;
extern std::atomic<int> driver_threads, thread_handles, module_references, thread_budget;
extern std::atomic<unsigned> late_wakes;
extern std::atomic<uint64_t> trace_events[128];
void trace_control(uint8_t level, uint64_t keyword);
}
#endif

using namespace tgd3d;
int program_fail_new_after(int count);
long program_live_allocations();
long program_own_allocations();
static std::atomic<unsigned> checks, creates, imports, destroys;
static VkResult backendResult = VK_SUCCESS, exportResult = VK_SUCCESS;
static uint64_t completed;
static const uint32_t spv[] = {0x07230203, 0x10000, 0, 8, 0};
static const uint32_t binary[] = {0x12345678, 1, 2, 3, 4, 5, 6, 7};
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr, "%s:%u: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

struct Fixture {
   Adapter adapter;
   Device dev;
   Shader source;
   VkShaderCreateInfoEXT info{VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT};
   Fixture() {
      dev.adapter = &adapter; dev.caps = &adapter.vk.caps;
      dev.vkdev = (VkDevice)(uintptr_t)1;
      dev.fence = (VkSemaphore)(uintptr_t)1;
      adapter.vk.caps.cbSlots = D3D_CB_SLOTS;
      adapter.vk.shaderProgramInterning = true;
      source.dev = &dev; source.reflected = true;
      info.stage = VK_SHADER_STAGE_VERTEX_BIT; info.nextStage = VK_SHADER_STAGE_FRAGMENT_BIT;
      info.codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT; info.codeSize = sizeof(spv); info.pCode = spv;
      info.setLayoutCount = SET_COUNT; info.pSetLayouts = dev.setLayouts; info.pName = "main";
      dev.vk.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT *info,
                                  const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
         CHECK(count == 1); *out = VK_NULL_HANDLE;
         if (backendResult != VK_SUCCESS) return backendResult;
         if (info->codeType == VK_SHADER_CODE_TYPE_BINARY_EXT) {
            ++imports; CHECK(!((uintptr_t)info->pCode & 15));
            CHECK(info->codeSize == sizeof(binary) && !memcmp(info->pCode, binary, sizeof(binary)));
         }
         *out = (VkShaderEXT)(uintptr_t)(++creates);
         return VK_SUCCESS;
      };
      dev.vk.GetShaderBinaryDataEXT = [](VkDevice, VkShaderEXT h, size_t *size, void *data) VKAPI_CALL {
         CHECK(h);
         if (exportResult != VK_SUCCESS) return exportResult;
         if (data) { CHECK(*size >= sizeof(binary)); memcpy(data, binary, sizeof(binary)); }
         *size = sizeof(binary); return VK_SUCCESS;
      };
      dev.vk.DestroyShaderEXT = [](VkDevice, VkShaderEXT h, const VkAllocationCallbacks *) VKAPI_CALL {
         CHECK(h); ++destroys;
      };
      dev.vk.GetSemaphoreCounterValue = [](VkDevice, VkSemaphore, uint64_t *out) VKAPI_CALL {
         *out = completed; return VK_SUCCESS;
      };
      dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT) APIENTRY { CHECK(false); };
   }
   ~Fixture() { CHECK(dev.shaderPrograms.empty() && !dev.retiredShaderPrograms); adapter.vk.close(); }
   VkResult create(ShaderProgram **program, VkShaderEXT *handle, uint64_t variant = 0,
                   const StreamOutput *so = nullptr) {
      ShaderProgramRequest request{&source, variant, so, program};
      return create_shader_cached(&dev, info, handle, source.stage == STAGE_CS ? &source : nullptr,
                                  nullptr, &request);
   }
   void release(ShaderProgram *p, uint64_t seq = 0) { release_shader_program(&dev, p, seq); }
   void drain() { retire(&dev, true); }
};

static void program_keys_and_lifetime()
{
   Fixture f;
   ShaderProgram *a, *b; VkShaderEXT ha, hb;
   const unsigned before = creates;
   CHECK(f.create(&a, &ha) == VK_SUCCESS);
   CHECK(f.create(&b, &hb) == VK_SUCCESS && a == b && ha == hb && creates == before + 1);
   // Releasing the earlier user does not enqueue or destroy a live program.
   f.release(a, 10); CHECK(!f.dev.retiredShaderPrograms);
   f.release(b, 7); CHECK(f.dev.shaderPrograms.empty());
   const unsigned oldDestroyed = destroys;
   completed = 9; retire(&f.dev); CHECK(destroys == oldDestroyed);
   // A zero-ref program cannot be resurrected while its old commands retire.
   CHECK(f.create(&a, &ha) == VK_SUCCESS && creates == before + 2);
   completed = 10; retire(&f.dev); CHECK(destroys == oldDestroyed + 1);
   auto separate = [&](uint64_t variant = 0, const StreamOutput *so = nullptr) {
      CHECK(f.create(&b, &hb, variant, so) == VK_SUCCESS && b != a && hb != ha);
      f.release(b); f.drain();
   };
   separate(1);
   separate(UINT64_C(3) << 32); // PS four-sample storage must not alias single-sample identity
   separate(UINT64_C(7) << 32);
   StreamOutput so; so.stride = 4; so.fields = {{0, 1, 0}}; separate(0, &so);
   ++f.adapter.vk.shaderBinaryUUID[0]; separate(); --f.adapter.vk.shaderBinaryUUID[0];
   ++f.adapter.vk.shaderBinaryVersion; separate(); --f.adapter.vk.shaderBinaryVersion;
   ++f.adapter.vk.caps.driverUUID[0]; separate(); --f.adapter.vk.caps.driverUUID[0];
   f.adapter.vk.caps.roundRTZ = true; separate(); f.adapter.vk.caps.roundRTZ = false;
   ++f.adapter.vk.caps.cbSlots; separate(); --f.adapter.vk.caps.cbSlots;
   f.dev.vk.Binding.owner = reinterpret_cast<VkDevice>(uintptr_t(1)); // constant buffers without a set object
   separate(); f.dev.vk.Binding.owner = VK_NULL_HANDLE;
   f.source.cbMask = 1; separate(); f.source.cbMask = 0;
   f.source.srvKind[0] = 5; separate(); f.source.srvKind[0] = 0;
   f.info.nextStage |= VK_SHADER_STAGE_GEOMETRY_BIT; separate(); f.info.nextStage = VK_SHADER_STAGE_FRAGMENT_BIT;
   f.info.flags = VK_SHADER_CREATE_LINK_STAGE_BIT_EXT; separate(); f.info.flags = 0;
   f.source.bindings = {{1, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0}}; separate(); f.source.bindings.clear();
   uint32_t changed[5]; memcpy(changed, spv, sizeof(spv)); ++changed[3];
   f.info.pCode = changed; separate(); f.info.pCode = spv;
   CHECK(f.create(&b, &hb) == VK_SUCCESS && a == b); f.release(b);
   // Simulate a digest collision by placing a different complete key in the
   // same bucket. Production lookup must still compare metadata and bytes.
   uint64_t hashA = f.dev.shaderPrograms.begin()->first;
   f.info.pCode = changed; CHECK(f.create(&b, &hb) == VK_SUCCESS);
   for (auto it = f.dev.shaderPrograms.begin(); it != f.dev.shaderPrograms.end();)
      if (it->second == a) it = f.dev.shaderPrograms.erase(it); else ++it;
   f.dev.shaderPrograms.emplace(hashA, b);
   f.info.pCode = spv; ShaderProgram *c; VkShaderEXT hc;
   CHECK(f.create(&c, &hc) == VK_SUCCESS && c != b && hc != hb);
   // emplace can rehash; find the injected pair again instead of retaining its iterator.
   auto range = f.dev.shaderPrograms.equal_range(hashA);
   for (auto it = range.first; it != range.second;) {
      if (it->second == b) it = f.dev.shaderPrograms.erase(it); else ++it;
   }
   f.release(a); f.release(b); f.release(c); f.drain();
   Fixture other; ShaderProgram *p; VkShaderEXT h;
   CHECK(f.create(&a, &ha) == VK_SUCCESS && other.create(&p, &h) == VK_SUCCESS && p != a && h != ha);
   other.release(p); other.drain(); f.release(a); f.drain();
}

static void program_concurrency_and_failures()
{
   Fixture f;
   constexpr unsigned n = 8;
   ShaderProgram *programs[n]{}; VkShaderEXT handles[n]{};
   const unsigned before = creates;
   std::thread workers[n];
   for (unsigned i = 0; i < n; i++)
      workers[i] = std::thread([&, i]() { CHECK(f.create(&programs[i], &handles[i]) == VK_SUCCESS); });
   for (auto &t : workers) t.join();
   CHECK(creates == before + 1);
   for (unsigned i = 0; i < n; i++) { CHECK(programs[i] == programs[0]); f.release(programs[i], i); }
   completed = n - 2; const unsigned prior = destroys; retire(&f.dev); CHECK(destroys == prior);
   completed = n - 1; retire(&f.dev); CHECK(destroys == prior + 1);
   for (auto result : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_DEVICE_LOST}) {
      backendResult = result; ShaderProgram *p; VkShaderEXT h;
      CHECK(f.create(&p, &h) == result && !p && !h && f.dev.shaderPrograms.empty());
   }
   backendResult = VK_SUCCESS;
   unsigned oomPoints = 0;
   for (int i = 0; i < 64; i++) {
      Fixture fresh; ShaderProgram *p; VkShaderEXT h;
      const unsigned c = creates, d = destroys;
      program_fail_new_after(i);
      VkResult result = fresh.create(&p, &h);
      program_fail_new_after(-1);
      if (result == VK_SUCCESS) {
         // Last release needs no heap allocation, even when the next new fails.
         program_fail_new_after(0); fresh.release(p); program_fail_new_after(-1);
         fresh.drain(); break;
      }
      ++oomPoints;
      CHECK(result == VK_ERROR_OUT_OF_HOST_MEMORY && !p && !h && fresh.dev.shaderPrograms.empty());
      CHECK(creates - c == destroys - d);
   }
   CHECK(oomPoints >= 4 && oomPoints < 64);
   ShaderProgram *p; VkShaderEXT h;
   CHECK(f.create(&p, &h) == VK_SUCCESS);
   f.release(p, 2); f.dev.lost = DXGI_ERROR_DEVICE_REMOVED;
   completed = 100; retire(&f.dev); CHECK(f.dev.retiredShaderPrograms);
   f.drain(); f.dev.lost = S_OK;
   CHECK(f.create(&p, &h) == VK_SUCCESS);
   seal_shader_programs(&f.dev);
   ShaderProgram *rejected; VkShaderEXT rejectedHandle;
   CHECK(f.create(&rejected, &rejectedHandle) == VK_ERROR_DEVICE_LOST && !rejected && !rejectedHandle);
   f.release(p); f.drain(); destroy_shader_programs(&f.dev);
   // Reuse the same storage for a new device lifetime: the old index is gone.
   alignas(Fixture) uint8_t storage[sizeof(Fixture)];
   auto *one = new (storage) Fixture;
   CHECK(one->create(&p, &h) == VK_SUCCESS); VkShaderEXT old = h;
   one->release(p); one->drain(); one->~Fixture();
   auto *two = new (storage) Fixture;
   CHECK(two->create(&p, &h) == VK_SUCCESS && h != old);
   two->release(p); two->drain(); two->~Fixture();
   std::printf("PASS: program concurrency, %u allocation-failure points, device loss/seal/generation and fence retirement\n", oomPoints);
}

static void program_binary_alias(bool directImport)
{
   Fixture f;
   f.adapter.vk.nativeShaderImport = directImport;
   VkPhysicalDeviceShaderObjectPropertiesEXT props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_PROPERTIES_EXT};
   const uint64_t unique = (uint64_t(GetCurrentProcessId()) << 32) | GetTickCount();
   memcpy(props.shaderBinaryUUID, &unique, sizeof(unique)); props.shaderBinaryVersion = 22 + directImport;
   f.adapter.vk.shaderCache = create_shader_cache(props); CHECK(f.adapter.vk.shaderCache);
   f.adapter.vk.graphicsShaderShortcut = true;
   const std::vector<uint8_t> source = {'D', 'X', 'B', 'C', 22};
   GraphicsShaderShortcut shortcut;
   CHECK(!lookup_graphics_shader(&f.source, 0, nullptr, source, shortcut));
   ShaderProgram *a, *b; VkShaderEXT ha, hb;
   ShaderProgramRequest request{&f.source, 0, nullptr, &a};
   const unsigned oldImports = imports, oldCreates = creates;
   CHECK(create_shader_cached(&f.dev, f.info, &ha, nullptr, &shortcut, &request) == VK_SUCCESS);
   disk_cache_wait_for_idle(f.adapter.vk.shaderCache);
   Shader second; second.dev = &f.dev;
   request.source = &second; request.program = &b;
   CHECK(lookup_graphics_shader(&second, 0, nullptr, source, shortcut));
   CHECK(import_graphics_shader(shortcut, f.info, &hb, &request) == VK_SUCCESS);
   CHECK(a == b && ha == hb && second.reflected && imports == oldImports && creates == oldCreates + 1);
   f.release(a); f.release(b); f.drain();
   second.reflected = false;
   CHECK(lookup_graphics_shader(&second, 0, nullptr, source, shortcut));
   CHECK(import_graphics_shader(shortcut, f.info, &hb, &request) == VK_SUCCESS && imports == oldImports + 1);
   f.release(b); f.drain();
   // The integrated import must unwind both its temporary input and the
   // program publication transaction, including the extra-copy reference.
   unsigned oomPoints = 0;
   for (int i = 0; i < 64; i++) {
      second.reflected = false;
      CHECK(lookup_graphics_shader(&second, 0, nullptr, source, shortcut));
      const unsigned c = creates, d = destroys;
      program_fail_new_after(i);
      VkResult result = import_graphics_shader(shortcut, f.info, &hb, &request);
      program_fail_new_after(-1);
      if (result == VK_SUCCESS) { f.release(b); f.drain(); break; }
      ++oomPoints;
      CHECK(result == VK_ERROR_OUT_OF_HOST_MEMORY && !b && !hb && f.dev.shaderPrograms.empty());
      CHECK(creates - c == destroys - d);
   }
   CHECK(oomPoints >= 4 && oomPoints < 64);
   std::printf("PASS: interned binary %s input, %u allocation-failure points and exact cleanup\n",
               directImport ? "direct" : "copied", oomPoints);
   // What cannot be compiled has no code to keep.
   disk_cache_remove(f.adapter.vk.shaderCache, shortcut.record.binaryKey);
   request.source = &f.source;
   backendResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   CHECK(create_shader_cached(&f.dev, f.info, &hb, nullptr, nullptr, &request) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
   CHECK(!hb && !b && f.dev.shaderPrograms.empty()); backendResult = VK_SUCCESS;
   // An export failure must never publish a half-created program.
   exportResult = VK_ERROR_DEVICE_LOST;
   CHECK(create_shader_cached(&f.dev, f.info, &hb, nullptr, nullptr, &request) == VK_ERROR_DEVICE_LOST);
   CHECK(!hb && !b && f.dev.shaderPrograms.empty()); exportResult = VK_SUCCESS;
}

static uint32_t u32(const BYTE *p) { uint32_t v; memcpy(&v, p, 4); return v; }
/* What the runtime hands over for a real vertex shader. */
struct VertexShader {
   std::vector<UINT> tokens;
   std::vector<D3D10DDIARG_SIGNATURE_ENTRY> input, output;
   D3D10DDIARG_STAGE_IO_SIGNATURES sig;
   VertexShader() {
      for (UINT c = 0; c < u32(g_VS + 28); c++) {
         const BYTE *chunk = g_VS + u32(g_VS + 32 + 4 * c), *data = chunk + 8;
         if (!memcmp(chunk, "SHDR", 4) || !memcmp(chunk, "SHEX", 4)) {
            tokens.resize(u32(chunk + 4) / 4); memcpy(tokens.data(), data, u32(chunk + 4));
         } else if (!memcmp(chunk, "ISGN", 4) || !memcmp(chunk, "OSGN", 4)) {
            auto &entries = chunk[0] == 'I' ? input : output;
            for (UINT i = 0; i < u32(data); i++) {
               const BYTE *e = data + 8 + 24 * i;
               entries.push_back({(D3D10_SB_NAME)u32(e + 8), u32(e + 16), e[20]});
            }
         }
      }
      sig = {input.data(), (UINT)input.size(), output.data(), (UINT)output.size()};
   }
   VertexShader(const VertexShader &) = delete;
};

static void program_ddi_ownership()
{
   Fixture f;
   const VertexShader vs;
   D3D10DDI_DEVICEFUNCS table{}; shader_fill_table(&table);
   alignas(Shader) BYTE first[sizeof(Shader)], second[sizeof(Shader)];
   const unsigned before = creates;
   table.pfnCreateVertexShader({&f.dev}, vs.tokens.data(), {first}, {}, &vs.sig);
   table.pfnCreateVertexShader({&f.dev}, vs.tokens.data(), {second}, {}, &vs.sig);
   auto *a = reinterpret_cast<Shader *>(first), *b = reinterpret_cast<Shader *>(second);
   CHECK(a->variants.size() == 1 && b->variants.size() == 1);
   CHECK(a->variants[0].program && a->variants[0].program == b->variants[0].program && creates == before + 1);
   VkShaderEXT h = a->variants[0].shader;
   table.pfnVsSetShader({&f.dev}, {first});
   table.pfnDestroyShader({&f.dev}, {first});
   CHECK(!f.dev.stage[STAGE_VS].shader && !f.dev.retiredShaderPrograms);
   table.pfnVsSetShader({&f.dev}, {second}); CHECK(shader_variant(b, 0) == h);
   f.dev.submitted = 5; table.pfnDestroyShader({&f.dev}, {second});
   const unsigned oldDestroyed = destroys;
   completed = 4; retire(&f.dev); CHECK(destroys == oldDestroyed);
   completed = 5; retire(&f.dev); CHECK(destroys == oldDestroyed + 1);
   std::puts("PASS: real DXBC/DDI duplicate objects share one backend program and either owner can be destroyed first");
}

/* ------------------------------------------------------------------ */
/* Threads of the driver compile what nobody needs yet.                */

/* The Vulkan driver of these tests. Threads of tgd3d have to pass a gate in it,
 * the thread of the application does not. */
static struct Backend {
   std::mutex lock;
   std::condition_variable changed;
   DWORD application = 0;
   bool open = true;
   unsigned inside = 0;                  /* threads at the gate */
   unsigned application_did = 0, threads_did = 0;
   unsigned failures = 0;                /* so many of the next compilations fail */
   VkResult failure = VK_ERROR_OUT_OF_HOST_MEMORY;
   uint32_t failure_rate = 0;            /* or these many of 100, at random */
   std::minstd_rand random;
   std::map<uint64_t, uint32_t> alive;   /* which source a handle comes from */
   uint64_t layout = 0;                  /* that of the last compute shader */
   std::set<uint64_t> layouts;           /* those which exist */
   uint64_t last_layout = 0;

   void reset() {
      application = GetCurrentThreadId(); open = true; inside = 0; application_did = threads_did = failures = 0;
      failure = VK_ERROR_OUT_OF_HOST_MEMORY; failure_rate = 0; alive.clear(); layout = 0; layouts.clear();
   }
   void gate(bool value) {
      { std::lock_guard<std::mutex> hold(lock); open = value; }
      changed.notify_all();
   }
   void wait_inside(unsigned count) {
      std::unique_lock<std::mutex> hold(lock);
      CHECK(changed.wait_for(hold, std::chrono::seconds(20), [&] { return inside == count; }));
   }
   unsigned did() { std::lock_guard<std::mutex> hold(lock); return application_did + threads_did; }
} backend;

static LONG references(Device &dev) { InterlockedIncrement(&dev.ddiRefs); return InterlockedDecrement(&dev.ddiRefs); }

/* Programs which only differ in one word, on a device with threads. */
struct Threads : Fixture {
   explicit Threads(uint32_t limit) {
      backend.reset();
      dev.shaderCompiler.limit = limit;
      dev.shaderCompiler.linger = 60000;
      dev.vk.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT *info,
                                   const VkAllocationCallbacks *, VkShaderEXT *out) VKAPI_CALL {
         CHECK(count == 1); *out = VK_NULL_HANDLE;
         std::unique_lock<std::mutex> hold(backend.lock);
         const bool application = GetCurrentThreadId() == backend.application;
         const uint64_t layout = info->stage == VK_SHADER_STAGE_COMPUTE_BIT ? (uint64_t)*info->pSetLayouts : 0;
         CHECK(!layout || backend.layouts.count(layout));
         if (!application) {
            ++backend.inside; backend.changed.notify_all();
            backend.changed.wait(hold, [] { return backend.open; });
            --backend.inside; backend.changed.notify_all();
         }
         ++(application ? backend.application_did : backend.threads_did);
         if (layout) { CHECK(backend.layouts.count(layout)); backend.layout = layout; } // all the time
         if (backend.failures || backend.random() % 100 < backend.failure_rate) {
            if (backend.failures) --backend.failures;
            return backend.failure;
         }
         const uint64_t handle = ++creates;
         const int failing = program_fail_new_after(-1); // a driver returns errors
         backend.alive[handle] = static_cast<const uint32_t *>(info->pCode)[3];
         program_fail_new_after(failing);
         *out = (VkShaderEXT)(uintptr_t)handle;
         return VK_SUCCESS;
      };
      dev.vk.DestroyShaderEXT = [](VkDevice, VkShaderEXT h, const VkAllocationCallbacks *) VKAPI_CALL {
         std::lock_guard<std::mutex> hold(backend.lock);
         CHECK(backend.alive.erase((uint64_t)h) == 1); ++destroys;
      };
      dev.vk.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo *,
                                            const VkAllocationCallbacks *, VkDescriptorSetLayout *out) VKAPI_CALL {
         std::lock_guard<std::mutex> hold(backend.lock);
         backend.layouts.insert(++backend.last_layout); *out = (VkDescriptorSetLayout)(uintptr_t)backend.last_layout;
         return VK_SUCCESS;
      };
      dev.vk.DestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout h, const VkAllocationCallbacks *) VKAPI_CALL {
         std::lock_guard<std::mutex> hold(backend.lock); CHECK(backend.layouts.erase((uint64_t)h) == 1);
      };
      dev.vk.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo *, const VkAllocationCallbacks *,
                                       VkPipelineLayout *out) VKAPI_CALL { *out = (VkPipelineLayout)(uintptr_t)1; return VK_SUCCESS; };
      dev.vk.DestroyPipelineLayout = [](VkDevice, VkPipelineLayout, const VkAllocationCallbacks *) VKAPI_CALL {};
   }
   ~Threads() {
      stop(); drain(); CHECK(backend.alive.empty() && backend.layouts.empty());
#ifdef __linux__
      until([] { return !host::driver_threads; }); CHECK(!host::thread_handles && !host::module_references);
#endif
   }
   /* The end of the device: afterwards no thread uses it. */
   void stop() {
      backend.gate(true);
      CHECK(seal_shader_programs(&dev));
      state([](const ShaderCompiler &c) { CHECK(!c.compiling && !c.waiting && !c.first && !c.last); });
      gone();
   }
   void gone() { until([&] { return references(dev) == 1; }); }
   template<typename F> void state(F &&look) {
      AcquireSRWLockExclusive(&dev.shaderProgramsLock); look(dev.shaderCompiler); ReleaseSRWLockExclusive(&dev.shaderProgramsLock);
   }
   /* So many threads look for work, and there is none. */
   bool resting(uint32_t threads) {
      bool yes = false;
      state([&](const ShaderCompiler &c) { yes = !c.waiting && !c.compiling && c.idle == threads; });
      return yes;
   }
   template<typename F> static void until(F &&done) {
      for (unsigned i = 0; !done(); i++) { CHECK(i < 20000); Sleep(1); }
   }
   VkResult later(uint32_t code, ShaderProgram **program, VkShaderEXT *handle, bool background = true) {
      uint32_t words[5]; memcpy(words, spv, sizeof(spv)); words[3] = code;
      VkShaderCreateInfoEXT own = info; own.pCode = words;
      ShaderProgramRequest request{&source, 0, nullptr, program, background};
      return create_shader_cached(&dev, own, handle, source.stage == STAGE_CS ? &source : nullptr, nullptr, &request);
   }
};

static unsigned program_threads()
{
   struct { ShaderProgram *program; VkShaderEXT handle; } p[80], again;
   const auto code = [](VkShaderEXT h) { std::lock_guard<std::mutex> hold(backend.lock); return backend.alive.at((uint64_t)h); };
   {
      Threads f(2);
      backend.gate(false);
      // Nobody waits for a program, and it has no handle as long as there is no code.
      for (unsigned i = 0; i < 2; i++) CHECK(f.later(i, &p[i].program, &p[i].handle) == VK_SUCCESS && p[i].program && !p[i].handle);
      backend.wait_inside(2);
      for (unsigned i = 2; i < 5; i++) CHECK(f.later(i, &p[i].program, &p[i].handle) == VK_SUCCESS && p[i].program && !p[i].handle);
      f.state([](const ShaderCompiler &c) { CHECK(c.threads == 2 && c.compiling == 2 && c.waiting == 3 && !c.idle); });
      // The same shader once more finds the program, whether it is in the queue or being compiled.
      for (unsigned i : {1u, 3u}) {
         CHECK(f.later(i, &again.program, &again.handle) == VK_SUCCESS && again.program == p[i].program && !again.handle);
         f.release(again.program);
      }
      f.state([](const ShaderCompiler &c) { CHECK(c.compiling == 2 && c.waiting == 3); });
      // Whoever needs one of the queue does it himself, from its middle too.
      CHECK(finish_shader_program(&f.dev, p[3].program, &p[3].handle) == VK_SUCCESS && code(p[3].handle) == 3);
      CHECK(backend.application_did == 1 && backend.threads_did == 0);
      f.state([&](const ShaderCompiler &c) { CHECK(c.waiting == 2 && c.first == p[2].program && c.last == p[4].program); });
      // And gets it at once from then on, like the one who creates it again.
      CHECK(finish_shader_program(&f.dev, p[3].program, &again.handle) == VK_SUCCESS && again.handle == p[3].handle);
      CHECK(f.later(3, &again.program, &again.handle) == VK_SUCCESS && again.program == p[3].program && again.handle == p[3].handle);
      f.release(again.program);
      // Nobody compiles what is given back in the queue.
      f.release(p[4].program, 7);
      f.state([&](const ShaderCompiler &c) { CHECK(c.waiting == 1 && c.first == p[2].program && c.last == p[2].program); });
      CHECK(!f.dev.retiredShaderPrograms);
      // What is being compiled stays until that is over.
      f.release(p[0].program); f.drain(); CHECK(f.dev.retiredShaderPrograms);
      // A draw which needs what a thread is about to finish waits for it.
      std::thread opener([] { Sleep(20); backend.gate(true); });
      CHECK(finish_shader_program(&f.dev, p[1].program, &p[1].handle) == VK_SUCCESS && code(p[1].handle) == 1);
      opener.join();
      CHECK(finish_shader_program(&f.dev, p[2].program, &p[2].handle) == VK_SUCCESS && code(p[2].handle) == 2);
      f.until([&] { return f.resting(2); });
      const unsigned before = destroys; f.drain(); CHECK(destroys == before + 1 && !f.dev.retiredShaderPrograms);
      CHECK(backend.did() == 4);
      // One idle thread takes the next, no further one is made.
      CHECK(f.later(9, &p[9].program, &p[9].handle) == VK_SUCCESS && !p[9].handle);
      f.until([&] { return backend.did() == 5; });
      f.state([](const ShaderCompiler &c) { CHECK(c.threads == 2); });
      CHECK(finish_shader_program(&f.dev, p[9].program, &p[9].handle) == VK_SUCCESS);
      // A program which is needed now does not go through a thread.
      const unsigned own = backend.application_did;
      CHECK(f.later(10, &p[10].program, &p[10].handle, false) == VK_SUCCESS && code(p[10].handle) == 10);
      CHECK(backend.application_did == own + 1);
      for (unsigned i : {1u, 2u, 3u, 9u, 10u}) f.release(p[i].program, i);
      completed = 9; retire(&f.dev); CHECK(f.dev.retiredShaderPrograms); f.drain();
   }
   {  // Whoever waits goes on when the code is there, not when he looks the next time.
      Threads f(1);
      using Clock = std::chrono::steady_clock;
      Clock::duration shortest = Clock::duration::max();
      for (unsigned i = 0; i < 6; i++) {
         backend.gate(false);
         CHECK(f.later(i, &p[i].program, &p[i].handle) == VK_SUCCESS); backend.wait_inside(1);
         const Clock::time_point begin = Clock::now();
         std::thread opener([] { Sleep(2); backend.gate(true); });
         CHECK(finish_shader_program(&f.dev, p[i].program, &p[i].handle) == VK_SUCCESS && code(p[i].handle) == i);
         shortest = std::min(shortest, Clock::now() - begin);
         opener.join(); f.release(p[i].program); f.drain();
      }
      CHECK(shortest < std::chrono::milliseconds(60)); // it looks every 100 ms
   }
   {  // Failures: nothing stays in the table, and the next one tries again.
      Threads f(1);
      for (VkResult result : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_DEVICE_LOST}) {
         backend.gate(false); backend.failure = result; backend.failures = 1;
         CHECK(f.later(1, &p[1].program, &p[1].handle) == VK_SUCCESS && !p[1].handle);
         backend.wait_inside(1);
         CHECK(f.later(1, &p[2].program, &p[2].handle) == VK_SUCCESS && p[2].program == p[1].program);
         backend.gate(true);
         f.until([&] { return backend.did() && f.resting(1); });
         // Whoever still has it learns of it, others get a program of their own.
         CHECK(f.later(1, &p[3].program, &p[3].handle, false) == VK_SUCCESS && p[3].program != p[1].program && p[3].handle);
         for (unsigned i : {1u, 2u}) CHECK(finish_shader_program(&f.dev, p[i].program, &p[i].handle) == result && !p[i].handle);
         f.release(p[1].program, 3); f.release(p[2].program, 3); CHECK(!f.dev.retiredShaderPrograms);
         f.release(p[3].program); f.drain();
         // The same if it is needed at once, also if it was waiting for that.
         backend.failures = 1;
         CHECK(f.later(1, &p[1].program, &p[1].handle, false) == result && !p[1].program && !p[1].handle);
         backend.gate(false); backend.failures = 0;
         CHECK(f.later(0, &p[0].program, &p[0].handle) == VK_SUCCESS); backend.wait_inside(1);
         CHECK(f.later(1, &p[1].program, &p[1].handle) == VK_SUCCESS); backend.failures = 1;
         CHECK(f.later(1, &p[2].program, &p[2].handle, false) == result && !p[2].program && !p[2].handle);
         CHECK(finish_shader_program(&f.dev, p[1].program, &p[1].handle) == result && !p[1].handle);
         f.release(p[1].program); backend.gate(true);
         CHECK(finish_shader_program(&f.dev, p[0].program, &p[0].handle) == VK_SUCCESS);
         f.release(p[0].program); f.drain(); CHECK(f.dev.shaderPrograms.empty());
      }
      backend.reset();
   }
   {  // If the threads cannot keep up, the application helps.
      Threads f(1);
      backend.gate(false);
      CHECK(f.later(0, &p[0].program, &p[0].handle) == VK_SUCCESS); backend.wait_inside(1);
      unsigned n = 1;
      for (; n < 80; n++) { CHECK(f.later(n, &p[n].program, &p[n].handle) == VK_SUCCESS); if (p[n].handle) break; }
      CHECK(n == 65 && backend.application_did == 1 && code(p[n].handle) == n);
      f.state([](const ShaderCompiler &c) { CHECK(c.waiting == 64); });
      // The end of the device: what waits is dropped, what has begun ends first.
      std::thread opener([] { Sleep(20); backend.gate(true); });
      CHECK(seal_shader_programs(&f.dev));
      const unsigned did = backend.did(); CHECK(did == 2);
      opener.join();
      CHECK(f.later(99, &again.program, &again.handle) == VK_ERROR_DEVICE_LOST && !again.program);
      CHECK(finish_shader_program(&f.dev, p[0].program, &p[0].handle) == VK_SUCCESS && p[0].handle);
      CHECK(finish_shader_program(&f.dev, p[1].program, &p[1].handle) == VK_ERROR_DEVICE_LOST && !p[1].handle);
      f.gone(); CHECK(backend.did() == did);
      for (unsigned i = 0; i <= n; i++) f.release(p[i].program);
   }
   {  // Threads without work leave, and come back.
      Threads f(3);
      f.dev.shaderCompiler.linger = 1;
      for (unsigned round = 0; round < 3; round++) {
         CHECK(f.later(round, &p[0].program, &p[0].handle) == VK_SUCCESS && !p[0].handle);
         f.gone(); f.state([](const ShaderCompiler &c) { CHECK(!c.threads && !c.idle && !c.waiting && !c.compiling); });
         CHECK(backend.threads_did == round + 1);
         CHECK(finish_shader_program(&f.dev, p[0].program, &p[0].handle) == VK_SUCCESS && code(p[0].handle) == round);
         f.release(p[0].program);
      }
   }
   {  // An idle thread is enough for one program. Two need another one.
      Threads f(2);
      f.state([](ShaderCompiler &c) { c.idle = c.threads = 1; }); // which never gets to it
      CHECK(f.later(0, &p[0].program, &p[0].handle) == VK_SUCCESS && !p[0].handle);
      f.state([](const ShaderCompiler &c) { CHECK(c.threads == 1 && c.waiting == 1); });
      CHECK(f.later(1, &p[1].program, &p[1].handle) == VK_SUCCESS && !p[1].handle);
      f.state([](const ShaderCompiler &c) { CHECK(c.threads == 2); });
      f.until([] { return backend.did() == 2; });
      f.state([](ShaderCompiler &c) { --c.idle; --c.threads; });
      for (unsigned i = 0; i < 2; i++) {
         CHECK(finish_shader_program(&f.dev, p[i].program, &p[i].handle) == VK_SUCCESS && code(p[i].handle) == i);
         f.release(p[i].program);
      }
   }
   {  // Whoever uses the structure of a device last deletes it, here the thread after its time.
      Threads f(1);
      const long allocations = program_live_allocations();
      auto *own = new Device;
      own->adapter = f.dev.adapter; own->caps = f.dev.caps; own->vkdev = f.dev.vkdev; own->fence = f.dev.fence;
      own->vk = f.dev.vk; own->um = f.dev.um; own->shaderCompiler.limit = 1; own->shaderCompiler.linger = 50;
      ShaderProgramRequest request{&f.source, 0, nullptr, &p[0].program, true};
      CHECK(create_shader_cached(own, f.info, &p[0].handle, nullptr, nullptr, &request) == VK_SUCCESS);
      CHECK(finish_shader_program(own, p[0].program, &p[0].handle) == VK_SUCCESS && p[0].handle);
      release_shader_program(own, p[0].program, 0); retire(own, true);
      if (!InterlockedDecrement(&own->ddiRefs)) delete own;
      f.until([&] { return program_live_allocations() == allocations; });
   }
#ifdef __linux__
   {  // The time of a thread is up just when there is work again: it stays for that.
      Threads f(1);
      CHECK(f.later(0, &p[0].program, &p[0].handle) == VK_SUCCESS); f.until([&] { return f.resting(1) && backend.threads_did; });
      host::late_wakes = 1;
      CHECK(f.later(1, &p[1].program, &p[1].handle) == VK_SUCCESS && !p[1].handle);
      f.until([&] { return f.resting(1) && backend.threads_did == 2; });
      f.state([](const ShaderCompiler &c) { CHECK(c.threads == 1); }); CHECK(!host::late_wakes);
      for (unsigned i = 0; i < 2; i++) f.release(p[i].program);
   }
   {  // While the system makes no threads the application compiles, or the only one there is.
      Threads f(2);
      host::thread_budget = 0;
      for (unsigned i = 0; i < 4; i++) {
         CHECK(f.later(i, &p[i].program, &p[i].handle) == VK_SUCCESS && code(p[i].handle) == i && backend.application_did == i + 1);
         f.state([](const ShaderCompiler &c) { CHECK(!c.threads && !c.waiting && !c.compiling); });
         CHECK(references(f.dev) == 1 && !host::module_references);
      }
      backend.gate(false); host::thread_budget = 1;
      for (unsigned i = 4; i < 7; i++) {
         CHECK(f.later(i, &p[i].program, &p[i].handle) == VK_SUCCESS && !p[i].handle);
         f.state([](const ShaderCompiler &c) { CHECK(c.threads == 1); });
         CHECK(references(f.dev) == 2 && host::module_references == 1);
      }
      host::thread_budget = INT_MAX;
      CHECK(f.later(7, &p[7].program, &p[7].handle) == VK_SUCCESS && !p[7].handle);
      f.state([](const ShaderCompiler &c) { CHECK(c.threads == 2); });
      backend.gate(true); f.until([] { return backend.did() == 8; });
      for (unsigned i = 0; i < 8; i++) {
         CHECK(finish_shader_program(&f.dev, p[i].program, &p[i].handle) == VK_SUCCESS && code(p[i].handle) == i);
         f.release(p[i].program);
      }
      CHECK(backend.did() == 8);
   }
#endif
   {  // Without threads everything is done before the call returns.
      Threads f(0);
      CHECK(f.later(5, &p[0].program, &p[0].handle) == VK_SUCCESS && code(p[0].handle) == 5 && backend.application_did == 1);
      f.release(p[0].program);
   }
   {  // A compute shader can go while others still want its program, and its layout goes with it.
      Threads f(1);
      VkDescriptorSetLayout layout = (VkDescriptorSetLayout)(uintptr_t)71; backend.layouts = {71, 72};
      f.source.stage = STAGE_CS; f.info.stage = VK_SHADER_STAGE_COMPUTE_BIT; f.info.nextStage = 0;
      f.info.setLayoutCount = 1; f.info.pSetLayouts = &layout;
      backend.gate(false);
      CHECK(f.later(0, &p[0].program, &p[0].handle) == VK_SUCCESS); backend.wait_inside(1);
      for (unsigned i = 1; i < 4; i++) CHECK(f.later(1 + i / 3, &p[i].program, &p[i].handle) == VK_SUCCESS);
      CHECK(p[1].program == p[2].program && p[3].program != p[1].program);
      layout = VK_NULL_HANDLE; // the caller's variable is gone
      detach_shader_program(&f.dev, p[1].program); // shared: compiled now, with the layout which still exists
      CHECK(backend.application_did == 1 && backend.layout == 71);
      detach_shader_program(&f.dev, p[3].program);
      // Stop between detach and release with the only worker held at the gate.
      // The job must already be gone, even for a late lookup of the same code.
      f.state([](const ShaderCompiler &c) { CHECK(!c.waiting && !c.first && !c.last && c.compiling == 1); });
      CHECK(backend.application_did == 1);
      layout = (VkDescriptorSetLayout)(uintptr_t)72;
      CHECK(f.later(2, &again.program, &again.handle, false) == VK_SUCCESS && again.handle);
      CHECK(again.program && again.program != p[3].program && backend.layout == 72);
      f.release(again.program);
      std::thread opener([] { Sleep(20); backend.gate(true); });
      f.release(p[3].program); f.release(p[1].program);
      detach_shader_program(&f.dev, p[0].program); // a thread is using it: until it is done
      f.state([](const ShaderCompiler &c) { CHECK(!c.compiling); });
      opener.join();
      CHECK(finish_shader_program(&f.dev, p[2].program, &p[2].handle) == VK_SUCCESS && p[2].handle);
      f.release(p[2].program); f.release(p[0].program);
      CHECK(backend.did() == 3); backend.layouts.clear();
   }
   unsigned oomPoints = 0;
   for (int i = 0; i < 64; i++) {
      Threads f(1);
      program_fail_new_after(i);
      const VkResult result = f.later(1, &p[0].program, &p[0].handle);
      program_fail_new_after(-1);
      if (result == VK_SUCCESS) {
         CHECK(finish_shader_program(&f.dev, p[0].program, &p[0].handle) == VK_SUCCESS);
         f.release(p[0].program); break;
      }
      ++oomPoints;
      CHECK(result == VK_ERROR_OUT_OF_HOST_MEMORY && !p[0].program && !p[0].handle && f.dev.shaderPrograms.empty());
      f.state([](const ShaderCompiler &c) { CHECK(!c.first && !c.waiting && !c.compiling); });
   }
   CHECK(oomPoints >= 4 && oomPoints < 64);
   return oomPoints;
}

#ifdef __linux__
/* fork() leaves what the end of a Windows process leaves to its last thread:
 * no other one, and all they have held or begun. The exit code of `calls`. */
template<typename F> static int at_the_end(F &&calls)
{
   std::fflush(stdout);
   const pid_t child = fork(); CHECK(child >= 0);
   if (!child) { host::exiting = true; calls(); _exit(0); }
   int status = 0; pid_t ended = 0;
   for (unsigned i = 0; i < 20000 && !ended; i++) { ended = waitpid(child, &status, WNOHANG); Sleep(1); }
   if (!ended) kill(child, SIGKILL);
   CHECK(ended == child && WIFEXITED(status)); return WEXITSTATUS(status);
}

static void program_threads_exit()
{
   struct { ShaderProgram *program; VkShaderEXT handle; } p[4];
   Threads f(1);
   backend.gate(false);
   for (unsigned i = 0; i < 4; i++) CHECK(f.later(i, &p[i].program, &p[i].handle) == VK_SUCCESS && !p[i].handle);
   backend.wait_inside(1);
   CHECK(at_the_end([&] {
      // The code of the first one never comes. The others nobody has begun.
      CHECK(finish_shader_program(&f.dev, p[0].program, &p[0].handle) == VK_ERROR_DEVICE_LOST && !p[0].handle);
      CHECK(finish_shader_program(&f.dev, p[1].program, &p[1].handle) == VK_SUCCESS && p[1].handle);
      ShaderProgram *again; VkShaderEXT handle;
      CHECK(f.later(4, &again, &handle) == VK_SUCCESS && again && !handle);
      CHECK(finish_shader_program(&f.dev, again, &handle) == VK_SUCCESS && handle);
      for (auto &one : p) f.release(one.program);
      f.release(again); f.drain(); CHECK(f.dev.retiredShaderPrograms);
      CHECK(!seal_shader_programs(&f.dev) && !f.dev.shaderCompiler.waiting && f.dev.shaderCompiler.compiling == 1);
   }) == 0);
   // The thread may have been inside the Vulkan driver: nobody calls that any more, the device just stays.
   CHECK(at_the_end([&] {
      DeviceSlot slot{&f.dev};
      release_device(&slot);
      CHECK(!slot.state && f.adapter.undrainedDevices == &f.dev && f.dev.vkdev && f.dev.ddiRefs == 2);
   }) == 0);
   // Its thread was ended just when it had the lock.
   std::atomic<bool> held{false}, enough{false};
   std::thread holder([&] {
      AcquireSRWLockExclusive(&f.dev.shaderProgramsLock); held = true;
      while (!enough) Sleep(1);
      ReleaseSRWLockExclusive(&f.dev.shaderProgramsLock);
   });
   while (!held) Sleep(1);
   VkShaderEXT handle; ShaderProgram *again;
   CHECK(at_the_end([&] { f.release(p[1].program); }) == 0x4b);
   CHECK(at_the_end([&] { finish_shader_program(&f.dev, p[1].program, &handle); }) == 0x4b);
   CHECK(at_the_end([&] { f.later(5, &again, &handle); }) == 0x4b);
   CHECK(at_the_end([&] { retire_shader_programs(&f.dev, 0); }) == 0x4b);
   CHECK(at_the_end([&] { seal_shader_programs(&f.dev); }) == 0x4b);
   enough = true; holder.join();
   backend.gate(true);
   for (auto &one : p) { CHECK(finish_shader_program(&f.dev, one.program, &one.handle) == VK_SUCCESS); f.release(one.program); }
   std::puts("PASS: at the end of the process nobody waits for a thread which has gone, or for its lock");
}
#endif

/* Creates, uses and gives back programs in any order while threads compile. */
static void program_threads_random()
{
   constexpr unsigned rounds = 60, steps = 400;
   uint64_t finished = 0, failed = 0, dropped = 0, by_threads = 0;
   const long allocations = program_live_allocations();
   for (unsigned round = 0; round < rounds; round++) {
      CHECK(program_live_allocations() == allocations); // a device leaves nothing behind
      Threads f(round % 4);
      std::mt19937 random(round);
      const auto pick = [&](unsigned n) { return unsigned(random() % n); };
      backend.random.seed(round + 1); backend.failure_rate = round % 3 ? 0 : 20;
      if (round % 5 == 1) f.dev.shaderCompiler.linger = 0;
      struct Held { ShaderProgram *program; VkShaderEXT handle; uint32_t code; };
      std::vector<Held> held;
      std::map<uint64_t, uint64_t> used; // until which submission the GPU needs a handle
      uint64_t submitted = 0; completed = 0;
      const auto check = [&](const Held &h) {
         std::lock_guard<std::mutex> hold(backend.lock);
         const auto it = backend.alive.find((uint64_t)h.handle); CHECK(it != backend.alive.end() && it->second == h.code);
      };
      const auto give_back = [&](unsigned at) {
         const Held h = held[at]; held.erase(held.begin() + at);
         const uint64_t sequence = h.handle ? submitted : 0;
         if (h.handle) used[(uint64_t)h.handle] = std::max(used[(uint64_t)h.handle], sequence); else ++dropped;
         f.release(h.program, sequence);
      };
      for (unsigned step = 0; step < steps; step++) {
         const unsigned what = pick(100);
         if (what < 40) {
            Held h{nullptr, VK_NULL_HANDLE, pick(24)}; const bool background = pick(8) != 0;
            const VkResult result = f.later(h.code, &h.program, &h.handle, background);
            if (result != VK_SUCCESS) { CHECK(backend.failure_rate && !h.program && !h.handle); ++failed; continue; }
            CHECK(h.program && (h.handle || (background && f.dev.shaderCompiler.limit)));
            for (const Held &other : held) // one program for each source, unless compiling it has failed
               if (other.code == h.code && !backend.failure_rate) CHECK(other.program == h.program && (!other.handle || other.handle == h.handle));
            held.push_back(h);
         } else if (what < 70 && !held.empty()) {
            const unsigned at = pick(held.size()); Held &h = held[at];
            const VkResult result = finish_shader_program(&f.dev, h.program, &h.handle);
            if (result != VK_SUCCESS) { CHECK(backend.failure_rate && !h.handle); ++failed; give_back(at); continue; }
            ++finished; check(h);
         } else if (what < 90 && !held.empty()) {
            give_back(pick(held.size()));
         } else {
            if (pick(2)) ++submitted;
            if (f.dev.shaderCompiler.limit && !pick(8)) // the application does something else for a while
               f.until([&] { bool empty = false; f.state([&](const ShaderCompiler &c) { empty = !c.waiting; }); return empty; });
            completed = std::max<uint64_t>(completed, submitted - pick(3) * (submitted > 3));
            retire(&f.dev);
            for (const Held &h : held) if (h.handle) check(h);
            std::lock_guard<std::mutex> hold(backend.lock);
            for (const auto &[handle, sequence] : used) if (sequence > completed) CHECK(backend.alive.count(handle));
         }
         if (held.size() > 30) give_back(0);
      }
      if (round % 2) f.stop(); // with programs which nobody has given back yet
      while (!held.empty()) give_back(pick(held.size()));
      f.stop(); f.drain();
      f.state([&](const ShaderCompiler &c) { CHECK(!c.threads && !c.idle && f.dev.shaderPrograms.empty()); });
      by_threads += backend.threads_did;
   }
   CHECK(finished > 1000 && failed && dropped && by_threads > 100); // how many depends on the machine
   std::printf("PASS: %u devices with up to three threads: %llu first uses, %llu failures, %llu given back unused, %llu compiled by threads\n",
               rounds, (unsigned long long)finished, (unsigned long long)failed, (unsigned long long)dropped, (unsigned long long)by_threads);
}

/* How many threads there may be. */
static void program_threads_policy()
{
   using Threads = VulkanAdapter::ShaderThreads;
   DWORD_PTR process = 0, system = 0;
   CHECK(GetProcessAffinityMask(GetCurrentProcess(), &process, &system) && process);
   uint32_t others = 0; // processors besides one
   for (DWORD_PTR left = process & (process - 1); left; left &= left - 1) ++others;
   const uint32_t limit = std::min(others, 3u);
   Adapter adapter; adapter.vk.shaderProgramInterning = true;
   CHECK(!shader_compiler_threads(&adapter, true)); // unless the loader has looked at the setting
   adapter.vk.shaderThreads = Threads::Allowed;
   CHECK(shader_compiler_threads(&adapter, true) == limit && !shader_compiler_threads(&adapter, false));
   adapter.vk.shaderThreads = Threads::Always;
   CHECK(shader_compiler_threads(&adapter, true) == limit && !shader_compiler_threads(&adapter, false));
   adapter.vk.shaderThreads = Threads::Never;
   CHECK(!shader_compiler_threads(&adapter, true));
   adapter.vk.shaderThreads = Threads::Allowed; adapter.vk.shaderProgramInterning = false;
   CHECK(!shader_compiler_threads(&adapter, true)); // threads need programs to work on
#ifdef __linux__
   const unsigned processors = host::processors;
   adapter.vk.shaderProgramInterning = true;
   for (unsigned n = 1; n <= 64; n++) {
      host::processors = n; CHECK(shader_compiler_threads(&adapter, true) == std::min(n - 1, 3u));
   }
   host::processors = processors;
#endif
   std::printf("PASS: up to %u threads compile shaders here, none if application or setting forbid them\n", limit);
}

/* The same through the interface of the runtime, with a real shader. */
static void program_ddi_threads()
{
   static unsigned errors; static HRESULT lastError;
   errors = 0;
   const VertexShader vs;
   D3D10DDI_DEVICEFUNCS table{}; shader_fill_table(&table);
   alignas(Shader) BYTE storage[3][sizeof(Shader)];
   const auto at = [&](unsigned i) { return reinterpret_cast<Shader *>(storage[i]); };
   Threads f(1);
   f.dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { ++errors; lastError = hr; };
   const auto create = [&](unsigned i) { table.pfnCreateVertexShader({&f.dev}, vs.tokens.data(), {storage[i]}, {}, &vs.sig); };
#ifdef __linux__
   host::trace_control(4, 1);
   const uint64_t before = host::trace_events[TGD3D_TRACE_SHADER_BACKEND_ERROR];
   const auto reported = [&] { return host::trace_events[TGD3D_TRACE_SHADER_BACKEND_ERROR] - before; };
#else
   const auto reported = [&] { return errors; }; // nobody can look at the trace
#endif
   backend.gate(false);
   create(0); create(1);
   CHECK(!errors && at(0)->variants.size() == 1 && !at(0)->variants[0].shader && at(0)->reflected && at(0)->inputRegisters);
   CHECK(at(0)->variants[0].program && at(0)->variants[0].program == at(1)->variants[0].program);
   table.pfnVsSetShader({&f.dev}, {storage[0]});
   backend.wait_inside(1);
   {
      std::thread opener([] { Sleep(20); backend.gate(true); });
      const VkShaderEXT handle = first_shader_variant(at(0), 0); CHECK(handle && at(0)->variants[0].shader == handle);
      opener.join();
      CHECK(shader_variant(at(1), 0) == handle && at(1)->variants[0].shader == handle && backend.did() == 1);
   }
   table.pfnDestroyShader({&f.dev}, {storage[0]}); table.pfnDestroyShader({&f.dev}, {storage[1]});
   f.drain();
   // It goes before anybody has compiled it, and while a thread does.
   backend.gate(false);
   create(0); backend.wait_inside(1);
   table.pfnDestroyShader({&f.dev}, {storage[0]}); f.drain(); CHECK(f.dev.retiredShaderPrograms);
   create(0); create(1); f.state([](const ShaderCompiler &c) { CHECK(c.waiting == 1); });
   table.pfnDestroyShader({&f.dev}, {storage[1]}); table.pfnDestroyShader({&f.dev}, {storage[0]});
   f.state([](const ShaderCompiler &c) { CHECK(!c.waiting && !c.first); });
   backend.gate(true); f.until([&] { return f.resting(1); }); f.drain();
   CHECK(!errors && backend.did() == 2 && !f.dev.retiredShaderPrograms);
   // A failure which has passed when a draw needs the shader has no consequences.
   backend.failures = 1;
   create(0); f.until([&] { return backend.did() == 3 && f.resting(1); });
   CHECK(!errors && shader_variant(at(0), 0) && !errors && at(0)->variants.size() == 1 && backend.did() == 4);
   CHECK(!reported()); // code which comes later is no error in a trace either
   table.pfnDestroyShader({&f.dev}, {storage[0]});
   // One which lasts is that of the draw, like for any other variant.
   backend.failures = 2;
   create(0); f.until([&] { return backend.did() == 5 && f.resting(1); });
   CHECK(!errors && !shader_variant(at(0), 0) && errors == 1 && lastError == E_OUTOFMEMORY && at(0)->variants.empty());
   CHECK(reported() == 1);
   CHECK(shader_variant(at(0), 0) && errors == 1 && at(0)->variants.size() == 1); // and again it is over
   table.pfnDestroyShader({&f.dev}, {storage[0]});
   // Without threads the creation itself fails, as ever.
   f.dev.shaderCompiler.limit = 0; f.stop(); f.dev.shaderProgramsClosed = false;
   backend.failures = 1; create(0); CHECK(errors == 2 && lastError == E_OUTOFMEMORY && reported() == 2);
   // Loss is final even when a second call would succeed. Only first use
   // reports it to the runtime, never the compiler thread.
   f.dev.shaderCompiler.limit = 1;
   const unsigned calls = backend.did();
   backend.failure = VK_ERROR_DEVICE_LOST; backend.failures = 1;
   create(0); f.until([&] { return f.resting(1); });
   CHECK(errors == 2 && SUCCEEDED(f.dev.lost) && backend.did() == calls + 1);
   CHECK(!first_shader_variant(at(0), 0) && errors == 3 && lastError == D3DDDIERR_DEVICEREMOVED);
   CHECK(f.dev.lost == lastError && at(0)->error == lastError && at(0)->variants.empty());
   CHECK(!shader_variant(at(0), 0) && errors == 3 && backend.did() == calls + 1);
   table.pfnDestroyShader({&f.dev}, {storage[0]});
#ifdef __linux__
   host::trace_control(0, 0);
#endif
}

/* The layout of a compute shader goes with it, but not while its code is made. */
static void program_ddi_compute()
{
   static const UINT tokens[] = {0x00050050, 7, 0x0400009b, 4, 1, 1, 0x0100003e}; // cs_5_0, dcl_thread_group 4, 1, 1, ret
   Threads f(1);
   f.adapter.vk.caps.compute = true;
   D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
   alignas(Shader) BYTE storage[2][sizeof(Shader)];
   const auto at = [&](unsigned i) { return reinterpret_cast<Shader *>(storage[i]); };
   const auto create = [&](unsigned i) {
      table.pfnCreateComputeShader({&f.dev}, tokens, {storage[i]}, {});
      CHECK(at(i)->computeSet && at(i)->variants.size() == 1 && at(i)->variants[0].program && !at(i)->variants[0].shader);
   };
   const auto destroy = [&](unsigned i) { table.pfnDestroyShader({&f.dev}, {storage[i]}); f.drain(); };
   backend.gate(false);
   create(0); backend.wait_inside(1);
   std::thread opener([] { Sleep(20); backend.gate(true); });
   destroy(0); opener.join(); // a thread was at it
   CHECK(backend.did() == 1 && backend.layouts.empty());
   backend.gate(false);
   ShaderProgram *other; VkShaderEXT handle;
   CHECK(f.later(0, &other, &handle) == VK_SUCCESS); backend.wait_inside(1);
   create(0); create(1); CHECK(at(0)->variants[0].program == at(1)->variants[0].program && backend.layouts.size() == 2);
   destroy(0); CHECK(backend.layouts.size() == 1); // nobody was at it, but the other shader needs the code
   CHECK(shader_variant(at(1), 0) && backend.application_did == 1); destroy(1);
   create(0); destroy(0); CHECK(backend.application_did == 1); // nobody needs it
   backend.gate(true);
   CHECK(finish_shader_program(&f.dev, other, &handle) == VK_SUCCESS && backend.did() == 3); f.release(other);
}

/* Each allocation which a shader of the runtime takes fails once, those of the
 * translator as well, which is a library with exceptions of its own. They end
 * in the driver: an error of this creation, nothing stays of the shader, and
 * the next one is as good as any. */
static void program_ddi_memory()
{
   static unsigned errors; static HRESULT lastError;
   static const UINT compute[] = {0x00050050, 7, 0x0400009b, 4, 1, 1, 0x0100003e}; // cs_5_0, dcl_thread_group 4, 1, 1, ret
   const VertexShader vs;
   unsigned failures[2] = {};
   for (const unsigned stage : {0u, 1u}) for (const unsigned limit : {0u, 1u}) {
      Threads f(limit);
      f.adapter.vk.caps.compute = true;
      f.dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { ++errors; lastError = hr; };
      D3D10DDI_DEVICEFUNCS graphics{}; shader_fill_table(&graphics);
      D3D11_1DDI_DEVICEFUNCS table{}; device_fill_table11(&table);
      alignas(Shader) BYTE storage[sizeof(Shader)];
      const auto create = [&] {
         if (stage) table.pfnCreateComputeShader({&f.dev}, compute, {storage}, {});
         else graphics.pfnCreateVertexShader({&f.dev}, vs.tokens.data(), {storage}, {}, &vs.sig);
      };
      const auto destroy = [&] {
         CHECK(!errors && shader_variant(reinterpret_cast<Shader *>(storage), 0));
         table.pfnDestroyShader({&f.dev}, {storage});
         f.until([&] { return f.resting(limit); }); f.drain();
         CHECK(f.dev.shaderPrograms.empty() && backend.layouts.empty());
      };
      errors = 0; create(); destroy(); // With a thread, and what is made only once.
      for (int count = 0;; ++count) {
         const auto live = [&] { return program_own_allocations() - long(f.dev.freeDeferred.size()); };
         const long before = live();
         bool escaped = false; errors = 0;
         program_fail_new_after(count);
         try { create(); } catch (const std::bad_alloc &) { escaped = true; }
         const int left = program_fail_new_after(-1);
         CHECK(!escaped && SUCCEEDED(f.dev.lost));
         if (!errors) {
            destroy();
            if (left > 0) break;
            continue;
         }
         CHECK(errors == 1 && lastError == E_OUTOFMEMORY && !left); ++failures[stage];
         CHECK(f.dev.shaderPrograms.empty() && backend.layouts.empty() && live() == before);
      }
   }
   CHECK(failures[0] > 50 && failures[1] > 50);
   std::printf("PASS: %u allocations of a vertex shader and %u of a compute shader fail once, in the translator or around it: "
               "an error of the creation, no exception, nothing left behind\n", failures[0], failures[1]);
}

/* The cache gets the code and the record of the shader from the thread. */
static void program_threads_cache()
{
   Fixture f;
   VkPhysicalDeviceShaderObjectPropertiesEXT props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_PROPERTIES_EXT};
   const uint64_t unique = (uint64_t(GetCurrentProcessId()) << 32) | GetTickCount();
   memcpy(props.shaderBinaryUUID, &unique, sizeof(unique)); props.shaderBinaryVersion = 24;
   f.adapter.vk.shaderCache = create_shader_cache(props); CHECK(f.adapter.vk.shaderCache);
   f.adapter.vk.graphicsShaderShortcut = true;
   const std::vector<uint8_t> source = {'D', 'X', 'B', 'C', 23};
   GraphicsShaderShortcut shortcut;
   ShaderProgram *a, *b; VkShaderEXT ha, hb;
   const unsigned oldImports = imports, oldCreates = creates;
   {
      Shader first; first.dev = &f.dev; first.reflected = true; first.cbMask = 5;
      CHECK(!lookup_graphics_shader(&first, 0, nullptr, source, shortcut));
      f.dev.shaderCompiler.limit = 1;
      ShaderProgramRequest request{&first, 0, nullptr, &a, true};
      CHECK(create_shader_cached(&f.dev, f.info, &ha, nullptr, &shortcut, &request) == VK_SUCCESS && a);
      first.cbMask = 9; // whatever happens to the shader now
   }
   CHECK(finish_shader_program(&f.dev, a, &ha) == VK_SUCCESS && ha);
   disk_cache_wait_for_idle(f.adapter.vk.shaderCache);
   Shader second; second.dev = &f.dev;
   ShaderProgramRequest request{&second, 0, nullptr, &b};
   CHECK(lookup_graphics_shader(&second, 0, nullptr, source, shortcut) && shortcut.record.cbMask == 5);
   CHECK(import_graphics_shader(shortcut, f.info, &hb, &request) == VK_SUCCESS && second.cbMask == 5);
   CHECK(a == b && ha == hb && imports == oldImports && creates == oldCreates + 1);
   f.release(a); f.release(b); f.drain();
   // The device is lost while the thread reads its code back: no shader, and nothing in the cache.
   disk_cache_remove(f.adapter.vk.shaderCache, shortcut.record.binaryKey);
   exportResult = VK_ERROR_DEVICE_LOST;
   const unsigned c = creates, d = destroys;
   request = {&f.source, 0, nullptr, &a, true};
   CHECK(create_shader_cached(&f.dev, f.info, &ha, nullptr, nullptr, &request) == VK_SUCCESS && a);
   CHECK(finish_shader_program(&f.dev, a, &ha) == VK_ERROR_DEVICE_LOST && !ha && creates - c == 1 && destroys - d == 1);
   f.release(a); exportResult = VK_SUCCESS;
   // It cannot compile it at all.
   backendResult = VK_ERROR_OUT_OF_DEVICE_MEMORY;
   CHECK(create_shader_cached(&f.dev, f.info, &ha, nullptr, nullptr, &request) == VK_SUCCESS && a);
   CHECK(finish_shader_program(&f.dev, a, &ha) == VK_ERROR_OUT_OF_DEVICE_MEMORY && !ha && creates - c == 1);
   f.release(a); backendResult = VK_SUCCESS;
   CHECK(f.dev.shaderPrograms.empty() && seal_shader_programs(&f.dev));
   Threads::until([&] { return references(f.dev) == 1; });
   std::puts("PASS: threads fill the cache for shaders which are gone, with what those were when they were created");
}

void shader_program_contracts()
{
   program_keys_and_lifetime(); program_concurrency_and_failures();
   program_binary_alias(true); program_binary_alias(false); program_ddi_ownership();
   program_threads_policy();
   const unsigned oomPoints = program_threads();
   const long allocations = program_live_allocations(); // libraries may keep some of the first time
   CHECK(program_threads() == oomPoints && program_live_allocations() == allocations);
   std::printf("PASS: threads compile programs, draws take them over, wait or learn of failures; %u allocation-failure points, "
               "nothing left behind\n", oomPoints);
   program_threads_random();
   for (unsigned round = 0; round < 2; round++) {
      const long live = program_live_allocations();
      program_ddi_threads(); program_ddi_compute();
      CHECK(!round || program_live_allocations() == live);
   }
   std::puts("PASS: shaders of the runtime get their code from threads, at first use, or a second attempt, "
             "and keep what that takes; nothing left behind");
   program_ddi_memory();
   program_threads_cache();
#ifdef __linux__
   program_threads_exit();
#endif
   CHECK(creates == destroys);
   std::printf("PASS: shader program interning %u controls; %u creations, %u exact destructions (CPU substitutes only)\n",
               checks.load(), creates.load(), destroys.load());
}
