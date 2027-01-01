#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Builds the tgd3d host programs from one source tree.

The tgd3d sources are the shipped ones; only the Windows headers and the files
listed in STUBBED are replaced. See README.md for how two trees are compared.
"""
import argparse
import concurrent.futures
import os
import pathlib
import shlex
import subprocess
import sys

CORE = """blit clear cmd compute copy ddi11 device draw entry format legacy9 legacy9_device
legacy9_draw legacy9_shader legacy9_shader_ddi legacy9_texture native offer query
resource shader shader_cache state trace upload vk""".split()
# Not built: video. host_absent.cpp answers for it.

# What stands around the driver. The benchmark and the stream check load the
# NVK of the same tree and keep the kernel's side in host_runtime.cpp. The
# contract tests bring their own substitutes for both and take the driver's
# whole runtime half as shipped.
AROUND = 'windows absent vulkan runtime'.split()
EXTRA = {'bench': ['d3d'], 'bench9': ['d3d9'], 'stream_check': ['d3d', 'stream'], 'stream_check9': ['d3d9', 'stream']}
# The benchmarks are linked once more with host_memory.cpp, as <name>-counts.
COUNTED = ['bench', 'bench9']
CONTRACTS = {
    'host': ['windows', 'absent'],
    'driver': 'runtime runtime_queue dxgi'.split(),
    'tests': """runtime_contracts runtime_queue_contracts resource_contracts program_contracts shader_cache_contracts
