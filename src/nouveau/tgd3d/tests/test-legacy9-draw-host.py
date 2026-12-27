#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile the shipped legacy9 draw path on a host and check its DDI results.

tgd3d_legacy9_draw.cpp and tgd3d_legacy9_shader_ddi.cpp are built unmodified,
with legacy9_host_sdk.h standing in for the Windows SDK and WDK. --tgd3d selects
another revision's directory, so the same checks can show a defect before its
fix. No D3D9 runtime, shader compiler, GPU or pixel is involved.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
repo = tests.parents[3]
SDK = ("windows.h", "winddk_compat.h", "d3d9.h", "d3d9types.h", "d3d10_1.h", "d3d10umddi.h", "dxgiformat.h",
       "vulkan/util/vk_wsi_win32_runtime.h", "vulkan/util/vk_internal_exts.h")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tgd3d", type=Path, default=tests.parent, help="directory with the sources under test")
    source = parser.parse_args().tgd3d.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="tgd3d-legacy9-draw-") as temp:
        sdk, exe = Path(temp) / "sdk", Path(temp) / "test"
        for name in SDK:
            header = sdk / name
            header.parent.mkdir(parents=True, exist_ok=True)
            header.write_text('#include "%s"\n' % (tests / "legacy9_host_sdk.h"))
        subprocess.run([os.environ.get("CXX", "clang++"), "-std=c++17", "-O1", "-g", "-Wall", "-Werror",
                        "-fsanitize=address,undefined", "-I" + str(sdk), "-I" + str(source),
                        "-I" + str(repo / "include"), "-I" + str(repo / "src"),
                        str(tests / "legacy9_draw_host.cpp"), str(source / "tgd3d_legacy9_draw.cpp"),
                        str(source / "tgd3d_legacy9_shader_ddi.cpp"), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True, timeout=60)


if __name__ == "__main__":
    main()
