# Windows ARM64 NVK backend

This experimental NVK backend opens the Windows display kernel adapter
identified by the OS LUID. It uses KMT for VidMm allocations, GPU virtual
addresses, command submission and monitored fences. The matching GM20B
miniport must advertise the native-submit adapter ABI. The adapter,
allocation and submit headers in this directory are shared with the KMD.

Build from the Mesa checkout with LLVM-MinGW ARM64, Rust's
`aarch64-pc-windows-gnullvm` target, Meson, Ninja and bindgen. Build
`mesa_clc` and `vtn_bindgen2` for the build host from this Mesa revision
and put them on PATH. Configure bindgen for the target Clang resource
directory and MinGW sysroot. Pass the versioned Windows SDK and WDK
Include directories for the KMT bridge.

```sh
python3 src/nouveau/vulkan/nvkmd/windows/build_icd.py \
  --out build/windows-nvk --cross-file "$WINDOWS_CROSS_FILE" \
  --cc "$ARM64_MINGW_CC" --clang-cl "$CLANG_CL" \
  --sdk-include "$SDK_INCLUDE" --wdk-include "$WDK_INCLUDE"
```

The SDK layout fixture runs at compile time. The build emits the ICD DLL,
a local ICD manifest, a controlled `test-kmt.exe` and a live adapter probe
`nvk-windows-check.exe`. Run the latter with the absolute ICD DLL path.
Use `--loader <absolute-vulkan-1.dll>` to exercise the public loader instead
of the ICD entry point. A registered manifest is required for elevated
processes, which ignore `VK_DRIVER_FILES`. On the .59 diagnostic baseline,
instance creation can succeed while loader device enumeration returns
`VK_ERROR_INITIALIZATION_FAILED` and the full identity check exits 10;
that is not a native-GPU pass.

