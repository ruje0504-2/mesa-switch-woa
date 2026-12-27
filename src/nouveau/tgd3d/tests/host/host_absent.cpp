/* SPDX-License-Identifier: MIT
 *
 * Stands in for video decoding, the one part of the driver which no host
 * program builds: a device without it.
 */
#include "host_support.h"
#include "tgd3d.h"

namespace tgd3d {

void video_fill_table(D3D11_1DDI_VIDEODEVICEFUNCS *) {}
HRESULT video_clear_output_view(Device *, void *, const FLOAT[4], const D3D10_DDI_RECT *, UINT) { return E_NOTIMPL; }
void video_adapter_init(Adapter *) {}
bool video_device_supported(const Device *) { return false; }
bool video_device_destroy(Device *) { return true; }

}
