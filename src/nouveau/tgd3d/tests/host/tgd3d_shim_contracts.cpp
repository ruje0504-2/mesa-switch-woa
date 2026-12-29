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
   VkSemaphore semaphore{};
   HOST_CHECK(create_semaphore({}, nullptr, nullptr, &semaphore) == VK_SUCCESS);
   Fence *f = S(semaphore)->fence;
   f->value = f->queued = 2;
   RenderWork pending;
   HOST_CHECK(!pending.can_signal(f, 2) && pending.can_signal(f, 3));
   pending.signals.push_back({f, 3});
   HOST_CHECK(!pending.can_signal(f, 4));

   VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
   signal.semaphore = semaphore;
   signal.value = 3;
   signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
   VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
   info.signalSemaphoreInfoCount = 1;
   info.pSignalSemaphoreInfos = &signal;
   HOST_CHECK(queue_submit2({}, 1, &info, {}) == VK_ERROR_OUT_OF_HOST_MEMORY);
   HOST_CHECK(f->value == 2 && f->queued == 2 && !submissions && !outstanding_submissions());
   HOST_CHECK(queue_submit2({}, 1, &info, {}) == VK_SUCCESS);
   complete_submissions(0);
   HOST_CHECK(f->value == 3 && f->queued == 3 && submissions == 1 && !outstanding_submissions());
   destroy_semaphore({}, semaphore, nullptr);
}

static void residency_contract()
{
   using namespace tgd3d;
   Device dev;
   RuntimeResource *resource = nullptr;
   HOST_CHECK(runtime_private_create(&dev, {}, 4096, &resource) == S_OK);
   HOST_CHECK(runtime_offer(&dev, &resource, 1, D3DDDI_OFFER_PRIORITY{}) == S_OK);
   HOST_CHECK(runtime_make_resident(&dev, resource) == DXGI_ERROR_INVALID_CALL);
   HOST_CHECK(runtime_reclaim(&dev, &resource, 1, nullptr) == S_OK);
   HOST_CHECK(host::runtime_backing(resource) == host::Backing::Evicted);
   HOST_CHECK(runtime_make_resident(&dev, resource) == S_OK);
   HOST_CHECK(host::runtime_backing(resource) == host::Backing::Usable);
   HOST_CHECK(runtime_destroy(resource) == S_OK);
}

int main()
{
   submit_contract();
   residency_contract();
   puts("PASS: host queue and residency failures leave their previous state intact");
   return 0;
}
