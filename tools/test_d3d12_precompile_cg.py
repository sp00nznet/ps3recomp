#!/usr/bin/env python3
"""Exercise offline and runtime DXBC on Windows using synthetic shaders."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
VIDEO = ROOT / "libs/video"


def program(profile, code):
    return struct.pack(">8I", profile, 6, 56 + len(code), 0, 0, 32, len(code), 56) + bytes(24) + code


def check(tmp):
    cc = [os.environ.get("CC", "clang-cl"), "/nologo", "/std:c17", "/O2",
          "/D_CRT_SECURE_NO_WARNINGS", "/I" + str(ROOT / "include"), "/I" + str(VIDEO)]
    subprocess.run(cc + [VIDEO / "tests/test_d3d12_shader_cache.c", "/Fe:fixture.exe"],
                   check=True, cwd=tmp)
    subprocess.run([tmp / "fixture.exe"], check=True, cwd=tmp)
    subprocess.run(cc + [ROOT / "tools/d3d12_precompile_cg.c", VIDEO / "rsx_vp_decompiler.c",
                         VIDEO / "rsx_fp_decompiler.c", "/Fe:prepare.exe"], check=True, cwd=tmp)
    vp = program(7003, struct.pack(">4I", 0, 0, 0, 1))
    # FP MOV with END, stored as pairs of swapped halfwords.
    words = [(1 << 24) | (15 << 9) | (1 << 13) | 1,
             1 | (1 << 11) | (2 << 13) | (3 << 15) | (7 << 18) | (1 << 23) | (2 << 25) | (3 << 27),
             0, 0]
    fp = program(7004, struct.pack(">4I", *[((w >> 16) | (w << 16)) & 0xffffffff for w in words]))
    (tmp / "input.bin").write_bytes(vp + fp + vp[:-4])
    variants = (VIDEO / "rsx_d3d12_pull_shader.h").is_file()
    has_b1 = "RSX_FP_LEGACY_SLOTS" in (VIDEO / "rsx_fp_decompiler.h").read_text(encoding="utf-8")
    outputs = []
    for mode in ("off", "on", "repeat"):
        flag = str(int(mode != "off"))
        env = dict(os.environ, PS3RECOMP_D3D12_VERTEX_PULL=flag,
                   PS3RECOMP_D3D12_PREPARED_PSO=flag, FP_CONSTBUF="1")
        result = subprocess.run([tmp / "prepare.exe", "input.bin", mode], cwd=tmp, check=True,
                                env=env, stdout=subprocess.PIPE, text=True)
        files = {f.name: f.read_bytes() for f in (tmp / mode).glob("dxbc-*.bin")}
        count = 2 + (int(variants) + int(has_b1) if mode != "off" else 0)
        if not any(b"alpha_state" in b for b in files.values()):
            raise RuntimeError("the fragment record is not the text the backend compiles")
        if has_b1 and mode != "off" and not any(b"fp_constants[128]" in b for b in files.values()):
            raise RuntimeError("missing legacy b1 shader")
        if len(files) != count or "discovered=2 programs=2" not in result.stdout:
            raise RuntimeError(result.stdout)
        outputs.append(files)
    if outputs[1] != outputs[2] or any(outputs[1].get(k) != v for k, v in outputs[0].items()):
        raise RuntimeError("offline cache records differ across runs")
    print("PASS synthetic VP, FP, truncated input and repeatable offline records")


if __name__ == "__main__":
    if os.name != "nt":
        print("SKIP: D3D12 needs Windows")
    else:
        with tempfile.TemporaryDirectory() as path:
            check(Path(path))