call_queue_contracts ddi11_contracts native_contracts overlap_contracts offer_contracts device_contracts legacy9_shader_contracts
legacy9_shader_ddi_contracts legacy9_blend_ddi_contracts""".split(),
}

DXBC = """sm3/sm3_{types,parser,disasm,converter,io_map,registers,resources}
dxbc/dxbc_{api,container,converter,disasm,interface,io_map,parser,registers,resources,signature,types}
spirv/spirv_{builder,mapping} ir/ir ir/ir_{builder,disasm,divergence,dominance,legalize,serialize,utils}
util/util_{float16,log,md5,swizzle}""".split()


def expand(pattern):
    if '{' not in pattern:
        return [pattern]
    head, rest = pattern.split('{')
    names, tail = rest.split('}')
    return [head + n + tail for n in names.split(',')]


def main():
    here = pathlib.Path(__file__).resolve().parent
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--source', type=pathlib.Path, default=here.parents[4],
                   help='tree whose tgd3d sources are built (default: this one)')
    p.add_argument('--nvk-build', type=pathlib.Path, required=True,
                   help='meson build directory of the same tree (generated headers, libmesa_util.a)')
    p.add_argument('--dxbc-spirv', type=pathlib.Path, required=True, help='patched dxbc-spirv source directory')
    p.add_argument('--out', type=pathlib.Path, required=True)
    p.add_argument('--gm20b-test-lib', type=pathlib.Path, help='optional native shader model library')
    p.add_argument('--dxbc-lib', type=pathlib.Path, help='reuse this static library instead of building it')
    p.add_argument('--cxx', default=os.environ.get('CXX', 'c++'))
    p.add_argument('--cflags', default='-O3 -DNDEBUG', help='default matches the release build')
    p.add_argument('--jobs', type=int, default=os.cpu_count())
    p.add_argument('programs', nargs='*', default=['bench'])
    args = p.parse_args()

    source = args.source.resolve()
    tgd3d = source / 'src/nouveau/tgd3d'
    objects = args.out / 'obj'
    objects.mkdir(parents=True, exist_ok=True)
    flags = ['-std=c++17', '-g1', '-fPIC', *shlex.split(args.cflags)]
    dxbc_defs = ['-DDXBC_SPV_ENABLE_SM3', '-DDXBC_SPV_ENABLE_SM5', '-DDXBC_SPV_ENABLE_SPIRV']
    dxbc_src = args.dxbc_spirv.resolve()
    includes = [f'-I{d}' for d in (
        here / 'sdk', here, tgd3d, source / 'include', source / 'src', args.nvk_build / 'src', dxbc_src,
        source / 'src/nouveau/headers', source / 'src/nouveau/headers/nvidia/classes')]
    defines = [*dxbc_defs, '-DNOMINMAX', '-DNVK_WDDM_STREAM=1', '-DENABLE_SHADER_CACHE', '-DHAVE_STRUCT_TIMESPEC', '-DHAVE_PTHREAD']
    # A tree to compare with may be older than the tracking of absent
    # allocations; its driver looks through all resources itself.
    if 'struct ResidencyRestore' not in (tgd3d / 'tgd3d.h').read_text():
        defines.append('-DHOST_DRIVER_SCANS_RESIDENCY')

    if args.gm20b_test_lib:
        defines.append('-DTGD3D_GM20B_TEST_BACKEND')
    jobs = []
    compiled = {}

    # What the driver can check about itself is in the checks. The benchmarks
    # have the driver as it ships.
    def compile_one(src, checks):
        if (src, checks) not in compiled:
            obj = objects / (('checks_' if checks else '') +
                             str(src.relative_to(source) if src.is_relative_to(source) else
                                 src.relative_to(here.parents[4]) if src.is_relative_to(here.parents[4]) else
                                 src.name).replace('/', '_') + '.o')
            extra = ['-DTGD3D_NATIVE_CHECKS'] if checks else []
            jobs.append([args.cxx, *flags, *defines, *includes, *extra, '-c', str(src), '-o', str(obj)])
            compiled[src, checks] = obj
        return compiled[src, checks]

    programs = {}
    for n in args.programs:
        if n == 'contracts':
            parts = CONTRACTS
        elif n == 'shim_contracts':
            parts = {'host': ['windows', 'absent', 'runtime'], 'driver': [], 'tests': []}
        else:
            parts = {'host': AROUND + EXTRA[n], 'driver': [], 'tests': []}
        checks = n not in COUNTED
        objs = [compile_one(here / f'tgd3d_{n}.cpp', checks)]
        objs += [compile_one(here / f'host_{f}.cpp', checks) for f in parts['host']]
        objs += [compile_one(tgd3d / f'tgd3d_{f}.cpp', checks) for f in parts['driver']]
        objs += [compile_one(tgd3d / 'tests' / f'{f}.cpp', checks) for f in parts['tests']]
        # An older tree does not have all of them.
        core = [compile_one(f, checks) for f in (tgd3d / f'tgd3d_{c}.cpp' for c in CORE) if f.exists()]
        programs[n] = objs + core
        if not checks:
            programs[f'{n}-counts'] = objs + [compile_one(here / 'host_memory.cpp', checks)] + core
    dxbc_lib = args.dxbc_lib
    dxbc_objects = []
    if not dxbc_lib:
        dxbc_lib = args.out / 'libdxbc_spv.a'
        names = [n for pattern in DXBC for n in expand(pattern)]
        names += [f'ir/passes/{f.stem}' for f in sorted((dxbc_src / 'ir/passes').glob('*.cpp'))]
        for n in names:
            obj = objects / ('dxbc_' + n.replace('/', '_') + '.o')
            dxbc_objects.append(obj)
            jobs.append([args.cxx, '-std=c++17', '-O2', '-DNDEBUG', '-fno-exceptions', '-fPIC', *dxbc_defs,
                         f'-I{dxbc_src}', '-c', str(dxbc_src / f'{n}.cpp'), '-o', str(obj)])

    def run(cmd):
        r = subprocess.run(cmd, capture_output=True, text=True)
        return cmd, r

    failed = False
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for cmd, r in pool.map(run, jobs):
            if r.returncode:
                failed = True
                print(' '.join(cmd[-3:]), file=sys.stderr)
                print(r.stderr[:4000], file=sys.stderr)
    if failed:
        return 1
    if dxbc_objects:
        dxbc_lib.unlink(missing_ok=True)
        subprocess.run(['ar', 'rcs', str(dxbc_lib), *map(str, dxbc_objects)], check=True)
    util = args.nvk_build / 'src/util'
    libs = [util / 'libmesa_util.a', util / 'libmesa_util_simd.a', util / 'libmesa_util_clflush.a',
            util / 'libmesa_util_clflushopt.a', util / 'blake3/libblake3.a']
    libs += [args.nvk_build / 'src/c11/impl/libmesa_util_c11.a']
    # The stream checks look at the GPU's side with the model used for NVK.
    nvk_tests = args.nvk_build / 'src/nouveau/vulkan/tests/host'
    model = [nvk_tests / 'libnvk_stream_model.a', nvk_tests / 'libnvk_stream_shim.so',
             args.nvk_build / 'src/nouveau/headers/libnvidia_headers_c.a',
             args.nvk_build / 'src/nouveau/mme/libnouveau_mme.a']
    for name, objs in programs.items():
        out = args.out / f'tgd3d-{name}'
        parts = [str(l) for l in (model if 'stream' in EXTRA.get(name, []) else []) + libs if l.exists()]
        if args.gm20b_test_lib:
            parts.append(str(args.gm20b_test_lib))
        wrap = ['-Wl,--wrap=memcpy'] if name.endswith('-counts') else []
        r = subprocess.run([args.cxx, '-o', str(out), *wrap, *map(str, objs), str(dxbc_lib),
                            '-Wl,--start-group', *parts, '-Wl,--end-group',
                            '-ldl', '-lpthread', '-lm', '-lz', '-lzstd'], capture_output=True, text=True)
        if r.returncode:
            print(r.stderr[-6000:], file=sys.stderr)
            return 1
        print(out)
    return 0


sys.exit(main())
