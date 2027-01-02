# Experimental ARM64 compiler for GM20B

The tgd3d device may use a separate ARM64 compiler on Windows on Arm.
Every process requests this when tgd3d and NVK match, whatever its name.
The ordinary translation path remains for everything the helper does not
do. The default build does not install the compiler helper.

The shader input is the DDI token stream for a small subset of SM 4.0,
4.1 and 5.0 vertex and pixel shaders. The frontend lowers directly to
TGSI and invokes the GM107 code generator in the pinned devkitPro UAM
source distribution. Accepted programs skip container reconstruction,
SPIR-V generation and NAK compilation. They still use NVK for the shader
heap, submission and destruction. This is not a replacement for the entire
Vulkan backend. The render passes which tgd3d records itself are another
part, see the end of this file. Each works without the other one.

## Build and run

Use the [UAM source archive](https://codeload.github.com/devkitPro/uam/tar.gz/5a5afc2bae8b55409ab36ba45be63fcb73f68993).
The build verifies its digest, extracts into a temporary directory and
uses its private headers only in the standalone compiler. The extracted
copy uses unsigned arithmetic for the three BitSet tail masks to avoid
signed overflow with 31 bits. The same extraction step restricts comparison
folding over masks, preserves absolute values and saturation, and keeps the
floating point operations needed for strict zero, NaN and denormal behavior.
It also propagates the precise flag to the dot product expansion and to the
reciprocal of a division, merges a saturating MOV only into instructions
that can saturate a float, and corrects the merging of scale factors and
shifts. These edits require the pinned source and leave the input archive
unchanged.
Retain the upstream licenses when redistributing compiled code. No SDK or
compiler binary belongs in this repository.

The five synthetic SM4 programs in `test_folding.h` can also run through the
pixel shader DDI. For readback use a 32 by 32 BGRA8 target with blending
disabled or an additive draw over transparent black. Supply the normalized
pixel centers in `v1.xy` and compare all four channels to the component
formulas in that header. Use the same checks with UAM off and on. On the
host, `test_compiler` only checks compilation and the stage interface.

From this directory, with LLVM-MinGW on the build machine, run

```sh
python3 build.py --archive "$UAM_ARCHIVE" --bin "$LLVM_MINGW_BIN" \
    --out "$OUT" --client i686
```

The helper is always ARM64. Each optional `--client` just adds a CPU test
program. Supported clients are `i686`, `x86_64`, `arm64ec` and `aarch64`.
Run `test-gm20b-i686.exe` next to `tg-compiler-arm64.exe` on Windows on Arm.
This checks IPC, the unsupported-shader case, repeated hits and shutdown
without a graphics device or a service. `test-gm20b-late-i686.exe` stands
in for the helper itself and runs on any Windows. It works with copies of
itself in a new directory for temporary files, which it removes, and leaves
a helper beside it alone. It checks slow, missing, hanging and terminated
helpers, answers to another question or of another version, and that no
helper outlives its client.

For driver tests use the built helper beside the matched UMD, in a
trusted driver directory. Set `TGD3D_GM20B_UAM=0` in the environment of a
test process before device creation for a baseline. The compiler is used if
the variable does not exist, is empty or is 1. Any other value turns it off.
The working directory and executable search path do not select the helper.
If the device cannot negotiate direct constant-buffer bindings, or if
spawning the helper is unavailable, use the normal path.

## Boundaries

* The shared program cache covers concurrent devices of a single UMD
  instance. It uses the complete shader input as its key and holds at
  most 128 positive or negative entries. Each import makes a fresh
  device-owned shader. There is no disk cache for native machine code.
* A single worker serializes compilation requests. Anonymous events and
  a bounded mapping carry fixed-width data. A transport failure, or an
  answer with another sequence number or version, disables further requests
  for this lifetime. The client waits up to 400 ms for the worker handshake
  and 80 ms for a compilation reply. If that is not enough the regular path
  compiles this shader, and also the ones after it, without another wait,
  until the worker has caught up. If ten seconds go by without a handshake
  or a reply, the next request ends the worker and disables further ones.
* The worker is created in a job of its own, which ends it as soon as the
  last device is destroyed or the client process is gone, even in the middle
  of a compilation. Teardown does not wait for that. A compilation which
  takes more than ten seconds ends the worker from inside, whether or not
  there is another request, and the next request finds that out. A worker
  which hangs earlier, while the system starts it, remains until the next
  request or the end of the last device. Without a job there is no worker,
  and the regular path compiles all shaders.
* Up to 256 tokens, 16 registers per side, 16 temporaries, 48 instructions
  before lowering, 32 immediate vectors including generated bounds.
  D3D b0 through b13 map to Maxwell c2 through c15. VS declarations
  with dynamic indexing support a single address lane from an input,
  vertex ID or temporary, plus an optional immediate vector offset.
  A direct command buffer tracks the actual VS vector counts in words
  240 through 253 after the graphics texture handles. Check both the
  declaration and bound size before scaling the index. Out-of-range
  indirect loads select element zero then mask all components to zero.
  Helper protocol 0x55020005 requires the matching length table.
  The PS continues to require static indices.
  The supported operations include MOV, ADD, IADD, ITOF, MUL, MAD, DIV, GE, NE, DP2
  through DP4, MIN, MAX, SQRT and a limited set of bit operations and
  conversions.
  GE and NE return full bitmasks. With minimum precision enabled, ordinary
  register operands with min16float or min10float annotations are evaluated
  at full precision. Source negation and absolute value are preserved.
  Integer precision extensions, system-value declaration extensions and
  forced early depth testing still use the regular path.
* The frontend subtracts the per-draw first or base vertex from the
  hardware vertex ID. The NVK root-table offset for that field is checked
  at build time. A non-indexed draw starts at ID zero and an indexed
  draw sees the unadjusted indices.
* The declarations and DDI signatures must agree. Raw vertex loads
  accept integer fetch when the numeric class matches, or when the DDI
  does not specify a component type. Variants with stream output,
  numeric mismatches or unsupported resources take the normal
  path. D3D9, compute, tessellation and branch-heavy shaders are outside
  this subset.
* Pixel shaders may also use ordinary float Texture2D samples at static
  slots t0..t15 and s0..s15 with implicit derivatives, unmodified RGBA
  results and a complete four-channel destination. Coordinates can come
  from perspective-correct or noperspective inputs at pixel center,
  flat inputs from the leading vertex, or SV_Position. Centroid and
  sample interpolation use the regular path. For position w the
  frontend takes the reciprocal of the interpolated 1/w. Comparison
  samplers, arrays, sample offsets, dynamic indexing, conversions of
  return type and unsupported swizzles still use normal translation.
* The GM20B root table carries separate image and sampler handles.
  The compiler combines them through the existing UAM lowering. NVK
  checks the root offset and tgd3d checks the slot layout before import.
  Rebuild the helper, UMD and NVK together when changing these bindings.
  No texture data passes through the helper.
* With submission timing enabled, event 59 reports the submit sequence
  and the number of draws using an imported vertex or pixel program in
  the high or low 32 bits. These counts may overlap.
* Trace event 58 reports native imports. The low word of arg0 is the
  stage. For S_OK, bit 32 of arg1 indicates a cache hit and its low word
  is the code size. S_FALSE means fallback. Count successful imports
  separately from draw calls, displayed frames and time spent compiling.

## Host tests

```sh
python3 build.py --archive "$UAM_ARCHIVE" --host-tests --sanitize
python3 build.py --archive "$UAM_ARCHIVE" --host-tests --out "$OUT"
```

Both also run `test_semantics`. Ten cases with known outputs cover strict
division, shifts, saturation after integer operations and multiplication
with scaled or modified operands. The test also compiles programs of the accepted
subset without texture samples, evaluates the resulting Maxwell instructions
and the tokens for the same inputs, and compares the outputs. A failing
program is reduced and shown with its seed. `test_semantics <programs>
<seed>` runs other random programs. The summary reports the number within
the compiler limits. The comparison allows rounding uncertainty, either
zero sign and different NaN payloads. It skips special or extreme results
when the shader permits refactoring. Hardware still needs a separate test.

The latter also writes `libgm20b_test.a`. Add
`--gm20b-test-lib "$OUT/libgm20b_test.a"` to the usual host benchmark
build in `../tests/host`. With a matched model ICD and GM20B configuration,
run the benchmark with `TGD3D_GM20B_UAM=1 TGD3D_TEST_GM20B=1`.
The host-only backend links the compiler for this exercise. It tests
the DDI, actual NVK import, alternating native and fallback draws,
resource retirement and cache ownership. It does not measure Windows
IPC, the physical GPU, display timing or game performance.

## Render passes

`tgd3d_native.cpp` records render passes for all versions of Direct3D as
Maxwell methods, whoever has compiled the shaders. `native_state.h` holds
what the hardware has, `packets.h` how values are encoded, and `native.h`
what `tgd3d_draw.cpp` calls. NVK offers the interface in
`vk_internal_exts.h` only for this chip and a matching binding interface.
Set `TGD3D_GM20B_STATE=0`, or `TGD3D_GM20B_DRAW=0`, before device creation
to have all passes from NVK. `TGD3D_GM20B_BATCH=0` only has each draw call
the macro, `TGD3D_GM20B_COMMANDS=0` has all words go into NVK's command
buffer at once, `TGD3D_GM20B_COPIES=0` leaves copies to NVK,
`TGD3D_GM20B_MEMORY=0` has NVK allocate the memory of images and buffers,
`TGD3D_GM20B_SUBMIT=0` has `vkQueueSubmit2` submit everything,
`TGD3D_GM20B_CONTEXT=0` gives its queue a context of its own,
`TGD3D_GM20B_PAGING=0` has the CPU wait for the paging queue, and
`TGD3D_GM20B_BLITS=0` has blits and clears of parts drawn by NVK.

* The 3D engine belongs to whoever used it last. `take` tells tgd3d whether
  NVK has recorded graphics since. NVK in turn forgets its own copy of the
  state before the first pass or internal draw behind one from here. Compute
  shaders, the copy engine, barriers and queries leave this state alone.
* Slot n of Direct3D's constant buffers is hardware buffer n + 2 in every
  shader, whether from NAK or UAM. A buffer which is bound once stays there
  when shaders change.
* The words go to memory of tgd3d's own, see `commands.h`: pieces of 64 KiB,
  as long as the commands of a submission may be, with room for its header in
  front. No GPU reads them there, the kernel takes a copy. Without the first
  piece everything is written into NVK's command buffer as before.
* At most 512 words are written at a time. A function asks for all it may
  need when nothing is known about the hardware. The tests are built with
  `TGD3D_NATIVE_CHECKS` and stop when one writes more than that.
* Before NVK records anything, also statistics in an open pass, its command
  buffer takes over what is there so far: `cmd_nvk()` calls `append`, which
  on Windows only notes where the words are. A recording for which that never
  happens has nothing from NVK in it, and begins and ends with the words in
  `packets.h` which drop caches and wait. Barriers between passes are such
  words as well. Behind commands of NVK's they are its own, since the engine
  which had the last ones matters. The first barrier of a depth buffer always
  is, because only NVK knows about the memory for depth tiles.
* Such a recording also goes to the queue without NVK, see `submit_words()` in
  `../tgd3d_cmd.cpp`: one submission for each piece, on the context which tgd3d
  has created for NVK's queue. There they run in the order in which both of
  them submit, so nobody waits for anything but the runtime's own commands in
  front. NVK only joins if its counter (`get_queue`) has moved, and then
  `prepare` does what `vkQueueSubmit2` begins with: larger tables of
  descriptors, more memory for local variables, and waiting for uploads. The
  fence is the runtime's, and it is read and waited for without NVK. This takes
  the runtime's contexts and fences. A queue of NVK's own has none of them.
* That context is also the one with which the runtime presents, and with which
  it signals and waits for applications. Then the GPU does all of it in the
  order in which it was asked for. No submission has to wait for the runtime's
  context to get there, and that one has nothing to wait for before Present.
  `create_context()` in `../tgd3d_runtime_queue.cpp` hands it over to the
  queue, which destroys it in the end.
* With memory of its own tgd3d also counts samples and asks for the time.
  The GPU writes a `NativeReport` for each into a buffer of tgd3d's, which
  the CPU reads behind the fence of the submission. Its time is never zero
  then. These words may come at any place in a pass. One of NVK's takes them
  over at once. Statistics stay with NVK, since it counts what compute
  shaders do.
* Copies and fills go to the copy engine, see `copies.h` and
  `../tgd3d_copy.cpp`. NVK tells where a level is and how large its blocks
  are, and the rest is arithmetic. The engine moves whole elements, so what
  takes depth or stencil out of one, or has different sizes on both sides,
  stays with NVK. One launch does a slice of an image or up to 16 GiB of
  memory. They run beside each other unless one depends on another: that one
  is launched in order, and needs no barrier. `native_finish_copies()` waits
  for all of them before a barrier, before NVK gets its turn, and at the end of
  each piece of commands, since that can be a submission of its own.
* Images and buffers get memory from the runtime, see `runtime_memory_create()`
  in `../tgd3d_runtime.cpp`: an allocation, its residency and its address. The
  paging queue has to do both of these before anybody gets there. The CPU only
  waits for that if it is the one, or if nobody has used the memory when it is
  given back. NVK computes the layout of an image, says what that needs
  (`get_memory`) and is told where it is (`place_image`). It gets a name for a
  buffer only once one of its commands has to have it (`place_buffer`). An
  alignment of more than 4 KiB takes a reserved range of addresses. This needs
  contexts of the runtime's device, for it is this device which has the memory
  resident. What others see is imported by NVK as before, and it allocates
  D32_SFLOAT_S8_UINT, of which it keeps a second copy of the stencil values.
* The GPU waits for the paging queue by itself: `gate_paging()` puts that into
  the context of the runtime in front of the next submission or Present, once
  for everything which is new since the last one. All work comes behind it,
  whoever submits that, because it is in the same context or waits for this
  one. What has been evicted comes back in the same way.
* Blits which scale, turn or convert are draws, and so are the levels which
  GenerateMips makes, see `native_blit()` in `../tgd3d_blit.cpp`. The pass has
  a target without a view: NVK says what its words are for a level and the
  layers from one on (`get_image_target`). The source has one view for all of
  its levels and layers. Which of them a draw reads comes with its first vertex
  and first instance, so only a part of an image takes a constant buffer. All
  layers are instances of one draw. The state of the application stays in the
  hardware as far as it does not matter here, and what its next draw needs is
  compared with what there is. Several samples, integers, depth, volumes and
  targets without such words (those which are linear, for example) stay with
  NVK. So does everything if a shader, a sampler or memory is missing. Nothing
  has been recorded then.
* A clear of a part of a target is done in the open pass if that has the
  target, and is not smaller than the part. Otherwise it gets a pass from here.
  Rectangles which cover everything wait for the next pass, like any other clear.
  No pass of a smaller area begins with one of a larger image: that takes a
  pass of its own first.
* `nvk-native-check` in NVK's host tests compares the launches with those of
  NVK's own copy engine functions, register by register, and the words of a
  target with those of a view. The stream checks run copies and blits on a
  model which knows what is still being copied, and compare the results.
* If anybody writes behind the end, moves NVK's cursor while a pass uses it,
  or there is no memory for another piece, the device is lost, and the
  commands are not submitted.
* The KMD only accepts packets in certain forms. Keep the comments about these
  in mind when changing the order of methods.
* Unordered access, captured vertices, textures in slots without a handle,
  indirect draws, several samples, forced sample counts and linear targets
  stay with NVK. They begin a pass of their own, even if the targets are the
  same.
* A draw is one word if its start has at most 16 bits and its count at most
  12: `DRAW_VERTEX_ARRAY_BEGIN_END_INSTANCE_FIRST` and its relatives for
  indices, which contain begin, topology and end. As long as nothing else is
  recorded, further draws only add a word to the packet, up to 1024. A
  larger draw has begin, start, count and end of its own.
* These draws see the base vertex and first instance in
  `SET_GLOBAL_BASE_VERTEX_INDEX` and `SET_GLOBAL_BASE_INSTANCE_INDEX`, which
  are written when they change. Only NVK's macro also writes the root table,
  from which a vertex shader takes what it has to subtract from the
  hardware's vertex and instance ID. `draw_parameters` says which shaders
  do that. Their draws call the macro whenever one of these values is not
  the one of the last call. Several instances also take the macro, which is
  one call for any number of them, and so does the first draw behind NVK,
  since none of the registers is known then.
* With submission timing enabled, event 61 reports the submit sequence with
  the draws and the passes recorded here in the high and low 32 bits. Event
  30 has the number of all draws and passes. Event 62 has the draws of one
  word and the packets they are in. Event 63 has the words in memory of
  tgd3d's own and how often NVK has joined before the end. It has recorded
  nothing if that is 0. Event 64 has the copies and fills of the copy engine
  and those of NVK, event 65 the memory from here and what NVK has allocated
  or made a buffer of. Event 66 has the pieces which were submitted from here,
  and whether NVK has submitted everything (1) or had to prepare something (2).
  Event 67 has the blits and levels drawn from here and by NVK.

`../tests/native_contracts.cpp` checks this part alone. `stream_check` and
`stream_check9` in `../tests/host` run random calls with the real NVK, decode
the methods and compare the state at every draw with that of NVK's own passes
(`TGD3D_GM20B_STATE=0`). The KMD's checks see all commands. No shader runs
there. Nothing of this has been on the device yet. For the draws of one word
in particular there only is the class header and what emulators do with it.
