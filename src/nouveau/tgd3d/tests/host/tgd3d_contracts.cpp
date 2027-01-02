/* SPDX-License-Identifier: MIT
 *
 * Runs the project's own contract tests (../contracts.cpp and the files next
 * to it) on the host. The test sources and the driver sources, including
 * tgd3d_runtime.cpp, tgd3d_runtime_queue.cpp and tgd3d_dxgi.cpp, are the
 * shipped ones. They bring their own Vulkan and runtime substitutes.
 *
 * Left out, because the host cannot run them:
 *  - the shader contracts which compile HLSL (d3dcompiler is a Windows DLL),
 *  - the ones about video, the Direct3D 9 adapter capabilities and handle
 *    counts.
 * The order of the others is the one of ../contracts.cpp. Those about tracing
 * are here because they need the host's stand-in for ETW.
 *
 * tgd3d-contracts [first [last]]: with numbers, only that part of the list.
 */
#define main windows_contracts_main
#include "../contracts.cpp"
#undef main
#include "host_support.h"
#include <atomic>
#include <charconv>
#include <filesystem>
#include <thread>
#include <unistd.h>

/* Referenced by the renamed main() only. */
static void absent(const char *what)
{
   std::fprintf(stderr, "%s is not part of the host build\n", what);
   std::exit(1);
}
#define ABSENT(name) void name() { absent(#name); }
ABSENT(video_contracts)
ABSENT(frame_pacing_contracts)
ABSENT(legacy9_blend_contracts)
#undef ABSENT

/* The Vulkan driver and the kernel's fences, which other host programs have.
 * Only fence_import_contract() has two of these. */
namespace host {
static Fence sharedFences[2];
PFN_vkVoidFunction get_instance_proc_addr(VkInstance, const char *) { return nullptr; }
Fence *fence_from_handle(uint32_t handle) { return handle - 0x80 < 2 ? &sharedFences[handle - 0x80] : nullptr; }
}

/* Has to come first: a session which exists before the provider is registered
 * gets the first event already. */
static void trace_registration_contract()
{
   CHECK(trace_listening.load() && !host::trace_writes);
   host::trace_control(4, 1);
   trace(TGD3D_TRACE_OPEN_ADAPTER, S_OK, 1, 2);
   CHECK(host::trace_writes == 1 && trace_listening.load());
   host::trace_control(0, 0);
   CHECK(!trace_listening.load());
   std::puts("PASS: the first event reaches a session which waited for the provider");
}

static void trace_session_contract()
{
   const uint64_t qpc[4] = {1, 2, 3, 4}, value[6] = {1, 2, 3, 4, 5, 6};
   trace(TGD3D_TRACE_OPEN_ADAPTER, S_OK, 1, 2);
   uint64_t queries = host::trace_enabled_queries, writes = host::trace_writes;
   auto events = [&] {
      trace(TGD3D_TRACE_PACKED_STATE, S_OK, 1, 2);
      trace(TGD3D_TRACE_RESIDENCY_ERROR, E_FAIL, 1, 2);
      trace_timing(TGD3D_TIMING_SUBMIT, S_OK, 1, 1, qpc, value);
   };
   auto seen = [&](uint64_t asked, uint64_t written) {
      const bool same = host::trace_enabled_queries == queries + asked && host::trace_writes == writes + written;
      queries = host::trace_enabled_queries; writes = host::trace_writes;
      return same;
   };
   // ETW is not asked about single events while nobody listens.
   for (unsigned i = 0; i < 100; ++i) events();
   CHECK(!trace_enabled(TGD3D_TRACE_LEGACY9_DRAW) && !trace_enabled(TGD3D_TRACE_ERROR) && !trace_timing_enabled());
   CHECK(seen(0, 0));
   // With a session its level decides about each of them.
   host::trace_control(2, 1);
   CHECK(!trace_enabled(TGD3D_TRACE_LEGACY9_DRAW) && trace_enabled(TGD3D_TRACE_ERROR) && !trace_timing_enabled());
   CHECK(seen(3, 0)); events(); CHECK(seen(3, 1));
   host::trace_control(4, 1);
   CHECK(trace_enabled(TGD3D_TRACE_LEGACY9_DRAW) && trace_enabled(TGD3D_TRACE_ERROR) && trace_timing_enabled());
   CHECK(seen(3, 0)); events(); CHECK(seen(3, 3));
   host::trace_control(4, 2); // another keyword
   events(); CHECK(seen(3, 0));
   host::trace_control(0, 0);
   events(); CHECK(seen(0, 0) && !trace_timing_enabled());
   std::puts("PASS: events cost no call without a session and follow its level and keyword with one");
}

