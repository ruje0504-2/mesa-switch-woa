/* SPDX-License-Identifier: MIT
 *
 * Stands in for the two parts of the driver which no host program builds:
 * video decoding, and the Direct3D 9 adapter with its capability queries.
 */
#include "host_support.h"
#include "tgd3d.h"
#include "tgd3d_legacy9.h"

namespace tgd3d {

void video_fill_table(D3D11_1DDI_VIDEODEVICEFUNCS *) {}
HRESULT video_clear_output_view(Device *, void *, const FLOAT[4], const D3D10_DDI_RECT *, UINT) { return E_NOTIMPL; }
void video_adapter_init(Adapter *) {}
bool video_device_supported(const Device *) { return false; }
bool video_device_destroy(Device *) { return true; }

/* Single-sampled Direct3D 9 targets only. */
VkSampleCountFlags legacy9::target_sample_counts(Adapter *, DXGI_FORMAT, UINT) { return VK_SAMPLE_COUNT_1_BIT; }

}
