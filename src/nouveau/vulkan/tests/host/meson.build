# SPDX-License-Identifier: MIT
#
# Host checks for the production driver. They need no GPU: the driver runs on
# a DRM shim. See README.md for how to compare two trees.

nvk_stream_shim = shared_library(
  'nvk_stream_shim',
  'stream_shim.c',
  include_directories : [inc_include, inc_src],
  c_args : cc.get_supported_arguments('-Wno-gnu-variable-sized-type-not-at-end'),
  dependencies : [dep_drm_shim, idep_nvidia_headers, idep_mesautil],
  gnu_symbol_visibility : 'hidden',
)

nvk_host_spirv = []
foreach s : [
  ['scene.vert', 'scene.vert', []],
  ['scene_pc.vert', 'scene.vert', ['-DPUSH_CONSTANTS']],
  ['scene_planes.vert', 'scene.vert', ['-DPLANES', '-DTABLE=1']],
  ['scene_layer.vert', 'scene.vert', ['-DLAYER']],
  ['scene_stream.vert', 'scene.vert', ['-DSTREAM_OUT', '-DTABLE=2']],
  ['scene_material.vert', 'scene.vert', ['-DMATERIAL']],
  ['scene_image.vert', 'scene.vert', ['-DIMAGE']],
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
]
  nvk_host_spirv += custom_target(
    s[0] + '.spv',
    input : 'shaders/' + s[1],
    output : s[0] + '.spv',
    command : [find_program('glslangValidator'), '-V', '--quiet', '--target-env', 'vulkan1.3',
               s[2], '-o', '@OUTPUT@', '@INPUT@'],
  )
endforeach

nvk_record_bench = executable(
  'nvk-record-bench',
  ['nvk_record_bench.c', 'nvk_scene.c', 'nvk_host.c', nvk_host_spirv],
  include_directories : [inc_include, inc_src],
  dependencies : [dep_dl],
)

nvk_kmd_core = files(
  '../../../../../tegra-x1-wddm/core/command_stream.c',
  '../../../../../tegra-x1-wddm/core/copy_stream.c',
  '../../../../../tegra-x1-wddm/core/present_halfturn.c',
)
nvk_stream_model = static_library(
  'nvk_stream_model',
  ['stream_model.cpp', 'stream_bindings.cpp', 'nvk_probe.c', nvk_kmd_core],
  include_directories : [inc_include, inc_src, include_directories('../..', '../../../../..')],
  c_args : ['-Wno-pointer-arith'], # the KMD sources build without this warning
  dependencies : [
    declare_dependency(dependencies : nvk_deps).partial_dependency(compile_args : true, includes : true),
    idep_nvidia_headers, idep_nouveau_mme, idep_mesautil,
  ],
)
nvk_stream_check = executable(
  'nvk-stream-check',
  ['nvk_stream_check.cpp', 'nvk_passes.cpp', 'nvk_programs.cpp', 'nvk_scene.c', 'nvk_host.c', nvk_host_spirv],
  include_directories : [inc_include, inc_src],
  link_with : [nvk_stream_model, nvk_stream_shim],
  dependencies : [dep_dl, idep_nvidia_headers, idep_nouveau_mme, idep_mesautil],
)

nvk_static_state_check = executable(
  'nvk-static-state-check',
  'static_state_check.c',
  include_directories : [inc_include, inc_src, include_directories('../..')],
  dependencies : nvk_deps,
  link_with : libnvk,
  link_args : ld_args_gc_sections,
)
