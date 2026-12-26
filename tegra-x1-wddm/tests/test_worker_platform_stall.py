#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the worker loop against a slow, hung or closing platform provider.

Compiles the actual windows/worker.c and windows/dvfs.c, the submit, preempt
and service functions of windows/work_queue.c and platform/t214_clock.c into
one deterministic virtual-time harness (tests/test_worker_platform_stall.c).
--baseline REV builds it from REV's sources with pre-fix expectations, so the
defects are shown, not assumed. Not a Windows kernel, Dxgkrnl, GPU, PMIC,
timing or device test.
"""
from pathlib import Path
import argparse, io, subprocess, sys, tarfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--cc', default='clang')
p.add_argument('--out', type=Path, required=True)
p.add_argument('--baseline', metavar='REV',
               help='build from this git revision and expect the pre-fix behavior')
a = p.parse_args()
here = Path(__file__).resolve().parents[1]
a.out.mkdir(parents=True, exist_ok=True)

if a.baseline:
    top = subprocess.run(['git', '-C', str(here), 'rev-parse', '--show-toplevel'],
                         check=True, capture_output=True, text=True).stdout.strip()
    prefix = str(here.relative_to(Path(top)))
    blob = subprocess.run(['git', '-C', top, 'archive', a.baseline, f'{prefix}/windows',
                           f'{prefix}/platform', f'{prefix}/core'],
                          check=True, capture_output=True).stdout
    dest = a.out / 'baseline-src'
    with tarfile.open(fileobj=io.BytesIO(blob)) as t:
        t.extractall(dest, filter='data')
    root = dest / prefix
else:
    root = here
windows, platform = root / 'windows', root / 'platform'


def fragment(name, begin, end, inclusive=False):
    source = (windows / name).read_text()
    assert source.count(begin) == 1, (name, begin)
    start = source.index(begin)
    stop = source.index(end, start)
    return source[start:stop + (len(end) if inclusive else 0)] + '\n'


fragments = {
    'TG_WORK_RECORD_FRAGMENT': fragment('context.h', 'struct _TG_GPU_CONTEXT_WORK {', '};', True),
    'TG_EVENT_FRAGMENT': ''.join(fragment('diagnostic_events.h', f'enum {name} {{', '};', True)
                                 for name in ('tg_gpu_recovery_source', 'tg_gpu_execution_source',
                                              'tg_gpu_execution_stage')) +
                         fragment('diagnostic_events.h', 'enum tg_gpu_timing_kind {',
                                  '/* Event 3/version 1'),
    'TG_QUEUE_FRAGMENT': fragment('work_queue.c', 'static VOID trace_stage(', 'static bool snapshot_fault_abort(') +
                         fragment('work_queue.c', 'static BOOLEAN preempt_entry(', 'static bool check_mapping(') +
                         fragment('work_queue.c', 'NTSTATUS TgGpuServiceWorkQueue(', 'NTSTATUS TgGpuResetWorkQueue('),
}
shim = a.out / 'nt-shim'
shim.mkdir(exist_ok=True)
for hdr in ('ntifs.h', 'wdm.h'):
    (shim / hdr).write_text('/* host substitute: definitions come from test_worker_platform_stall.c */\n')
defines = [f'-DTG_{name.upper()}_SOURCE="{(windows / (name + ".c")).resolve()}"' for name in ('worker', 'dvfs')]
for macro, text in fragments.items():
    path = a.out / (macro.lower() + '.inc')
    path.write_text(text)
    defines.append(f'-D{macro}="{path.resolve()}"')
if a.baseline:
    defines.append('-DTG_EXPECT_BASELINE=1')
exe = a.out / 'test-worker-platform-stall'
cmd = [a.cc, '-std=c11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
       '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
       f'-I{shim}', f'-I{windows}', f'-I{platform}', f'-I{root / "core"}', *defines,
       str(here / 'tests/test_worker_platform_stall.c'), str(platform / 't214_clock.c'), '-o', str(exe)]
subprocess.run(cmd, check=True)
r = subprocess.run([str(exe.resolve())], text=True, capture_output=True, timeout=300)
sys.stdout.write(r.stdout)
sys.stderr.write(r.stderr)
sys.exit(r.returncode)
