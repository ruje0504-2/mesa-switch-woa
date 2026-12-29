/* SPDX-License-Identifier: MIT
 *
 * build.py ... shim_contracts. Exercise the stand-ins used by the stream
 * checks. Include the Vulkan layer here to substitute the underlying submit
 * without opening a device or adding test entry points to the layer.
 */
#include "host_vulkan.cpp"

static VkResult VKAPI_CALL submit(VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence)
{
   static unsigned attempts;
   return attempts++ ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static void submit_contract()
{
   using namespace host;
   driver_submit = submit;
   VkSemaphore first{}, second{}, alias{};
   for (auto out : {&first, &second, &alias})
      HOST_CHECK(create_semaphore({}, nullptr, nullptr, out) == VK_SUCCESS);
   Fence *f = S(first)->fence, *g = S(second)->fence;
   VkImportSemaphoreWin32HandleInfoKHR imported{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
   imported.semaphore = alias;
   imported.handle = reinterpret_cast<HANDLE>(reinterpret_cast<uintptr_t>(f) | 1);
   HOST_CHECK(import_semaphore({}, &imported) == VK_SUCCESS && S(alias)->fence == f);
   VkSemaphoreSignalInfo initial{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
   initial.semaphore = first;
   initial.value = 2;
   HOST_CHECK(signal_semaphore({}, &initial) == VK_SUCCESS);
   RenderWork pending;
   HOST_CHECK(!pending.can_signal(f, 2) && pending.can_signal(f, 3));
   pending.signals.push_back({f, 3});
   HOST_CHECK(!pending.can_signal(S(alias)->fence, 3) && !pending.can_signal(S(alias)->fence, 4));
   HOST_CHECK(pending.can_signal(g, 3));

   VkSemaphoreSubmitInfo signals[2]{};
   for (auto &s : signals) {
      s.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
      s.value = 3;
      s.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
   }
   signals[0].semaphore = alias;
   signals[1].semaphore = second;
   VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
   info.signalSemaphoreInfoCount = 2;
   info.pSignalSemaphoreInfos = signals;
   config.latency = 1;
   HOST_CHECK(queue_submit2({}, 1, &info, {}) == VK_ERROR_OUT_OF_HOST_MEMORY);
   HOST_CHECK(f->value == 2 && f->queued == 2 && !g->value && !g->queued);
   HOST_CHECK(!submissions && !outstanding_submissions());
   HOST_CHECK(queue_submit2({}, 1, &info, {}) == VK_SUCCESS);
   HOST_CHECK(submissions == 1 && outstanding_submissions() == 1);
   HOST_CHECK(f->value == 2 && f->queued == 3 && !g->value && g->queued == 3);
   complete_submissions(0);
   HOST_CHECK(f->value == 3 && g->value == 3 && !outstanding_submissions());
   destroy_semaphore({}, alias, nullptr);
   destroy_semaphore({}, second, nullptr);
   destroy_semaphore({}, first, nullptr);
}

static void residency_contract()
{
   using namespace tgd3d;
   Device dev;
   RuntimeResource *resource = nullptr;
   HOST_CHECK(runtime_private_create(&dev, {}, 4096, &resource) == S_OK);
   HOST_CHECK(runtime_offer(&dev, &resource, 1, D3DDDI_OFFER_PRIORITY{}) == S_OK);
   HOST_CHECK(runtime_make_resident(&dev, resource) == DXGI_ERROR_INVALID_CALL);
   HOST_CHECK(host::runtime_backing(resource) == host::Backing::Offered);
   HOST_CHECK(runtime_reclaim(&dev, &resource, 1, nullptr) == S_OK);
   HOST_CHECK(host::runtime_backing(resource) == host::Backing::Evicted);
   HOST_CHECK(runtime_make_resident(&dev, resource) == S_OK);
   HOST_CHECK(host::runtime_backing(resource) == host::Backing::Usable);
   HOST_CHECK(runtime_destroy(resource) == S_OK);

#ifndef HOST_DRIVER_SCANS_RESIDENCY
   // Discard a recording after residency failed. Destruction can remove
   // entries in the middle and at the head of the pending list.
   RuntimeResource *held[3]{};
   for (auto &p : held) {
      HOST_CHECK(runtime_private_create(&dev, {}, 4096, &p) == S_OK);
      HOST_CHECK(runtime_offer(&dev, &p, 1, D3DDDI_OFFER_PRIORITY{}) == S_OK);
      runtime_use(&dev, p);
      runtime_use(&dev, p);
   }
   HOST_CHECK(prepare_resource_residency(&dev) == DXGI_ERROR_INVALID_CALL);
   HOST_CHECK(runtime_destroy(held[1]) == S_OK);
   HOST_CHECK(runtime_destroy(held[2]) == S_OK && dev.usedAbsent == held[0]);
   HOST_CHECK(runtime_reclaim(&dev, held, 1, nullptr) == S_OK);
   ResidencyRestore restore{};
   HOST_CHECK(prepare_resource_residency(&dev, &restore) == S_OK);
   HOST_CHECK(!dev.usedAbsent && restore.allocations == 1);
   // Reuse the restored entry. The head succeeds and the next entry is
   // still offered. Like the runtime, count both attempts on this pass.
   for (unsigned i = 1; i < 3; ++i)
      HOST_CHECK(runtime_private_create(&dev, {}, 4096, &held[i]) == S_OK);
   HOST_CHECK(runtime_offer(&dev, held, 3, D3DDDI_OFFER_PRIORITY{}) == S_OK);
   for (auto p : held) runtime_use(&dev, p);
   HOST_CHECK(runtime_reclaim(&dev, &held[2], 1, nullptr) == S_OK);
   HOST_CHECK(prepare_resource_residency(&dev, &restore) == DXGI_ERROR_INVALID_CALL);
   HOST_CHECK(restore.allocations == 2 && dev.usedAbsent == held[1]);
   HOST_CHECK(host::runtime_backing(held[2]) == host::Backing::Usable);
   HOST_CHECK(host::runtime_backing(held[1]) == host::Backing::Offered);
   HOST_CHECK(runtime_destroy(held[2]) == S_OK);
   HOST_CHECK(runtime_destroy(held[0]) == S_OK && dev.usedAbsent == held[1]);
   HOST_CHECK(runtime_destroy(held[1]) == S_OK && !dev.usedAbsent);
   HOST_CHECK(prepare_resource_residency(&dev, &restore) == S_OK && !restore.allocations);
#endif
}

int main()
{
   submit_contract();
   residency_contract();
   puts("PASS: host queue and residency failures leave their previous state intact");
   return 0;
}
