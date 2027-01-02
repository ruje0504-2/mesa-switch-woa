/* SPDX-License-Identifier: MIT
 *
 * The Direct3D 11 runtime as far as a host program needs one: it opens an
 * adapter and a device, and keeps the errors which the driver reports. What
 * the driver calls it for is in host_kernel.cpp.
 */
#include "host_support.h"

namespace host {

Adapter::Adapter()
{
   state.luid = adapter_luid;
   if (FAILED(state.vk.open(adapter_luid))) {
      fprintf(stderr, "adapter: %s\n", state.vk.failure);
      abort();
   }
}
Adapter::~Adapter()
{
   HOST_CHECK(!state.undrainedDevices);
   state.vk.close();
}
unsigned Adapter::without_memory()
{
   for (unsigned n = 0;; n++) {
      tgd3d::Adapter state;
      state.luid = adapter_luid;
      memory_fail(n);
      HRESULT hr;
      {
         const Inside here;
         hr = state.vk.open(adapter_luid);
      }
      const bool failed = memory_failed();
      kernel_return();
      HOST_CHECK(hr == (failed ? E_OUTOFMEMORY : S_OK));
      if (!failed) {
         state.vk.close();
         return n;
      }
      HOST_CHECK(!state.vk.module && !state.vk.instance && !state.vk.pdev && !state.vk.shaderCache && state.vk.failure[0]);
   }
}

static void APIENTRY set_error(D3D10DDI_HRTCORELAYER layer, HRESULT hr)
{
   auto *device = static_cast<Device11 *>(layer.handle);
   device->error = hr;
   device->removed |= trouble() && removal(hr);
   device->denied |= memory_recent() && hr == E_OUTOFMEMORY;
   ++device->errors;
}
static void APIENTRY amortize(D3D10DDI_HRTCORELAYER layer) { ++static_cast<Device11 *>(layer.handle)->amortized; }

Device11::Device11(Adapter &adapter, bool threads)
{
   fill_callbacks(&callbacks);
   core.pfnSetErrorCb = set_error;
   core.pfnPerformAmortizedProcessingCb = amortize;
   D3D10DDIARG_CREATEDEVICE args = {};
   args.hRTDevice.handle = this;
   args.Interface = D3D11_1_DDI_INTERFACE_VERSION;
   args.pKTCallbacks = &callbacks;
   args.p11_1DeviceFuncs = &ddi;
   args.hDrvDevice.pDrvPrivate = &slot;
   args.DXGIBaseDDI.pDXGIBaseCallbacks = &dxgi_callbacks;
   args.DXGIBaseDDI.pDXGIDDIBaseFunctions3 = &dxgi;
   args.hRTCoreLayer.handle = this;
   args.p11UMCallbacks = &core;
   args.Flags = 2u << 4 | (threads ? 0 : D3D10DDI_CREATEDEVICE_FLAG_DISABLE_EXTRA_THREAD_CREATION);
   args.ppfnRetrieveSubObject = &retrieve;
   HRESULT hr;
   {
      const Inside here;
      hr = tgd3d::CreateDevice({&adapter.state}, &args);
   }
   if (not_made(hr) && trouble()) {
      HOST_CHECK(!slot.state);
      kernel_check_device(this);
      throw Gone{};
   }
   if (FAILED(hr)) {
      fprintf(stderr, "CreateDevice: 0x%08x\n", (unsigned)hr);
      abort();
   }
   handle.pDrvPrivate = &slot;
   living_device = slot.state;
}
void Device11::flush()
{
   ddi.pfnFlush(handle, 0);
   if (state()->hContext) context_runtime(state()->hContext);
}
Device11::~Device11()
{
   living_device = nullptr;
   {
      const Inside here;
      ddi.pfnDestroyDevice(handle);
   }
   HOST_CHECK(!slot.state);
   kernel_check_device(this);
}

}
