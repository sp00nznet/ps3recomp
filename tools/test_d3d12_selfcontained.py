#!/usr/bin/env python3
"""Build and run the self-contained legacy D3D12 helper tests (Windows).

They need no game data and no GPU: what touches a device uses WARP.
"""
import os
import subprocess
import tempfile
from pathlib import Path

from msvc_env import environ

# Test -> extra sources. A missing file must fail, not skip, so list only
# tests that are in the tree.
TESTS = {
    "test_d3d12_bc_heap": [],
    "test_d3d12_cpu_readback": [],
    "test_d3d12_fp_source": [],
    "test_d3d12_frame_textures": [],
    "test_d3d12_mip_plan": ["libs/video/rsx_texture_layout.c"],
    "test_d3d12_pipeline_cache": [],
    "test_dxbc_producer": [],
}

if os.name != "nt":
    print("SKIP: D3D12 needs Windows")
    raise SystemExit(0)

ROOT = Path(__file__).resolve().parents[1]
for name, extra in TESTS.items():
    with tempfile.TemporaryDirectory(prefix=name + "-") as tmp:
        exe = Path(tmp) / "test.exe"
        sources = [str(ROOT / s) for s in ("libs/video/tests/" + name + ".c", *extra)]
        subprocess.run([os.environ.get("CC", "clang-cl"), "/nologo", "/std:c17", "/W0", "/UNDEBUG",
                        "/D_CRT_SECURE_NO_WARNINGS", "/I" + str(ROOT / "include"),
                        "/I" + str(ROOT / "libs/video"), *sources, "/Fe:" + str(exe), "/link",
                        "d3d12.lib", "dxgi.lib", "dxguid.lib", "d3dcompiler.lib"],
                       cwd=tmp, env=environ(), check=True)
        subprocess.run([str(exe)], cwd=tmp, check=True, timeout=120)
    print("PASS", name, flush=True)
