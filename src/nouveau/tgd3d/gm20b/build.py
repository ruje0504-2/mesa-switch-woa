#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the optional standalone ARM64 shader compiler from a pinned UAM archive."""

import argparse
import concurrent.futures
import hashlib
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

REV = "5a5afc2bae8b55409ab36ba45be63fcb73f68993"
SHA256 = "179a9485689d7fa4e1e0e6adc5bc2de279572588e88b5394370458c026348a50"
HERE = Path(__file__).resolve().parent

ANY_ZERO = "(imm0.isInteger(0)) {\n"
FREE_ZERO = "(imm0.isInteger(0) && !(i->precise && isFloatType(i->dType))) {\n"
# Corrections of the pinned compiler: file, text and replacement. They are
# made in the extracted copy only, and each text has to be there once.
CORRECTIONS = (
    # Testing the result of a comparison against zero becomes a comparison
    # of its operands. No other condition stands for an unordered operand,
    # the predicate of a SET_AND, or a mask read as a float, which is NaN.
    ("nv50_ir_peephole.cpp",
     "      switch (ccZ) {\n      case CC_LT: cc = CC_FL; break;",
     "      if (isFloatType(i->sType) && ccZ != CC_NE)\n         return false;\n"
     "      switch (ccZ) {\n      case CC_LT: cc = CC_FL; break;"),
    # The negation of -|x| is |x|, not x.
    ("nv50_ir_peephole.cpp",
     "            mod = mod & Modifier(~NV50_IR_MOD_ABS);\n"
     "            if (mod == Modifier(0))\n               i->op = OP_MOV;\n",
     "            mod = mod & Modifier(~NV50_IR_MOD_ABS);\n"),
    # Zero times infinity or NaN is NaN without permission to refactor.
    ("nv50_ir_peephole.cpp",
     "      } else\n      if " + ANY_ZERO + "         i->op = OP_MOV;\n",
     "      } else\n      if " + FREE_ZERO + "         i->op = OP_MOV;\n"),
    ("nv50_ir_peephole.cpp",
     "   case OP_MAD:\n      if " + ANY_ZERO, "   case OP_MAD:\n      if " + FREE_ZERO),
    ("nv50_ir_from_tgsi.cpp",
     "   mkOp2(OP_MUL, TYPE_F32, dotp, src0, src1)\n      ->dnz = info->io.mul_zero_wins;\n",
     "   const bool precise = code->insns[ip].Instruction.Precise;\n"
     "   Instruction *product = mkOp2(OP_MUL, TYPE_F32, dotp, src0, src1);\n"
     "   product->dnz = info->io.mul_zero_wins;\n   product->precise = precise;\n"),
    ("nv50_ir_from_tgsi.cpp",
     "      mkOp3(OP_MAD, TYPE_F32, dotp, src0, src1, dotp)\n         ->dnz = info->io.mul_zero_wins;\n",
     "      product = mkOp3(OP_MAD, TYPE_F32, dotp, src0, src1, dotp);\n"
     "      product->dnz = info->io.mul_zero_wins;\n      product->precise = precise;\n"),
    # An FP32 ADD or MUL flushes denormals. A MOV (or NEG) does not.
    # Keep these arithmetic instructions when refactoring is forbidden.
    ("nv50_ir_peephole.cpp",
     "      if (!i->postFactor && (imm0.isInteger(1) || imm0.isInteger(-1))) {\n",
     "      if (!i->postFactor && !(i->precise && isFloatType(i->dType)) &&\n"
     "          (imm0.isInteger(1) || imm0.isInteger(-1))) {\n"),
    ("nv50_ir_peephole.cpp",
     "      if (i->usesFlags())\n         break;\n      if " + ANY_ZERO,
     "      if (i->usesFlags())\n         break;\n      if " + FREE_ZERO),
    # Three constants of a MAD with saturation.
    ("nv50_ir_peephole.cpp",
     "   i->getSrc(0)->reg.size = typeSizeof(i->dType);\n\n   i->op = OP_MOV;\n}",
     "   i->getSrc(0)->reg.size = typeSizeof(i->dType);\n\n"
     "   i->op = i->saturate ? OP_SAT : OP_MOV;\n"
     "   if (i->saturate)\n      unary(i, *i->getSrc(0)->asImm());\n}"),
)


def extract(archive, out):
    # A single local input. No network, SDK, or floating branch.
    with archive.open("rb") as data:
        if hashlib.sha256(data.read()).hexdigest() != SHA256:
            raise ValueError("expected UAM archive " + SHA256)
        data.seek(0)
        with tarfile.open(fileobj=data, mode="r:gz") as source:
            for item in source:
                name = Path(item.name)
                if (not (item.isdir() or item.isfile()) or not name.parts or
                        name.parts[0] != "uam-" + REV or ".." in name.parts or
                        "\\" in item.name or ":" in item.name):
                    raise ValueError("unexpected UAM archive member")
                if item.isfile():
                    path = out / name
                    path.parent.mkdir(exist_ok=True, parents=True)
                    with path.open("xb") as dest:
                        shutil.copyfileobj(source.extractfile(item), dest)
    return out / ("uam-" + REV)


