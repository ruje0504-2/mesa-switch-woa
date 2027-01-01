# SPDX-License-Identifier: MIT
#
# Host checks for the production driver. They need no GPU: on Linux the driver
# runs on a DRM shim, for Windows on a model of the kernel bridge. See README.md
# for how to compare two trees.

prog_host_glslang = find_program('glslangValidator', required : not with_platform_windows)
nvk_kmd_dir = '../../../../../tegra-x1-wddm/core'
if with_platform_windows and (not prog_host_glslang.found() or not fs.is_dir(nvk_kmd_dir))
  subdir_done() # the driver itself needs neither of them
endif

if with_platform_windows
  # The driver as it ships, but for the object which talks to D3DKMT
  nvk_host_streams = shared_library(
    'vulkan_nouveau_model',
    'kmt_model.c',
    include_directories : [inc_include, inc_src, include_directories('../..')],
    dependencies : declare_dependency(dependencies : nvk_deps).partial_dependency(
      compile_args : true, includes : true),
    link_whole : [libnvk],
    link_args : ['-Wl,--wrap=tg_gpu_kmt_scan_system', ld_args_gc_sections],
    vs_module_defs : vulkan_api_def,
    gnu_symbol_visibility : 'hidden',
    build_by_default : false,
  )
else
  nvk_stream_shim = shared_library(
    'nvk_stream_shim',
    'stream_shim.c',
    include_directories : [inc_include, inc_src],
    c_args : cc.get_supported_arguments('-Wno-gnu-variable-sized-type-not-at-end'),
    dependencies : [dep_drm_shim, idep_nvidia_headers, idep_mesautil],
    gnu_symbol_visibility : 'hidden',
  )
  nvk_host_streams = nvk_stream_shim
endif

nvk_host_spirv = []
foreach s : [
  ['scene.vert', 'scene.vert', []],
  ['scene_pc.vert', 'scene.vert', ['-DPUSH_CONSTANTS']],
  ['scene_planes.vert', 'scene.vert', ['-DPLANES', '-DTABLE=1']],
  ['scene_layer.vert', 'scene.vert', ['-DLAYER']],
  ['scene_stream.vert', 'scene.vert', ['-DSTREAM_OUT', '-DTABLE=2']],
  ['scene_material.vert', 'scene.vert', ['-DMATERIAL']],
  ['scene_image.vert', 'scene.vert', ['-DIMAGE', '-DDRAW_PARAMETERS']],
  ['scene.tesc', 'scene.tesc', []],
  ['scene.tese', 'scene.tese', []],
  ['scene_odd.tese', 'scene.tese', ['-DODD']],
  ['scene.geom', 'scene.geom', []],
  ['scene_layer.geom', 'scene.geom', ['-DLAYER']],
  ['scene.frag', 'scene.frag', []],
  ['scene_early.frag', 'scene.frag', ['-DEARLY', '-DCOVERAGE', '-DTABLE=3']],
  ['scene_samples.frag', 'scene.frag', ['-DSAMPLES', '-DTABLE=4']],
  ['scene_depth.frag', 'scene.frag', ['-DDEPTH']],
  ['scene_frame.frag', 'scene.frag', ['-DFRAME']],
  ['scene_separate.frag', 'scene.frag', ['-DSEPARATE']],
  ['scene_early_separate.frag', 'scene.frag', ['-DSEPARATE', '-DEARLY', '-DCOVERAGE', '-DTABLE=3']],
  ['scene_samples_separate.frag', 'scene.frag', ['-DSEPARATE', '-DSAMPLES', '-DTABLE=4']],
  ['scene_depth_separate.frag', 'scene.frag', ['-DSEPARATE', '-DDEPTH']],
  ['scene_frame_separate.frag', 'scene.frag', ['-DSEPARATE', '-DFRAME']],
  ['flat.frag', 'extra.frag', []],
  ['array.frag', 'extra.frag', ['-DARRAY']],
  ['image.frag', 'extra.frag', ['-DIMAGE']],
  ['many.frag', 'many.frag', []],
  ['work.comp', 'work.comp', []],
  ['work_push.comp', 'work.comp', ['-DPUSH_CONSTANTS']],
  ['dispatch_count.comp', 'dispatch.comp',
   ['-DLOCAL_X=8', '-DLOCAL_Y=1', '-DLOCAL_Z=1', '-DPUSH_FIRST', '-DCOUNT', '-DDATA']],
  ['dispatch_group.comp', 'dispatch.comp',
   ['-DLOCAL_X=4', '-DLOCAL_Y=4', '-DLOCAL_Z=2', '-DPUSH_LAST', '-DGROUP', '-DMOVING', '-DSHARED=256',
    '-DTABLE=90001']],
  ['dispatch_index.comp', 'dispatch.comp',
   ['-DLOCAL_X=16', '-DLOCAL_Y=1', '-DLOCAL_Z=1', '-DPUSH_ANY', '-DPARAMS', '-DDATA', '-DSCRATCH=64']],
  ['dispatch_pushed.comp', 'dispatch.comp', ['-DLOCAL_X=8', '-DLOCAL_Y=8', '-DLOCAL_Z=1', '-DPUSHED']],
  ['dispatch_first.comp', 'dispatch.comp',
   ['-DLOCAL_X=2', '-DLOCAL_Y=2', '-DLOCAL_Z=1', '-DPUSHED', '-DPUSHED_SET=0', '-DPUSH_LAST', '-DCOUNT']],
  ['dispatch_several.comp', 'dispatch.comp',
   ['-DLOCAL_X=1', '-DLOCAL_Y=1', '-DLOCAL_Z=1', '-DSEVERAL', '-DPARAMS', '-DPUSH_FIRST', '-DPUSH_LAST', '-DDATA']],
  ['dispatch_plain.comp', 'dispatch.comp',
   ['-DLOCAL_X=32', '-DLOCAL_Y=2', '-DLOCAL_Z=1', '-DPARAMS', '-DDATA', '-DTABLE=70001']],
  ['dispatch_crowd.comp', 'dispatch.comp',
   ['-DLOCAL_X=4', '-DLOCAL_Y=3', '-DLOCAL_Z=1', '-DCROWD', '-DPUSHED', '-DDATA']],
]
  nvk_host_spirv += custom_target(
    s[0] + '.spv',
    input : 'shaders/' + s[1],
    output : s[0] + '.spv',
    command : [prog_host_glslang, '-V', '--quiet', '--target-env', 'vulkan1.3',
               s[2], '-o', '@OUTPUT@', '@INPUT@'],
  )