static void host_windows_contract()
{
   RECT a{-8, 0, 0, 4}, b{-6, 0, 2, 2};
   CHECK(IntersectRect(&a, &a, &b) && a.left == -6 && a.right == 0 && a.bottom == 2);
   b.left = 0;
   CHECK(!IntersectRect(&a, &a, &b) && !a.left && !a.top && !a.right && !a.bottom);
   void *p = _aligned_malloc(13, 2);
   CHECK(p && uintptr_t(p) % 2 == 0);
   _aligned_free(p);
   CHECK(!_aligned_malloc(13, 3));

   WCHAR wide[3]{};
   char bytes[3]{};
   CHECK(MultiByteToWideChar(CP_UTF8, 0, "xy", -1, nullptr, 0) == 3);
   SetLastError(ERROR_SUCCESS);
   CHECK(!MultiByteToWideChar(CP_UTF8, 0, "xy", -1, wide, 2) && GetLastError() == ERROR_INSUFFICIENT_BUFFER);
   CHECK(MultiByteToWideChar(CP_UTF8, 0, "xy", -1, wide, 3) == 3);
   CHECK(WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr) == 3);
   SetLastError(ERROR_SUCCESS);
   CHECK(!WideCharToMultiByte(CP_UTF8, 0, wide, -1, bytes, 2, nullptr, nullptr) &&
         GetLastError() == ERROR_INSUFFICIENT_BUFFER);
   CHECK(WideCharToMultiByte(CP_UTF8, 0, wide, -1, bytes, 3, nullptr, nullptr) == 3 && !strcmp(bytes, "xy"));

   HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
   CHECK(event && SetEvent(event));
   CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0 && WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
   BOOL signaled = FALSE;
   std::thread signal([&] { signaled = SetEvent(event); });
   const DWORD wake = WaitForSingleObject(event, 5000);
   signal.join();
   CHECK(signaled && wake == WAIT_OBJECT_0);
   for (unsigned i = 0; i < 8; ++i) {
      CHECK(SetEvent(event));
      std::atomic<unsigned> ready{0};
      DWORD result[2];
      auto wait = [&](unsigned slot) {
         ++ready;
         while (ready.load() < 2) std::this_thread::yield();
         result[slot] = WaitForSingleObject(event, 0);
      };
      std::thread first(wait, 0), second(wait, 1);
      first.join();
      second.join();
      CHECK((result[0] == WAIT_OBJECT_0 && result[1] == WAIT_TIMEOUT) ||
            (result[1] == WAIT_OBJECT_0 && result[0] == WAIT_TIMEOUT));
   }
   CHECK(CloseHandle(event));
}

/* Textures for video, when the system or the heap has no memory for them. */
static void process_memory_failure_contract()
{
   static unsigned errors; static HRESULT reported;
   errors = 0;
   Adapter adapter; Device dev; dev.adapter = &adapter; dev.caps = &adapter.vk.caps; adapter.videoEnabled = true;
   dev.um.pfnSetErrorCb = [](D3D10DDI_HRTCORELAYER, HRESULT hr) APIENTRY { reported = hr; ++errors; };
   Slice slice;
   for (int failing = 0; failing < 3; ++failing) { // the chunk, its place in the list, the memory
      if (failing < 2) programFailNewAfter = failing; else host::refuse_memory = true;
      const HRESULT hr = process_slice_alloc(&dev, 4096, &slice);
      programFailNewAfter = -1; host::refuse_memory = false;
      CHECK(hr == E_OUTOFMEMORY && !slice && dev.chunks.empty() && !errors);
   }
   for (const VkDeviceSize size : {VkDeviceSize(0), TG_GPU_MEMORY_BUDGET_BYTES + 1, ~VkDeviceSize(0)})
      CHECK(process_slice_alloc(&dev, size, &slice) == E_INVALIDARG && !slice && dev.chunks.empty());
   D3D10DDI_DEVICEFUNCS table = {}; resource_fill_table(&table);
   D3D10DDI_MIPINFO mip = {1280, 720, 1, 1280, 720, 1};
   D3D10DDIARG_CREATERESOURCE desc = {};
   desc.pMipInfoList = &mip; desc.ResourceDimension = D3D10DDIRESOURCE_TEXTURE2D; desc.Format = DXGI_FORMAT_NV12;
   desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1; desc.Usage = D3D10_DDI_USAGE_STAGING;
   alignas(Resource) unsigned char storage[sizeof(Resource)];
   host::refuse_memory = true;
   table.pfnCreateResource({&dev}, &desc, {storage}, {});
   host::refuse_memory = false;
   CHECK(errors == 1 && reported == E_OUTOFMEMORY && SUCCEEDED(dev.lost) && !dev.resources && dev.chunks.empty());
   table.pfnCreateResource({&dev}, &desc, {storage}, {});
   CHECK(errors == 1 && dev.chunks.size() == 1);
   table.pfnDestroyResource({&dev}, {storage});
   CHECK(errors == 1 && dev.chunks.empty());
   dev.lost = DXGI_ERROR_DEVICE_REMOVED;
   CHECK(process_slice_alloc(&dev, 4096, &slice) == DXGI_ERROR_DEVICE_REMOVED && !slice && dev.chunks.empty());
   std::puts("PASS: a texture of the process which gets no memory leaves nothing behind and is reported");
}

