#!/usr/bin/env python3
"""MFC DMA range guard against a 4 KiB no-access page inside a committed 64 KiB chunk."""
import os
import subprocess
import tempfile
from pathlib import Path
from msvc_env import environ

root = Path(__file__).resolve().parents[1]
includes = [str(root / p) for p in ("include", "runtime/spu", "runtime/platform")]
sources = [str(root / p) for p in ("runtime/spu/tests/test_spu_dma_guard.c",
                                   "runtime/spu/spu_vm_pagemap.c",
                                   "runtime/platform/win32_compat.c")]
with tempfile.TemporaryDirectory(prefix="spu-dma-guard-") as tmp:
    binary = Path(tmp) / ("test.exe" if os.name == "nt" else "test")
    if os.name == "nt":
        command = [os.environ.get("CC", "clang-cl"), "/nologo", "/W0", "/O1", "/UNDEBUG",
                   "/D_CRT_SECURE_NO_WARNINGS", *("/I" + i for i in includes), *sources,
                   "/Fe:" + str(binary)]
    else:
        command = [os.environ.get("CC", "cc"), "-std=gnu17", "-O1", "-UNDEBUG",
                   *("-I" + i for i in includes), *sources, "-lpthread", "-lm", "-o", str(binary)]
    subprocess.run(command, cwd=tmp, env=environ(), check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: MFC range guard at a 4 KiB guard page")