endforeach

if not with_platform_windows
  nvk_record_bench = executable(
    'nvk-record-bench',
    ['nvk_record_bench.c', 'nvk_scene.c', 'nvk_host.c', nvk_host_spirv],
    include_directories : [inc_include, inc_src],
    dependencies : [dep_dl],
  )
endif

nvk_kmd_core = files(
  nvk_kmd_dir / 'command_stream.c',
  nvk_kmd_dir / 'copy_stream.c',
  nvk_kmd_dir / 'present_halfturn.c',
)
nvk_stream_model = static_library(
  'nvk_stream_model',
  ['stream_model.cpp', 'stream_bindings.cpp', 'nvk_probe.c', nvk_kmd_core],
  # An include path at the project root can shadow C++ <version> with
  # Mesa's VERSION file on case-insensitive filesystems.
  include_directories : [inc_include, inc_src, include_directories('../..', nvk_kmd_dir)],
  c_args : ['-Wno-pointer-arith'], # the KMD sources build without this warning
  dependencies : [
    declare_dependency(dependencies : nvk_deps).partial_dependency(compile_args : true, includes : true),
    idep_nvidia_headers, idep_nouveau_mme, idep_mesautil,
  ],
)
nvk_watch = static_library(
  'nvk_watch',
  'nvk_watch.c',
  include_directories : [inc_include, inc_src],
  dependencies : [idep_nir, idep_vulkan_runtime_headers, idep_vulkan_util_headers],
)
nvk_stream_check = executable(
  'nvk-stream-check',
  ['nvk_stream_check.cpp', 'nvk_dispatches.cpp', 'nvk_internal.cpp', 'nvk_passes.cpp', 'nvk_programs.cpp',
   'nvk_transfers.cpp', 'nvk_scene.c', 'nvk_host.c', nvk_host_spirv],
  include_directories : [inc_include, inc_src],
  link_with : [nvk_watch, nvk_stream_model, nvk_host_streams],
  dependencies : [dep_dl, idep_nir, idep_nvidia_headers, idep_nouveau_mme, idep_mesautil],
  link_args : ld_args_gc_sections,
  build_by_default : not with_platform_windows,
)

