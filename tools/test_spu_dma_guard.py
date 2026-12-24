#!/usr/bin/env python3
"""MFC DMA range guard against a 4 KiB PROT_NONE page inside a committed 64 KiB chunk."""
import os
import subprocess
import tempfile
from pathlib import Path

if os.name == "nt":
    print("SKIP: fixture builds with the POSIX toolchain flags")
    raise SystemExit(0)
root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="spu-dma-guard-") as tmp:
    binary = Path(tmp) / "test_spu_dma_guard"
    subprocess.run([
        os.environ.get("CC", "cc"), "-std=gnu17", "-O1", "-UNDEBUG",
        "-I" + str(root / "include"), "-I" + str(root / "runtime/spu"),
        "-I" + str(root / "runtime/platform"),
        str(root / "runtime/spu/tests/test_spu_dma_guard.c"),
        str(root / "runtime/spu/spu_vm_pagemap.c"),
        str(root / "runtime/platform/win32_compat.c"),
        "-lpthread", "-lm", "-o", str(binary),
    ], check=True)
    subprocess.run([str(binary)], check=True)
print("PASS: MFC range guard rejects a DMA crossing a 4 KiB guard page")