def build(a, tmp):
    src = extract(a.archive, tmp)
    mesa = src / "mesa-imported"
    # UAM 5a5afc2: a 31-bit tail mask can overflow signed int at
    # (1 << 31) - 1. Patch only the extracted copy, before compilation.
    util = mesa / "codegen/nv50_ir_util.cpp"
    code = util.read_bytes()
    for size, occurrences in ((b"size", 2), (b"nBits", 1)):
        mask = b"(1 << (" + size + b" % 32)) - 1"
        if code.count(mask) != occurrences:
            raise ValueError("unexpected UAM BitSet implementation")
        code = code.replace(mask, mask.replace(b"1 <<", b"1u <<"))
    util.write_bytes(code)
    for name, old, new in CORRECTIONS:
        path = mesa / "codegen" / name
        text = path.read_bytes().decode("utf-8")
        if text.count(old) != 1:
            raise ValueError("unexpected UAM source in " + name)
        path.write_bytes(text.replace(old, new).encode("utf-8"))
    units = sorted((mesa / "codegen").glob("*.cpp"))
    units.append(mesa / "util/bitscan.c")
    units += [mesa / "tgsi" / ("tgsi_" + name + ".c")
              for name in "build info parse scan strings util iterate".split()]
    units.append(HERE / "shader.cpp")
    flags = ["-O2", "-DNDEBUG", "-DDESKTOP", "-D_USE_MATH_DEFINES",
             "-Ddebug_get_bool_option=tgd3d_uam_bool_option", "-fno-strict-aliasing",
             "-ffunction-sections", "-fdata-sections", "-I" + str(mesa), "-I" + str(src / "source"),
             "-Wno-deprecated-declarations", "-Wno-c++11-narrowing"]
    if a.host_tests:
        flags += ["-DHAVE_POSIX_MEMALIGN", "-D_GNU_SOURCE", "-D_DARWIN_C_SOURCE"]
        cc, cxx = "clang", "clang++"
        extra = ["-O1", "-fno-omit-frame-pointer", "-fsanitize=address,undefined",
                 "-fno-sanitize-recover=undefined"] if a.sanitize else []
    else:
        cc = str(a.bin / "aarch64-w64-mingw32-clang")
        cxx = cc + "++"
        flags += ["-mno-ms-bitfields", "-D__STDC_FORMAT_MACROS", "-D__USE_MINGW_ANSI_STDIO=1"]
        extra = []

    def compile_unit(src):
        cpp = src.suffix == ".cpp"
        obj = tmp / (src.name + ".o")
        subprocess.run([cxx if cpp else cc, *flags, *extra, "-std=c++17" if cpp else "-std=gnu11",
                        "-c", src, "-o", obj], check=True)
        return obj

    with concurrent.futures.ThreadPoolExecutor(max_workers=a.jobs) as workers:
        objs = list(workers.map(compile_unit, units))
    # Import only the code-generation objects referenced by our frontend.
    # The UAM debug-only TGSI printer depends on the full Mesa runtime.
    archive = tmp / "codegen.a"
    ar = 'ar' if a.host_tests else a.bin / "llvm-ar"
    subprocess.run([ar, "rcs", archive, *objs[:-1]], check=True)
    objs = [objs[-1], archive]
    if a.host_tests:
        for test, files in (("test_cache", []), ("test_compiler", objs)):
            # Tests use asserts. Build them separately without -DNDEBUG.
            prog = tmp / test
            subprocess.run([cxx, "-std=c++17", *extra, HERE / (test + ".cpp"), *files, "-o", prog],
                           check=True)
            subprocess.run([prog], check=True, cwd=tmp)
        if a.out and not a.sanitize:
            # A host-model test may link the frontend into the DDI harness.
            # Only the Windows helper below is used with actual games.
            subprocess.run([ar, "rcs", archive, objs[0]], check=True)
            a.out.mkdir(exist_ok=True, parents=True)
            shutil.copy2(archive, a.out / "libgm20b_test.a")
        return

    link = ["-static", "-Wl,--gc-sections,--no-insert-timestamp"]
    obj = tmp / "worker.o"
    subprocess.run([cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-c",
                    HERE / "worker.c", "-o", obj], check=True)
    exe = tmp / "tg-compiler-arm64.exe"
    subprocess.run([cxx, obj, *objs, *link, "-o", exe], check=True)
    a.out.mkdir(exist_ok=True, parents=True)
    shutil.copy2(exe, a.out / exe.name)
    if a.client:
        for arch in a.client:
            exe = a.out / ("test-gm20b-" + arch + ".exe")
            subprocess.run([a.bin / (arch + "-w64-mingw32-clang++"), "-std=c++17", "-O2",
                            "-D_WIN32_WINNT=0x0a00", "-Wall", "-Wextra", "-Werror",
                            HERE / "test_client.cpp", *link, "-o", exe], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", required=True, type=Path)
    parser.add_argument("--bin", type=Path, help="LLVM-MinGW bin directory")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--client", choices=["i686", "x86_64", "arm64ec", "aarch64"], action="append")
    parser.add_argument("--host-tests", action="store_true")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--jobs", type=int, default=3)
    a = parser.parse_args()
    if a.host_tests and a.client:
        parser.error("--client requires a Windows build")
    if not a.host_tests and (not a.bin or not a.out or a.sanitize):
        parser.error("pass --bin and --out for Windows, or --host-tests for native CPU tests")
    if a.jobs < 1:
        parser.error("--jobs must be positive")
    with tempfile.TemporaryDirectory(prefix="tgd3d-gm20b-") as directory:
        build(a, Path(directory))


if __name__ == "__main__":
    main()
