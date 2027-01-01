#!/usr/bin/env python3
"""Replacement files from PS3_MODS_ROOT (runtime/syscalls/vfs_mods.h).

Both file systems a title can use, cellFs (ppu_fs.cpp) and the raw sys_fs calls
(sys_fs.c), read a file from a mod when one has it, never write to one, and
leave everything else alone. This builds runtime/ppu/tests/test_fs_mods.cpp with
both and runs it. POSIX hosts only, like the feature.

Usage:
    python3 tools/test_ppu_fs_mods.py [--exe-out PATH] [--build-only]
"""

import argparse
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
FIXTURE = os.path.join(ROOT, "runtime", "ppu", "tests", "test_fs_mods.cpp")
INCLUDE_DIRS = ["include", "runtime/ppu", "runtime/memory", "runtime", "libs", "."]


def _cxx():
    return (shutil.which(os.environ.get("CXX", "c++")) or shutil.which("g++")
            or shutil.which("clang++"))


def _stub_header():
    spec = importlib.util.spec_from_file_location(
        "ppu_lifter", os.path.join(TOOLS, "ppu_lifter.py"))
    lifter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(lifter)
    return lifter.HEADER_PREAMBLE


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe-out", help="keep the built test program at this path")
    ap.add_argument("--build-only", action="store_true",
                    help="build (for another machine, e.g. a Windows target) and stop")
    args = ap.parse_args()

    if os.name == "nt":
        print("skip test_ppu_fs_mods: POSIX hosts only")
        return 0
    cxx = _cxx()
    if cxx is None:
        if os.environ.get("CI"):
            print("FAIL: no C++ compiler found")
            return 1
        print("skip test_ppu_fs_mods: no C++ compiler")
        return 0
    with tempfile.TemporaryDirectory() as td:
        with open(os.path.join(td, "ppu_recomp.h"), "w") as fh:
            fh.write(_stub_header())
        exe = args.exe_out or os.path.join(td, "test_fs_mods")
        cmd = [cxx, "-std=gnu++17", "-w", "-I" + td]
        cmd += ["-I" + os.path.join(ROOT, d) for d in INCLUDE_DIRS]
        obj = os.path.join(td, "sys_fs.o")
        cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc") or "clang"
        r = subprocess.run([cc, "-std=gnu17", "-w", "-ffunction-sections", "-I" + ROOT,
                            "-I" + os.path.join(ROOT, "include"), "-c",
                            os.path.join(ROOT, "runtime", "syscalls", "sys_fs.c"), "-o", obj],
                           capture_output=True, text=True)
        if r.returncode != 0:
            print("FAIL: sys_fs.c did not build")
            print((r.stdout + r.stderr)[-4000:])
            return 1
        cmd += ["-o", exe, FIXTURE, obj, "-pthread",
                "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections"]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            print("FAIL: fixture did not build")
            print((r.stdout + r.stderr)[-4000:])
            return 1
        if args.build_only:
            print(f"built {exe}")
            return 0
        r = subprocess.run([exe, td], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        return r.returncode


if __name__ == "__main__":
    sys.exit(main())