/* Without a queue of the runtime's Vulkan has the kernel open both fences. That can fail, and CreateDevice says why. */
static void fence_import_contract()
{
   struct Case { VkResult vulkan; HRESULT ddi; };
   static VkResult failure;
   static unsigned failing, semaphores, imported, created, destroyed[2];
   static HANDLE handles[2];
   static UINT64 values[2];
   Adapter adapter;
   for (const Case &c : {Case{VK_ERROR_DEVICE_LOST, D3DDDIERR_DEVICEREMOVED}, {VK_ERROR_OUT_OF_HOST_MEMORY, E_OUTOFMEMORY},
                         {VK_ERROR_INVALID_EXTERNAL_HANDLE, E_FAIL}}) {
      failure = c.vulkan;
      for (failing = 0; failing < 3; ++failing) { // The third time nothing fails.
         reset(); Device dev; init_device(dev, &adapter);
         dev.nvk = true; dev.runtimeFence = dev.runtimeIngress = 0;
         semaphores = imported = created = destroyed[0] = destroyed[1] = 0;
         handles[0] = handles[1] = nullptr;
         dev.vk.CreateSemaphore = [](VkDevice, const VkSemaphoreCreateInfo *, const VkAllocationCallbacks *, VkSemaphore *out) VKAPI_CALL {
            CHECK(semaphores < 2); *out = handle<VkSemaphore>(0x40 + semaphores++); return VK_SUCCESS;
         };
         dev.vk.ImportSemaphoreWin32HandleKHR = [](VkDevice, const VkImportSemaphoreWin32HandleInfoKHR *info) VKAPI_CALL {
            DWORD flags;
            CHECK(imported < 2 && !info->pNext && info->semaphore == handle<VkSemaphore>(0x40 + imported));
            CHECK(info->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT && GetHandleInformation(info->handle, &flags));
            handles[imported] = info->handle;
            return imported++ == failing ? failure : VK_SUCCESS;
         };
         dev.kt.pfnCreateSynchronizationObject2Cb = [](HANDLE, D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *a) APIENTRY -> HRESULT {
            CHECK(created < 2);
            a->hSyncObject = 0x80 + created; a->Info.MonitoredFence.FenceValueCPUVirtualAddress = &values[created++]; return S_OK;
         };
         dev.kt.pfnDestroySynchronizationObjectCb = [](HANDLE, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *a) APIENTRY -> HRESULT {
            CHECK(a->hSyncObject - 0x80 < created); ++destroyed[a->hSyncObject - 0x80]; return S_OK;
         };
         dev.kt.pfnWaitForSynchronizationObjectFromGpuCb = [](HANDLE, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMGPU *) APIENTRY -> HRESULT { return S_OK; };
         const unsigned opened = std::min(failing + 1, 2u);
         CHECK(sync_create(&dev) == (failing < 2 ? c.ddi : S_OK) && created == opened && imported == opened);
         DWORD flags;
         for (unsigned i = 0; i < opened; ++i) CHECK(!GetHandleInformation(handles[i], &flags)); // Vulkan has its own by then.
         CHECK(dev.runtimeFenceValue == (failing ? &values[0] : nullptr) && !setErrorCalls && SUCCEEDED(dev.lost));
         sync_destroy(&dev);
         for (unsigned i = 0; i < 2; ++i) CHECK(destroyed[i] == (i < created));
         CHECK(!dev.runtimeFence && !dev.runtimeIngress && !dev.runtimeFenceValue);
      }
   }
   std::puts("PASS: a fence which Vulkan cannot open fails the device with the reason, and leaves nothing behind");
}

