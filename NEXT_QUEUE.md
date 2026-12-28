# Next queue after owner baseline selection

## Current GPU baseline · 2026-12-29

The [selected desktop](tegra-x1-wddm/docs/graphics-baseline.json) pairs the signed .165 KMD from `375d0837` with tgd3d and NVK from `cfdde169`.
[Boot 162118](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/permanent-readback.json) confirms permanent approval and GPU Code 0. A subsequent boot remains unverified.
Keep the [`bec0efe0` profile](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/previous-device-baseline.json) for recovery. Close the grant and reboot before replacing a running driver.

The owner reported [60+ FPS indoors and 100+ FPS in combat in PAL4](README.md#switch-lite-performance). Reproduce the separate FP32 throughput gap against NVIDIA’s proprietary driver with the same workload and clocks.

Profile the [1080p H.264 path](tegra-x1-wddm/docs/owner-baseline-165-20261227/nvdec-1080p.json). The initial allocation now succeeds.
Measure the cost of tiled NV12 readback, escape buffer copies, D3D staging and browser transport separately. Check the 720p transition and seeks as well as continuous 1080p playback. Keep the browser fallback active.

Hardware WebGL hangs and crashes remain open. **Use software rendering for WebGL.**
The Widgets watchdog, Warcraft III loading failure and PAL4 audio and rendering issues still need separate validation.

## Earlier platform and GPU decisions · 2026-12-04

The owner instruction on December 4, 2026 was: “不用了，全部确认验收，晋升基线”.
That closeout selected KMD 0.1.0.161, tgd3d4358074b, SwitchSio0.2.8.1,
Tegra210I2c1.0.0.12 and nvtsdhc0.5.1.12. Further closeout workload tests are
waived. This changes the acceptance basis, not the recorded measurements.

| Closeout item | Decision / remaining limitation |
| --- | --- |
| SIO idle/War3 IRQ and lost batches | Owner accepted; remaining hardware measurements waived. Historical158598 restart stays open. |
| I²C1.0.0.12 | Owner accepted; three Code0 instances. The0x3C timeout recurred on159040; no root-cause closure. |
| KMD161 | Owner selected; separate graphics matrix waived. One-use159314 and permanent159404 identity/Code0/ACL readbacks retained. |
| SD0.5.1.12 | Owner accepted runtime; dump capture/debugger verification deferred. No further forced crash. |
| tgd3d4358074b | Owner selected; remaining D3D9Ex5/5 and same-clock FTE A/B waived. No claimed performance gain or zero-watchdog result. |

The full [fault ledger](tegra-x1-wddm/docs/open-faults.json) remains authoritative.
[Selection](tegra-x1-wddm/docs/owner-baseline-20261204/qualification.json) and
[component identities](tegra-x1-wddm/docs/graphics-baseline.json) distinguish
owner selection from measured results. The six existing dxbc-spirv local
changes are preserved byte-for-byte.

The wider project queue retains Q26 runtime wait/-fps30/60/0 attribution,
Q31 public WOW D3D11, Q28 remaining DXVK failures and Q29 Zink follow-up.
Those are future work, not passed tests in this closeout. Q30 remains
hardware-blocked. Do not restart the waived suites automatically.

Historical owner-restart boot 159477 recorded 11/11Code0 and permanent permission.85 temporary tasks and3 temp directories removed; no trial token or E2 helper service remains. The prior three-root archive is retained on the host with SHA-256 `9ab6b3be8f7d41f9fabae972934a9aa422430e166036d8ddbb50c46b4170f829`.
