#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build an offscreen GM20B WDDM test with two local UAM shaders."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MESA = HERE.parents[2]
KMT = MESA / "src/nouveau/vulkan/nvkmd/windows"
CORE = MESA / "tegra-x1-wddm/core"
ARCH = {"aarch64": "_ARM64_", "x86_64": "_AMD64_", "i686": "_X86_"}


def decode(raw, vertex):
    # Only the fixed no-descriptor shader pair below is supported.
    if len(raw) < 24:
        raise ValueError("truncated DKSH")
    magic, header, control, code, programs, count = struct.unpack_from("<6I", raw)
    if (magic != 0x48534B44 or header != 24 or count != 1 or
            not header <= programs <= control - 24 or programs % 4 or
            not 0 < code <= 2048 or code % 256 or control % 256 or
            control + code != len(raw)):
        raise ValueError("unexpected DKSH container")
    stage, entry, regs = struct.unpack_from("<3I", raw, programs)
    if stage != (0 if vertex else 1) or entry != 48 or not 4 <= regs <= 24:
        raise ValueError("unexpected program layout")
    _, constants, scratch = struct.unpack_from("<3I", raw, programs + 12)
    if constants or scratch:
        raise ValueError("unexpected constant or scratch storage")
    packet = raw[control + entry:]
    # Reject a changed shader interface, local memory, or additional I/O.
    expected = [0] * 20
    expected[0] = 0x60461 if vertex else 0x65462
    expected[4] = 0xff000
    if vertex:
        expected[10] = 0x80000000  # vertex ID
        expected[13] = 0xf000      # XYZW
    else:
        expected[5] = 0x80000000   # position W
        expected[18] = 0xf         # color 0
    if packet[:80] != struct.pack("<20I", *expected):
        raise ValueError("unexpected Maxwell shader header")
    return regs, packet


def make_fixture(uam, work):
    lines = ['#define GM20B_FIXTURE_NAME "uam"']
    for tag, stage in [("vs", "vert"), ("ps", "frag")]:
        path = work / (tag + ".dksh")
        subprocess.run([uam, "-s", stage, "-o", path, HERE / ("rect." + stage)],
                       check=True)
        regs, packet = decode(path.read_bytes(), stage == "vert")
        ww = [hex(w) + "u" for w, in struct.iter_unpack("<I", packet)]
        lines += ["#define GM20B_%s_REGISTERS %du" % (tag.upper(), regs),
                  "static const uint32_t gm20b_%s[] = {%s};" % (tag, ",".join(ww))]
        print(tag, "gprs", regs, "sha256", hashlib.sha256(packet).hexdigest())
    (work / "gm20b_fixture.h").write_text("\n".join(lines) + "\n", encoding="ascii")


def build(args, work):
    arch = args.arch
    sdk, wdk = (p.resolve() for p in (args.sdk_include, args.wdk_include))
    cl = [args.clang_cl, "--target=" + arch + "-pc-windows-msvc", "/c", "/std:c11",
          "/W4", "/WX", "-Wno-nonportable-include-path", "/D" + ARCH[arch],
          "/I" + str(KMT), "/imsvc" + str(sdk / "um"), "/imsvc" + str(sdk / "shared"),
          "/imsvc" + str(wdk / "km/crt"), "/O2", "/Gy", "/GS-", "/Zl"]
    # Compile WDK structures with clang-cl. The rest uses LLVM-MinGW.
    objects = []
    for source in [KMT / "kmt_native.c", HERE / "context.c"]:
        obj = work / (source.stem + ".obj")
        subprocess.run([*cl, "/Fo" + str(obj), "--", source], check=True)
        objects.append(obj)
    cc = args.mingw_bin / (arch + "-w64-mingw32-clang")
    includes = [KMT, CORE, MESA / "src", MESA / "src/nouveau/headers",
                MESA / "include", work]
    inputs = [KMT / "kmt.c", CORE / "gr_clear.c", CORE / "gr_draw.c", CORE / "report.c",
              MESA / "src/nouveau/horizon/nouveau_horizon_gm20b.c", HERE / "check.c"]
    out = work / "gm20b-uam.exe"
    subprocess.run([cc, "-std=c11", "-O2", "-DNDEBUG", "-Wall", "-Wextra", "-Werror",
                    "-ffunction-sections", "-fdata-sections", *["-I" + str(p) for p in includes],
                    *inputs, *objects, "-Wl,--gc-sections,--no-insert-timestamp",
                    "-lgdi32", "-o", out], check=True)
    return out.read_bytes()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk-include", type=Path, required=True)
    parser.add_argument("--wdk-include", type=Path, required=True)
    parser.add_argument("--mingw-bin", type=Path, required=True)
    parser.add_argument("--clang-cl", default="clang-cl")
    parser.add_argument("--uam", default="uam")
    parser.add_argument("--arch", choices=ARCH, default="aarch64")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as name:
        work = Path(name)
        make_fixture(args.uam, work)
        data = build(args, work)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(data)
    print(args.out, "sha256", hashlib.sha256(data).hexdigest())


if __name__ == "__main__":
    main()
