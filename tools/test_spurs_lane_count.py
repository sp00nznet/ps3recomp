#!/usr/bin/env python3
"""Compile authored lane-setting cases against the production parser."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def main():
    compiler = shutil.which(os.environ.get("CC", "clang-cl" if os.name == "nt" else "cc"))
    if not compiler:
        raise RuntimeError("A C17 compiler is required")
    with tempfile.TemporaryDirectory(prefix="spurs-lanes-") as tmp:
        exe = Path(tmp) / ("test.exe" if os.name == "nt" else "test")
        source = str(ROOT / "tests/test_spurs_lane_count.c")
        if os.name == "nt":
            args = [compiler, "/nologo", "/std:c17", "/W4", "/WX", "/O1",
                    "/UNDEBUG", source, f"/Fe{exe}"]
        else:
            args = [compiler, "-std=c17", "-Wall", "-Wextra", "-Werror", "-O1",
                    "-UNDEBUG", source, "-o", str(exe)]
        subprocess.run(args, cwd=tmp, check=True)
        subprocess.run([str(exe)], cwd=tmp, check=True, timeout=10)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
