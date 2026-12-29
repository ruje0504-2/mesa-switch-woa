# Mesa Switch for Windows ARM64

Windows 11 ARM64 graphics drivers for the Nintendo Switch’s Tegra X1 GPU. The stack combines WDDM, tgd3d (Direct3D) and Mesa NVK (Vulkan).

[Build guide](tegra-x1-wddm/docs/PORTING.md) · [WinX firmware](https://github.com/ruje0504-2/winx) · [Board drivers](https://github.com/ruje0504-2/Windows-for-Switch-Drivers) · [Open issues](NEXT_QUEUE.md)

## Hardware status

**Switch Lite (HDH-001)** · Windows 11 ARM64 · [Test details](tegra-x1-wddm/docs/STATUS.md)

| Component | Switch Lite status |
| --- | --- |
| Display | [1280×720 landscape](tegra-x1-wddm/docs/ROW_SCAN_BASELINE_20261116.md) uses row scan. Desktop column scan and Independent Flip remain unverified. |
| WDDM | The Lite reported `0.1.0.167` on 2026-12-29. The [repository baseline](tegra-x1-wddm/docs/graphics-baseline.json) is `0.1.0.165`. |
| [tgd3d](src/nouveau/tgd3d/) | The [current source](src/nouveau/tgd3d/tgd3d_entry.cpp) offers FL11_1 by default when the backend qualifies. |
| [Vulkan](tegra-x1-wddm/docs/VKCUBE_ACCEPTANCE_20261116.md) | ARM64 `vkcube` ran for five minutes on GM20B. Full conformance remains open. |
| Unity DX11 | One game crashed twice with tgd3d and ran with DXVK. [Cause under investigation](tegra-x1-wddm/docs/STATUS.md). |
| H.264 | NVDEC worked on [browser samples](tegra-x1-wddm/tools/switch-chromium/tests/acceptance.json) through 720p. [1080p playback](tegra-x1-wddm/docs/owner-baseline-165-20261227/nvdec-1080p.json) fell back to software. |

### Known issues

- **Use software WebGL.** [Hardware WebGL](tegra-x1-wddm/docs/games-163-20261227/webgl-hardware-path.json) can hang or crash the device. PAL4 audio remains unresolved.
- Before [replacing the display driver](tegra-x1-wddm/docs/games-163-20261227/pnp-query-remove-160704.json), close the boot grant, restart and confirm the service has stopped. Preserve the [fault history](tegra-x1-wddm/docs/open-faults.json).

## Switch Chromium for Windows ARM64

[**0.4.1**](tegra-x1-wddm/tools/switch-chromium/README.md) · H.264 via NVDEC · Software WebGL and page compositing

## Test history

### Switch Lite performance

| Test | Owner-reported result on .165 |
| --- | --- |
| Chinese Paladin 4 (仙剑奇侠传四) | **60+ FPS** indoors · **100+ FPS** in combat |
| FP32 throughput | **~50%** of the throughput with NVIDIA’s proprietary driver |

<a id="current-desktop-components"></a>

<details>
<summary>Published .165 desktop components and recovery</summary>

The [published manifest](tegra-x1-wddm/docs/graphics-baseline.json) pairs KMD `375d0837` with tgd3d and NVK `cfdde169`. [Boot 162118](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/permanent-readback.json) confirmed permanent approval, Code 0 and all ten hashes. [Recovery profile](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/previous-device-baseline.json)

| Driver | Target | SHA-256 prefix |
| --- | --- | --- |
| WDDM `0.1.0.165` | ARM64 | `fde144735fb9` |
| tgd3d | ARM64X (ARM64 + ARM64EC) | `6dea6f8b5af3` |
| NVK | ARM64 | `1cc551282924` |
| NVK | x64 / ARM64EC | `da8cc0e972e7` |
| Vulkan forwarder | System | `3ca2d9eb0fdf` |
| tgd3d | Private x86 | `07a76968c7d5` |
| NVK | Private x86 | `3e8d0a606161` |

[Qualification](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/qualification.json) · [Boot approval](tegra-x1-wddm/docs/owner-baseline-165-cfdde169-20261229/permanent-grant.json) · [Full hashes](tegra-x1-wddm/docs/graphics-baseline.json)

</details>

<details>
<summary>Previous Switch Lite baselines and recovery</summary>

#### Earlier .165 desktop with tgd3d 6d35815e

The [earlier profile](tegra-x1-wddm/docs/owner-baseline-165-6d35815e-20261227/qualification.json) combined the .165 KMD from 375d0837, tgd3d from 6d35815e and NVK from cb4221dc. Commit 418afb73 records their local integration. The owner selected the exact desktop package on boot 161645. [Permanent approval](tegra-x1-wddm/docs/owner-baseline-165-6d35815e-20261227/permanent-readback.json) covers all ten component hashes. The previous .165 package remains available for recovery. On the [planned restart](tegra-x1-wddm/docs/owner-baseline-165-6d35815e-20261227/permanent-restart.json), boot 161746, the GPU returned Code 0 and both desktop processes loaded the selected components. No one-use or pending grant remained.

ARM64, ARM64EC and x64 clients completed FL11_0 pixel readback. The x86 private DLL exports and ICD handshake succeeded. System D3D11 creation returned 0x887a0004 for x86 FL11_0 and ARM64 FL11_1. The owner stopped further workload testing. Desktop selection leaves the DWM PID change, lost EMC telemetry, PAL4 audio and all 82 tracked faults open. Use software rendering for WebGL.

#### Earlier .165 desktop selection

**KMD 0.1.0.165** at `375d0837` was the Switch Lite
[previous desktop selection](tegra-x1-wddm/docs/owner-baseline-165-20261227/qualification.json). The other nine components
match .164, including tgd3d at `9aaa2ca0` and NVK at `b2272ede`.
All 11 checked devices reported Code 0 on boot 161371. On the
[restart after permanent approval](tegra-x1-wddm/docs/owner-baseline-165-20261227/permanent-restart.json),
boot 161460, the GPU reported Code 0. DWM and Explorer loaded the expected
modules. All ten component hashes matched the [approval](tegra-x1-wddm/docs/owner-baseline-165-20261227/permanent-readback.json).
Keep the [.164 profile](tegra-x1-wddm/docs/owner-baseline-165-20261227/previous-device-baseline.json) for recovery.
A power-off boot, games and GPU performance remain outside this desktop selection.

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

</details>

<details>
<summary>Display, Vulkan, video and game tests</summary>

### Switch Lite feature tests

| Area | Earlier results |
| --- | --- |
| [Desktop](tegra-x1-wddm/docs/ROW_SCAN_BASELINE_20261116.md) | The 1280×720 desktop persisted across restart. Four-way rotation remains incomplete. |
| [Vulkan](tegra-x1-wddm/docs/VKCUBE_ACCEPTANCE_20261116.md) | ARM64 `vkcube` ran for five minutes, handled resizing and exited normally. |
| NVDEC | Six decoded frames matched the reference at both [720p](tegra-x1-wddm/docs/NVDEC_720_COMPOSITOR_OPEN_20261117.json) and [1080p](tegra-x1-wddm/docs/NVDEC_1080_D3D11VA_20261117.json). [Restart observations](tegra-x1-wddm/docs/LOAD_STABILITY_FOLLOWUP_20261116.json) |
| [Direct3D](tegra-x1-wddm/docs/DXVK_ZINK_GAME_MATRIX_20261118.json) | FTEQW ran via DXVK on x86, x64 and ARM64EC. An [earlier Warcraft III run](tegra-x1-wddm/docs/game-runs-20261127/README.md) reached about 12 FPS. [Current PAL4 results](#switch-lite-performance) |
| Driver milestones | The .87 KMD passed Vulkan readback, .130 showed [RGB bars](tegra-x1-wddm/docs/NATIVE_STARTUP_RESULT.md) and .144 passed [memory sharing](tegra-x1-wddm/docs/VULKAN_WIN32_MEMORY.md). |
| [OpenGL](tegra-x1-wddm/docs/DXVK_GAMES.md) | FTEQW ran via Zink on x86 and x64. Work on the [Gallium/Zink desktop](tegra-x1-wddm/docs/NATIVE_DESKTOP_158.md) is paused. |

Direct Flip and full Vulkan conformance remain open. [Development handoff](tegra-x1-wddm/docs/TGD3D_COLD_BOOT_HANDOFF_20261113.md)

#### FL11_1 exposure and the open WebGL fault

The .165 profile defaulted to FL11_0. Its manual launcher requested FL11_1
and WDDM 2.0 for the child process only. In [current source](src/nouveau/tgd3d/tgd3d_entry.cpp),
`TGD3D_FL11_1_APPLICATION=0` caps a process at FL11_0. The WDDM 2.0 / DXGI 1.4
interface still requires `TGD3D_WDDM20_APPLICATION=1`.

The .165 desktop test did not retry hardware WebGL. Its stop code and
root cause are unknown. The Widgets 0x133 photograph and the 147 preemptions
observed in Warcraft III are separate evidence.
[Open faults](tegra-x1-wddm/docs/open-faults.json) ·
[Recorded limitations](tegra-x1-wddm/docs/mpo-disabled-20261201/qualification.json)

At the owner's request, the roughly 12 GB local DC historical evidence directory
was deleted to recover disk space. Tracked fault summaries, their existing hashes,
and the current/previous rollback packages remain. Deleted raw ETL and old build
artifacts are not represented as still available.

</details>

<details>
<summary>Other Switch models and OLED contributor reports</summary>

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

</details>

## Development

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