struct Contract { const char *name; void (*run)(); };
#define C(name) {#name, [] { name(); }}
static const Contract contracts[] = {
   C(trace_registration_contract), C(trace_session_contract),
   C(clear_view_dimensions_contract), C(legacy_depth_rect_clear_contract), C(legacy9_blend_ddi_contracts),
   C(legacy9_shader_contracts), C(legacy9_shader_ddi_contracts), C(submission_record_contract), C(recycle_failure_contract),
   C(residency_use_contract), C(ambiguous_submit_idle_contract), C(final_quiesce_contract), C(recording_and_frame_boundaries),
   C(submission_contract), C(nonblocking_map), C(incomplete_fence_keeps_resources), C(amortized_processing_contract),
   C(retirement_oom_contract), C(completion_failure_propagates), C(removed_fence_never_completes), C(displayable_write_batches),
   C(shared_ownership_contract), C(ddi11_contracts), C(overlap_contracts), C(clear_view_contract), C(device_error_contract),
   C(rotated_views), C(graphics_storage_layout), C(state_rebind_contract), C(descriptor_contract), C(descriptor_scratch_contract),
   C(direct_binding_contract), C(repeated_draw_contract), C(draw_error_contract), C(empty_box_contract), C(packed_raster_contract), C(immutable_raster_contract), C(immutable_depth_contract),
   C(immutable_blend_contract), C(packed_additional_contract), C(indirect_draw_contract), C(readonly_depth_contract),
   C(color_tir_contract), C(independent_blend_contract), C(msaa_draw_resolve_contract), C(msaa_resolve_write_batches),
   C(msaa_srv_binding_contract), C(query_contract), C(query_failure_contract), C(so_producer_contract),
   C(presentation_rotation_contract), C(runtime_contracts), C(runtime_queue_contracts), C(resource_creation_contracts),
   C(offer_contracts), C(shader_program_contracts), C(sampled_depth_contract),
   {"sampled_depth_contract with handles", [] { sampled_depth_contract(true); }},
   C(device_contracts), C(query_recording_contract),
   {"query_recording_contract with handles", [] { query_recording_contract(true); }}, C(view_lifetime_contract), C(bound_views_contract),
   C(created_variant_contract), {"created_variant_contract with a disk cache", [] { created_variant_contract(true); }},
   {"shader_contract", [] { shader_contract(g_VS, true, "tgd3d-vs.spv"); shader_contract(g_PS, false, "tgd3d-ps.spv"); }},
   {"shader_cache_contracts", [] { shader_contract(g_VS, true, "tgd3d-vs.spv"); shader_cache_contracts(false); }},
   C(tess_shader_contract), C(host_windows_contract), C(process_memory_failure_contract), C(input_buffers_contract),
   C(call_queue_contracts), C(gm20b_draw_contract), C(gm20b_request::contract), C(lost_rotation_contract), C(native_contracts), C(memory_contracts),
   C(submit_contracts), C(device_creation_contract), C(fence_import_contract), C(memory_failure_contract),
};
#undef C

int main(int argc, char **argv)
{
   if (argc == 2 && !strcmp(argv[1], "--shader-cache-child")) {
      shader_cache_contracts(true);
      return 0;
   }
   const size_t count = std::size(contracts);
   const auto number = [&](int i) {
      size_t value = count;
      const char *end = argv[i] + std::strlen(argv[i]);
      const auto parsed = std::from_chars(argv[i], end, value);
      return parsed.ec == std::errc{} && parsed.ptr == end ? value : count;
   };
   const size_t first = argc > 1 ? number(1) : 0, last = argc > 2 ? number(2) : argc > 1 ? first : count - 1;
   if (argc > 3 || first > last || last >= count) {
      std::fprintf(stderr, "usage: %s [first [last]], the numbers of contracts from 0 to %zu\n", argv[0], count - 1);
      return 2;
   }
   /* The shader files which some contracts write, and the program contracts'
    * disk cache, go to a directory of their own. */
   char directory[] = "/tmp/tgd3d-contracts-XXXXXX";
   CHECK(mkdtemp(directory) && !chdir(directory));
   setenv("MESA_SHADER_CACHE_DIR", directory, 1);
   for (size_t i = first; i <= last; ++i) {
      std::printf("%02zu %s\n", i, contracts[i].name);
      std::fflush(stdout);
      contracts[i].run();
   }
   std::error_code ignored;
   std::filesystem::remove_all(directory, ignored);
   std::printf("%zu contracts passed\n", last - first + 1);
   return 0;
}
