#!/usr/bin/env python3
"""Check null-backend title FPS with a fixed clock and no window (Windows)."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    if os.name != "nt":
        print("SKIP: the title uses Win32")
        return 0
    compiler = shutil.which(os.environ.get("CC", "clang-cl"))
    if not compiler:
        raise RuntimeError("clang-cl is required in an x64 MSVC environment")
    with tempfile.TemporaryDirectory(prefix="null-title-") as tmp:
        exe = Path(tmp) / "title.exe"
        subprocess.run([
            compiler, "/nologo", "/std:c17", "/O1", "/MT", "/W4", "/UNDEBUG",
            "/D_CRT_SECURE_NO_WARNINGS", "/Iinclude", "/I.", f"/Fo{tmp}\\",
            "libs/video/tests/test_null_title_fps.c", f"/Fe{exe}", "/link",
            "user32.lib", "gdi32.lib",
        ], cwd=ROOT, check=True)
        subprocess.run([str(exe)], cwd=tmp, check=True, timeout=10)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
