/* SPDX-License-Identifier: MIT */
#define WIN32_NO_STATUS
#include "context.h"
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <d3dkmthk.h>

LONG
tg_kmt_create_native_test_context(const struct tg_kmt_device *dev,
                                  uint32_t *context)
{
   D3DKMT_CREATECONTEXTVIRTUAL args = {
      .hDevice = dev->handle, .EngineAffinity = 1,
      .ClientHint = D3DKMT_CLIENTHINT_UNKNOWN,
   };
   LONG s = D3DKMTCreateContextVirtual(&args);
   if (!s)
      *context = args.hContext;
   return s;
}

void
tg_kmt_test_status(const struct tg_kmt_device *dev, struct device_status *out)
{
   D3DKMT_GETDEVICESTATE args = {
      .hDevice = dev->handle, .StateType = D3DKMT_DEVICESTATE_EXECUTION,
   };
   *out = (struct device_status){.page_query = TG_KMT_NOT_SUPPORTED};
   out->query = D3DKMTGetDeviceState(&args);
   if (out->query < 0)
      return;
   out->state = (uint32_t)args.ExecutionState;
   if (args.ExecutionState != D3DKMT_DEVICEEXECUTION_ERROR_DMAPAGEFAULT)
      return;
   args = (D3DKMT_GETDEVICESTATE){
      .hDevice = dev->handle, .StateType = D3DKMT_DEVICESTATE_PAGE_FAULT,
   };
   out->page_query = D3DKMTGetDeviceState(&args);
   if (out->page_query >= 0) {
      const D3DKMT_DEVICEPAGEFAULT_STATE *page = &args.PageFaultState;
      out->page_flags = (uint32_t)page->PageFaultFlags;
      out->page_code = page->FaultErrorCode.IsDeviceSpecificCode |
                       ((uint32_t)page->FaultErrorCode.GeneralErrorCode << 1);
      out->fault_address = page->FaultedVirtualAddress;
   }
}