The Windows manifest uses `.\\libvulkan_nouveau.dll` in JSON (one
backslash after JSON decoding). Keep it beside the ICD. A POSIX `./` path
is not resolved against the manifest by the deployed Windows loader and
can fail outside the ICD directory. For packaging checks, run the probe
from a separate executable directory and use System32 as its working
directory; placing the probe beside the ICD can hide the defect.
[Loader diagnosis and path control](../../../../../tegra-x1-wddm/docs/PORTING.md#windows-icd-manifest-path)

`test-kmt-shared.exe` checks shared storage, named objects, cached allocations
with their invalidation, and ownership with controlled SDK KMT substitutes. `nvk-windows-shared-check.exe` tests live KMT
storage. `nvk-windows-vulkan-shared-check.exe <absolute-vulkan-1.dll>` tests
native Vulkan buffer/image sharing, GPU writes and readback after releasing
the producer, and re-export. The latter requires a registered ICD and an
active native-submit KMD. These live probes are not default build tests.
[Win32 memory contract and physical evidence](../../../../../tegra-x1-wddm/docs/VULKAN_WIN32_MEMORY.md)

`test-kmt-displayable.exe` checks the submitting-device reference and
`WrittenPrimaries` transport for runtime-owned backing. A source kernel
resource is exported and opened on the submitting device; foreign allocation
handles are never substituted. The helper does not allocate replacement pixel
storage, and cleanup does not debit the original owner's memory counter.
Failed cleanup retains its handles for retry. Paging removal is not completion.
These helpers are not yet connected to UMD write tracking or ordinary NVK queue
submission. Modern tgd3d admission remains withheld until that integration is
complete. [Contract audit and CPU controls](../../../../../tegra-x1-wddm/docs/DISPLAYABLE_RESOURCE_CONTRACT_20261116.md)

Shared CPU-visible allocations use page-rounded byte counts and
`PAGE_READWRITE | SEC_COMMIT | SEC_WRITECOMBINE`, without large-page flags.
Failed `CreateFileMappingW` calls retain their Win32 error in the SDK's
`NTSTATUS_FROM_WIN32` encoding. The Vulkan boundary maps only memory or
pool/commit/quota errors to host OOM; unexpected access/privilege/parameter errors
return `VK_ERROR_UNKNOWN` with the original code. The controlled fixture
injects thirteen section errors, verifies budget rollback, checks the exact
512 MiB boundary and tests 4 KiB/64 KiB/2 MiB GPU-VA alignment without
committing a 512 MiB Windows allocation. Successful small section requests
still use the real Windows API and verify write-combined mapping.
[Allocation and budget audit](../../../../../tegra-x1-wddm/docs/PORTING.md#host-allocation-and-budget-audit)

`test-kmt-memory.exe` checks the per-group `D3DKMTQueryVideoMemoryInfo`
bridge, the heap-budget rules and the opening of a device with controlled
substitutes.
`nvk-windows-memory-check.exe <LUID> [MiB]` is a live probe: it prints both
VidMm segment groups unmerged and reports which one is charged for a resident
allocation. `NVK_WINDOWS_BUDGET_GROUP=local|non-local` selects that measured
group for `VK_EXT_memory_budget`; unset, the heap keeps its estimates.
[Budget mapping](../../../../../tegra-x1-wddm/docs/PORTING.md#radv-windows-reference)

`test-exec-transport.exe` checks the inline (`TG_GPU_SUBMIT_ABI = 1`) and
indirect (`TG_GPU_SUBMIT_ABI_INDIRECT = 2`) submission transport model used
for pre-Turing `DrawIndirect`, `DrawIndexedIndirect`, transform-feedback
`DrawAuto` / counter loads, and `DispatchIndirect`. `build_icd.py --arch
{arm64,arm64ec,x64,x86}` validates the Windows SDK KMT ABI and undecorated ICD
v7 exports across native ARM64, ARM64EC, x64, and 32-bit WOW64 x86 targets
(full `libvulkan_nouveau.dll` linking requires the matching Rust `rust-std`
target for NAK and LLVM-MinGW sysroot).
[DXVK game path and indirect transport](../../../../../tegra-x1-wddm/docs/DXVK_GAMES.md)

On runtime-owned tgd3d contexts, transport version 2 sends the same indirect
payload through `submit_payload`. tgd3d forwards those bytes unchanged as
`pPrivateDriverData`, with `CommandLength = command_bytes`. Version 1 rejected
these packets and removed the device. NVK and tgd3d must come from the same
build. The host chain test covers NVK, tgd3d and the KMD capture; the runtime
path is not yet tested on hardware.
[Runtime indirect submission](../../../../../tegra-x1-wddm/docs/RUNTIME_INDIRECT_SUBMIT_20261221.md)

Command buffers are recorded in ordinary memory (`NVK_HOST_PUSH`).
`D3DKMTSubmitCommand` hands the words over by value, and the KMD checks and
runs its own copy of them. The GPU never reads what NVK has recorded, so it
needs no GPU address, and nothing is read back from write-combined memory.

The KMD runs one submission after the other and retires each before the next
one starts. `win_ctx_exec()` therefore puts the pushes of all command buffers of
a queue submission together, as long as they fit into 64 KiB and write to no
more than 16 primaries. The arguments of an indirect call end a submission: the
KMD takes one range of them, and behind it only the continuation of an indirect
dispatch. Simultaneous-use command buffers use a separate copy per context
so concurrent submissions cannot write the same header. Other contiguous
words with `NVKMD_EXEC_HEADER_SIZE_B` bytes
in front, as at the start of a command buffer, get their header there.
The context gathers the remaining pushes in its own buffer.

`Commands` names the same 64 KiB of memory for all submissions of a device
(`command_window`). The KMD checks and records that address, but does not read
from it, so its diagnostic records show the same address for each submission.
`test-nvk-win32-sync.exe` covers how pushes are put together, which words arrive
and what happens on errors.

### Win32 presentation

`MESA_WSI_WIN32_D3D11=true` opts the Windows NVK ICD into a D3D11
presentation experiment for opaque, single-layer FIFO swapchains. The
embedded NVK instance inside tgd3d does not use this path. Both devices
must select the same adapter LUID. A shared texture for each Vulkan
image carries the full frame in the TGSR v1 linear layout. NVK copies
to it and signals an odd fence value. D3D11 waits, copies to back
buffer zero and signals the next even value before the next reuse.
DXGI presents with FLIP_SEQUENTIAL through DirectComposition. The CPU
does not read pixels. Each frame still requires two GPU copies.

If construction fails before presenting, WSI can recreate the swapchain
with the normal GDI backend. A failed submitted frame returns an error.
Recoverable presentation failures select GDI at the next swapchain
creation on the same surface. Device loss must be handled by the client.

Use `MESA_VK_WSI_DEBUG=win32` for per-process and per-chain counters.
Check increasing `dxgi` with zero `gdi`, the loaded ICD and tgd3d,
correct orientation and pixels, alt-tab and recreation on the device.
Compare the same native Vulkan and DXVK scenes with the option unset.
Turn diagnostics off for frame timing. These counters cannot establish
Independent Flip. Check its present mode in ETW separately.

The default Win32 swapchain copies each frame to a host-visible image and from there to
the window with GDI, and waits for the next composition
(`src/vulkan/wsi/wsi_common_win32.cpp`). As long as frames make it from one
present to the next in one display period, `vkQueuePresentKHR()` does all of
that and returns when the frame is on the screen. After a frame which was too
late, the next ones overlap: a thread of the swapchain does the same work in the
same order, and `vkQueuePresentKHR()` only waits for the frame before. So no
more than one frame is on its way when it returns, and the GPU and the
application do not stand still until a frame is shown. If something goes wrong
with such a frame, the next acquire or present returns the error.
`MESA_WSI_WIN32_PRESENT_OVERLAP=false` always waits.
`test-win32-present-overlap.exe` covers when frames overlap,
`nvk-present-check.exe` (`tests/host`) the whole way to a window, with a model of
the kernel. It has not been tested on hardware yet. `nvk-present-check.exe d3d11`
does the same with `MESA_WSI_WIN32_D3D11`: the adapter of the model has no D3D11
device, so each swapchain goes back to GDI, and a late frame of a replaced one
must not cover the next one's.

GDI reads every pixel on the CPU. NVK can request CPU-cached memory for
these private readback buffers with `TG_GPU_ALLOCATION_CPU_CACHED`. The
swapchain calls `D3DKMTInvalidateCache` after the GPU copy finishes and
before the first CPU read. The Vulkan memory types stay the same.

Before using the cache for a larger buffer, NVK fills it with GPU
patterns and checks the entire buffer before and after invalidation. In up
to eight rounds, at least two must show old data before invalidation and the
expected pattern afterwards. Any stale data after invalidation or insufficient
evidence disables cached allocations for the device. This includes mappings
which always appear coherent. A missing function or an unsupported KMD flag
also falls back to ordinary memory. Device removal propagates to the caller
without retrying. If a probe fails after submission, NVK waits for the
upload context's idle fence. If that also fails, it reports device loss and
retains the allocation until teardown can confirm completion. If invalidation
fails on a frame, the swapchain does not display it and subsequent swapchains
use ordinary memory.

`nvk-present-check.exe memory` models these cases. To compare CPU time on the
same device and KMD, run the same scene with the default settings and with
`MESA_WSI_WIN32_CACHED_READBACK=false`. Hardware performance is unmeasured.

Native offscreen Vulkan and D3D11 runtime rendering at feature level 10_0
have physical passes on Switch Lite. Win32 Vulkan presentation, D3D runtime
shared-resource integration and sustained DWM composition remain in
development. [Matching KMD and hardware status](../../../../../tegra-x1-wddm/)
