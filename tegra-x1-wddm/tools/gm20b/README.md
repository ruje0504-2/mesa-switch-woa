# UAM on GM20B through WDDM

This is a one-submission offscreen diagnostic. It does not install a
driver, create a window, change a display mode or call a graphics runtime.
The test uses the existing KMT helper, a native virtual context and the two
fixed graphics packets from the WDDM core. GDI32 provides the D3DKMT imports.
No GDI drawing or presentation is involved.

## Build

Use a host with Python 3, devkitPro UAM 1.1.0, clang-cl, LLVM-MinGW, and
the matching Windows SDK and WDK include trees. Example from this folder
with the two versioned include directories and toolchain bin directory
in environment variables:

```sh
python3 -B test_build.py
python3 build.py --sdk-include "$SDK_INCLUDE" --wdk-include "$WDK_INCLUDE" \
    --mingw-bin "$MINGW_BIN" --arch aarch64 --out "$BUILD_DIR/gm20b-uam.exe"
```

The build compiles only the adjacent vertex and fragment sources. It checks
the DKSH layout and expected shader interface before embedding the programs.
It uses no external shader files at run time. Keep generated files outside
the source tree. The build does not run the executable.

## Device test

Only run on an idle, recoverable Switch with a matching native-submit WDDM
driver. A GPU fault can hang the machine. The three-second completion wait
bounds the normal fence wait, not a stuck driver call. Stop at the first
failure. The test owns its device, context, monitored fence, program memory,
render target, report buffer and command buffer. The program reservation
covers 4 GiB of GPU virtual addresses for 32-bit program offsets, the same
range checked by the command validator. Only 8 KiB are backed by shader
storage. A smaller reservation could overlap the private KMD range.

One packet clears a 16 by 16 RGBA surface to blue. The next packet draws
a red vertex-ID triangle through an 8 by 8 scissor. The vertex shader
writes XYZW and the pixel shader writes one color. Both programs fit
the existing diagnostic's fixed register budget. The CPU initializes the
render target to a sentinel. A pass requires fence value 1, reports 1 and
2, 256 matching pixels and 768 untouched guard words.
The test rechecks the monitored value on wake and prints the wait count,
first value, and shader base for diagnosis. Failure output includes
the execution state query and page fault data when available. After a signal or
wait failure the process exits without explicitly freeing in-flight buffers.

Exit 77 indicates no compatible adapter. Exit 1 indicates a failure.
Exit 0 with a PASS line verifies that single draw and cleanup. It says
nothing about game performance, DDI shader selection, or scanout.
