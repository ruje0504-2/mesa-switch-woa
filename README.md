# Mesa Switch for Windows ARM64

This repository contains the GM20B WDDM kernel driver, the `tgd3d` Direct3D user-mode driver and the Mesa NVK Vulkan driver for Windows 11 ARM64 on Nintendo Switch. On the tested Switch Lite configuration, DWM uses `tgd3d` from the `tgd3d-vulkan` branch to render through NVK on the Tegra X1 GPU. This configuration uses WinX firmware and ACPI tables. The companion Windows driver project supplies its board drivers and NVDEC clocks. [WinX firmware](https://github.com/ruje0504-2/winx) · [Windows board drivers](https://github.com/ruje0504-2/Windows-for-Switch-Drivers)

## Switch Chromium for Windows ARM64

[Browser source and installation](tegra-x1-wddm/tools/switch-chromium/README.md) · [Download the ARM64 installer](tegra-x1-wddm/tools/switch-chromium/release/Switch-Chromium-ARM64.zip)

Switch Chromium can use NVDEC for clear H.264 web video while keeping WebGL and page compositing on software. [On-device results](tegra-x1-wddm/tools/switch-chromium/tests/acceptance.json) cover Bilibili playback on driver .164 and a synthetic 720p test. This optional browser does not install a driver or change the selected baseline.

## Switch Lite performance

The owner reported the following results on the [current desktop baseline](tegra-x1-wddm/docs/graphics-baseline.json) with `cfdde169` and KMD `0.1.0.165`.

| Workload | Owner-reported result |
| --- | --- |
| Chinese Paladin 4 (PAL4 / 仙剑奇侠传四), indoors | **60+ FPS** |
| Chinese Paladin 4, combat | **100+ FPS** |
| FP32 compute throughput | **About 50%** of the throughput measured with NVIDIA’s proprietary driver |

These frame rates apply to the two reported scenes. Frame-time traces and the FP32 benchmark configuration are unavailable.

## Hardware status

### Switch Lite (HDH-001): selected daily GPU baseline

The [selected desktop profile](tegra-x1-wddm/docs/graphics-baseline.json) uses tgd3d and NVK from [`cfdde169`](https://github.com/ruje0504-2/mesa-switch-woa/commit/cfdde169e218ecb36965ac6b4365b2f432c40a68). It retains the signed KMD `0.1.0.165` from `375d0837`, the firmware and the Vulkan forwarder.

The owner approved this profile on boot **162118**. [Permanent boot readback](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/permanent-readback.json) confirmed all ten component hashes, GPU Code 0 and the expected modules in DWM and Explorer. Both processes kept their IDs. Approval required no restart and left no one-use permit or pending approval.

The [previous `bec0efe0` profile](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/previous-device-baseline.json) passed the read-only recovery check. A restart under the new permanent approval and an actual rollback remain untested. [All 82 open faults](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/selection-faults.json) remain tracked.

### Earlier .165 desktop with tgd3d 6d35815e

The [earlier profile](tegra-x1-wddm/docs/owner-baseline-165-6d35815e-20261227/qualification.json) combined the .165 KMD from 375d0837, tgd3d from 6d35815e and NVK from cb4221dc. Commit 418afb73 records their local integration. The owner selected the exact desktop package on boot 161645. [Permanent approval](tegra-x1-wddm/docs/owner-baseline-165-6d35815e-20261227/permanent-readback.json) covers all ten component hashes. The previous .165 package remains available for recovery. On the [planned restart](tegra-x1-wddm/docs/owner-baseline-165-6d35815e-20261227/permanent-restart.json), boot 161746, the GPU returned Code 0 and both desktop processes loaded the selected components. No one-use or pending grant remained.

ARM64, ARM64EC and x64 clients completed FL11_0 pixel readback. The x86 private DLL exports and ICD handshake succeeded. System D3D11 creation returned 0x887a0004 for x86 FL11_0 and ARM64 FL11_1. The owner stopped further workload testing. Desktop selection leaves the DWM PID change, lost EMC telemetry, PAL4 audio and all 82 tracked faults open. Use software rendering for WebGL.

### Earlier .165 desktop selection

**KMD 0.1.0.165** at `375d0837` was the Switch Lite
[previous desktop selection](tegra-x1-wddm/docs/owner-baseline-165-20261227/qualification.json). The other nine components
match .164, including tgd3d at `9aaa2ca0` and NVK at `b2272ede`.
All 11 checked devices reported Code 0 on boot 161371. On the
[restart after permanent approval](tegra-x1-wddm/docs/owner-baseline-165-20261227/permanent-restart.json),
boot 161460, the GPU reported Code 0. DWM and Explorer loaded the expected
modules. All ten component hashes matched the [approval](tegra-x1-wddm/docs/owner-baseline-165-20261227/permanent-readback.json).
Keep the [.164 profile](tegra-x1-wddm/docs/owner-baseline-165-20261227/previous-device-baseline.json) for recovery.
A power-off boot, games and GPU performance remain outside this desktop selection.

**1080p H.264 playback still falls back to software.** Reserving the NVDEC
workspace before picture surfaces cleared the first-frame failure in the
[1080p test](tegra-x1-wddm/docs/owner-baseline-165-20261227/nvdec-1080p.json). The release decoder returned 240 of
240 frames in 17.77 seconds with readback. On the same 30 fps clip, the
browser drew 12 hardware frames after the restart before switching back.
The direct KMT diagnostic also fell behind. Live 1080p streaming remains unverified.

**Open issue — hardware WebGL can hang or crash the device. Use software
rendering for WebGL.** The [owner report](tegra-x1-wddm/docs/games-163-20261227/webgl-hardware-path.json)
covers .163. The issue remains open on the .165 baseline. Leave WebGL
disabled when a browser cannot provide a reliable software path.
Video decoding has a separate acceleration path.

### Current desktop components

[Desktop qualification](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/qualification.json) · [Boot approval](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/permanent-grant.json)

| Component | Implementation | SHA-256 prefix |
| --- | --- | --- |
| WDDM kernel driver | 0.1.0.165 (`375d0837`) | `fde144735fb9` |
| tgd3d | ARM64X for ARM64 and ARM64EC (`cfdde169`) | `6dea6f8b5af3` |
| NVK native ARM64 | `tg_nvk_arm64.dll` (`cfdde169`) | `1cc551282924` |
| NVK x64 and ARM64EC clients | `tg_nvk_x64.dll` (`cfdde169`) | `da8cc0e972e7` |
| NVK system entry | `libvulkan_nouveau.dll`, retained forwarder | `3ca2d9eb0fdf` |
| Private x86 tgd3d | `TegraGpuD3DVk.dll` (`cfdde169`) | `07a76968c7d5` |
| Private x86 NVK | `libvulkan_nouveau.dll` (`cfdde169`) | `3e8d0a606161` |

The [selection snapshot](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/selection-faults.json) retains 93 records, 82 open.
The [live replacement timeout](tegra-x1-wddm/docs/games-163-20261227/pnp-query-remove-160704.json)
occurred while .163 was active. Close the boot grant and restart first.
Verify the service has stopped before changing packages. Keep the latest
fault history when restoring. [Outstanding work](NEXT_QUEUE.md)

The platform baseline is SD 0.5.1.12, SIO 0.2.8.1, I²C 1.0.0.12, Fan 1.0.0.38
and the retained Stage 1 v2 drivers/Pacecar. SD dump capture remains unverified
and was waived; I²C boot159040 still recorded one `0x3C` timeout. SIO idle RX
no longer uses high-resolution slices, but new steady-idle/War3 interrupt-rate
measurements were waived. [Platform acceptance table](https://github.com/ruje0504-2/Windows-for-Switch-Drivers/blob/e48c732002eff7a9ba7c5fddab8159c932818654/README.md)

Prior Q35/KMD158 measurements remain in the [original qualification](tegra-x1-wddm/docs/q35-desktop-0x133-20261203/qualification.json).
The earlier War3/FTE and Q27 results belong to their original packages.
DC column scan, four-direction transitions, dock/DP output and unresolved
interactive cases retain their previous status; the owner selection does not
supply new physical-display evidence.

### FL11_1 exposure and the open WebGL fault

Desktop and ordinary application processes default to **FL11_0**, without
advertising the WDDM 2.0 / DXGI 1.4 path. FL11_1 implementation remains in the
source. The supplied manual WebGL launcher opts only its child environment in
with `TGD3D_WDDM20_APPLICATION=1` and `TGD3D_FL11_1_APPLICATION=1`; it uses a
separate browser profile and does not change machine or user settings.
The installed desktop launcher was not updated or run during this closing task.

Hardware WebGL was not retried for this selection. Its stop code and
root cause are unknown. The Widgets 0x133 photograph and the 147 preemptions
observed in Warcraft III are separate evidence.
[Open faults](tegra-x1-wddm/docs/open-faults.json) ·
[Recorded limitations](tegra-x1-wddm/docs/mpo-disabled-20261201/qualification.json)

At the owner's request, the roughly 12 GB local DC historical evidence directory
was deleted to recover disk space. Tracked fault summaries, their existing hashes,
and the current/previous rollback packages remain. Deleted raw ETL and old build
artifacts are not represented as still available.

### Initial Switch, revised Switch and OLED

The GPU source is shared across Icosa (T210), Iowa, Hoag and Aula (T210B01),
with board and power differences kept at their corresponding interfaces.
The companion WinX preparation prefers **SwitchFan + SPB** and retains the
existing **SwBatt** route as an alternative. Conflicting owners of the same
I2C/power endpoint must not run together. Local builds and source-based board
integration do not establish hardware support for an untested model; the Lite
qualification above does not qualify Icosa, Iowa or Aula or the new WinX
peripheral packages.

OLED contributors [Tsunami714!](https://github.com/Tsunami714a) and
[DanilKhmyrov](https://github.com/DanilKhmyrov) supplied independent bring-up
results. The November 30, 23:40 report, based on merging `3bd9dcba12c` at
`55569987d88`, reports GPU DWM, successful hardware D3D11 creation at FL11_0
and correct Clear pixel readback. It attributes the reported Code 43 to an
unarmed one-use boot permission. That report also records one process-exit hang
in three tests. The owner subsequently reported a smooth SwBatt desktop after
the `step.log` fix; the earlier stutter should not be attributed to SwBatt itself.
These are contributor/owner observations, not OLED acceptance performed with
this Lite. Historical hangs and the separately reported `0x10E` bugcheck are
retained in the port records.
[Earlier OLED review](tegra-x1-wddm/docs/OLED_WDDM_QUERY_REVIEW_20261127.md) ·
[Contributor repository](https://github.com/DanilKhmyrov/windows-switch)

### Switch Lite feature tests

| Area | Result on the build linked for each test |
| --- | --- |
| Desktop and internal panel | The fixed 90° desktop uses GPU prerotation and row scan, with a 1280×720 desktop on the native 720×1280 panel. The mode persisted across restart. An ordinary DWM window passed move, resize, minimize, restore and close checks. DC column scan and reliable switching between all four orientations remain open. [Display baseline](tegra-x1-wddm/docs/ROW_SCAN_BASELINE_20261116.md) · [Window checks](tegra-x1-wddm/docs/VKCUBE_ACCEPTANCE_20261116.md) |
| Native Win32 Vulkan | On the earlier fixed-landscape build, ARM64 `vkcube` rendered through NVK on GM20B in a GDI/DWM window. The timed run lasted 300.289 seconds and exited normally. Resize and recovery after occlusion were observed on the panel. [Components, timing and observations](tegra-x1-wddm/docs/VKCUBE_ACCEPTANCE_20261116.md) |
| H.264 hardware decoding | D3D11VA drove NVDEC in separate 720p and 1080p runs. Each decoded six frames that matched an independent NV12 reference. The 1080p test presented all six in a 640×360 window, showed the color pattern on the panel and closed to the desktop. Sustained playback and load-related restarts remain under investigation. 2K and 4K device tests are deferred. [720p run](tegra-x1-wddm/docs/NVDEC_720_COMPOSITOR_OPEN_20261117.json) · [1080p run](tegra-x1-wddm/docs/NVDEC_1080_D3D11VA_20261117.json) · [Restart observations](tegra-x1-wddm/docs/LOAD_STABILITY_FOLLOWUP_20261116.json) |
| Direct3D 9/10/11 games | FTEQW loaded a LibreQuake map through x86, x64 and ARM64EC DXVK on the tested Lite. Each run handled input and returned to the desktop with exit code zero. [Game measurements](tegra-x1-wddm/docs/DXVK_ZINK_GAME_MATRIX_20261118.json) See [current PAL4 frame rates](#switch-lite-performance). PAL4 audio remains unresolved. An earlier Warcraft III run reached a map through NVK at roughly 12 FPS in the owner’s photo. [November 27 game runs and photo](tegra-x1-wddm/docs/game-runs-20261127/README.md) |
| Earlier driver milestones | The `.87` KMD passed native Vulkan triangle readback. The `.130` display driver showed verified RGB bars. The `.144` driver passed Win32 Vulkan sharing, GPU access after producer release and re-export, with 32,768 payload words and 512 guards checked. [Display evidence](tegra-x1-wddm/docs/NATIVE_STARTUP_RESULT.md) · [Sharing evidence](tegra-x1-wddm/docs/VULKAN_WIN32_MEMORY.md) |
| OpenGL and the earlier desktop frontend | FTEQW also ran the LibreQuake map through x86 and x64 Zink. Development of the earlier Gallium/Zink desktop path on `main` is paused. [Application tests](tegra-x1-wddm/docs/DXVK_GAMES.md) [Earlier desktop results](tegra-x1-wddm/docs/NATIVE_DESKTOP_158.md) |

The 1080p run retained the Handheld profile, CPU DFLL, fan mode 1 and the 85% charge target. Direct Flip is deferred. Full Vulkan conformance remains a long-term goal, with version-appropriate VK-GL-CTS coverage still pending. [Power and display readback](tegra-x1-wddm/docs/NVDEC_1080_D3D11VA_20261117.json) · [Development handoff](tegra-x1-wddm/docs/TGD3D_COLD_BOOT_HANDOFF_20261113.md)

The Windows NVK backend uses KMT for allocations, GPU virtual addresses,
submissions and monitored fences. The KMD uses dynamically allocated system
memory under VidMm with a **512 MiB** adapter ceiling.

- [Windows NVK backend](src/nouveau/vulkan/nvkmd/windows/) and its ARM64 build.
- [Tegra X1 WDDM source and board integration](tegra-x1-wddm/).
- [Build and porting guide](tegra-x1-wddm/docs/PORTING.md) and [hardware status](tegra-x1-wddm/docs/STATUS.md).
- [Native scanout evidence](tegra-x1-wddm/docs/NATIVE_STARTUP_RESULT.md) and [Direct3D/DWM work](tegra-x1-wddm/docs/PORTING.md#direct3d-umd-and-dwm).
- [RADV `wddm2` reference and compatibility notes](tegra-x1-wddm/docs/PORTING.md#radv-windows-reference) for WDDM, Win32 presentation, Direct3D and Zink.
- [Upstream and downstream](tegra-x1-wddm/UPSTREAM.md) and [license map](tegra-x1-wddm/LICENSE.md).
- [Horizon OS documentation from mesa-switch](README.rst).

The Windows NVK code retains Mesa's MIT license. Each source file retains
its existing license and notices. [Mesa license policy](https://docs.mesa3d.org/license.html)