if with_platform_windows
  nvk_submit_check = executable(
    'nvk-submit-check',
    ['nvk_submit_check.cpp', 'nvk_scene.c', 'nvk_host.c', nvk_host_spirv],
    include_directories : [inc_include, inc_src, include_directories(nvk_kmd_dir)],
    link_with : [nvk_stream_model, nvk_host_streams],
    dependencies : [idep_nvidia_headers, idep_mesautil],
    build_by_default : false,
  )
endif

nvk_static_state_check = executable(
  'nvk-static-state-check',
  'static_state_check.c',
  include_directories : [inc_include, inc_src, include_directories('../..')],
  dependencies : nvk_deps,
  link_with : libnvk,
  link_args : ld_args_gc_sections,
  build_by_default : not with_platform_windows,
)

nvk_qmd_check = executable(
  'nvk-qmd-check',
  'qmd_check.c',
  include_directories : [inc_include, inc_src, include_directories('../..')],
  dependencies : [nvk_deps, with_platform_windows ? cc.find_library('gdi32') : []],
  link_with : libnvk,
  objects : with_platform_windows ? files(nvk_kmt_object) : [],
  link_args : ld_args_gc_sections,
  build_by_default : not with_platform_windows,
)

# Vulkan entrypoints are weak, so this takes all of the driver.
nvk_descriptor_check = executable(
  'nvk-descriptor-check',
  ['descriptor_check.c', 'nvk_host.c', with_platform_windows ? files('kmt_model.c') : []],
  include_directories : [inc_include, inc_src, include_directories('../..')],
  dependencies : [
    declare_dependency(dependencies : nvk_deps).partial_dependency(compile_args : true, includes : true),
    dep_dl,
  ],
  link_whole : libnvk,
  link_args : [
    '-Wl,--wrap=nvkmd_mem_sync_to_gpu',
    with_platform_windows ? '-Wl,--wrap=tg_gpu_kmt_scan_system' : [],
    ld_args_gc_sections,
  ],
  build_by_default : not with_platform_windows,
)

nvk_native_check = executable(
  'nvk-native-check',
  ['native_check.c', 'native_copies.c', 'tgd3d_copies.cpp', 'nvk_host.c', nvk_kmd_core,
   with_platform_windows ? files('kmt_model.c') : []],
  include_directories : [inc_include, inc_src, include_directories('../..', nvk_kmd_dir)],
  c_args : ['-Wno-pointer-arith'], # the KMD sources build without this warning
  dependencies : [
    declare_dependency(dependencies : nvk_deps).partial_dependency(compile_args : true, includes : true),
    dep_dl,
  ],
  link_whole : libnvk,
  link_args : [with_platform_windows ? '-Wl,--wrap=tg_gpu_kmt_scan_system' : [], ld_args_gc_sections],
  build_by_default : not with_platform_windows,
)

# From vkQueuePresentKHR() to a window, with the functions of the system which
# it replaces defined in the program (32-bit ones have decorated names)
if with_platform_windows and host_machine.cpu_family() != 'x86'
  nvk_present_check = executable(
    'nvk-present-check',
    ['present_check.c', 'nvk_host.c', 'kmt_model.c', nvk_kmd_core],
    include_directories : [inc_include, inc_src, include_directories('../..', nvk_kmd_dir)],
    c_args : ['-Wno-pointer-arith'], # the KMD sources build without this warning
    dependencies : [
      declare_dependency(dependencies : nvk_deps).partial_dependency(compile_args : true, includes : true),
      cc.find_library('gdi32'), cc.find_library('user32'), cc.find_library('winmm'),
    ],
    link_whole : libnvk,
    link_args : ['-Wl,--wrap=tg_gpu_kmt_scan_system', ld_args_gc_sections],
    build_by_default : false,
  )
endif
