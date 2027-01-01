"""D3D12 draw-window cache, with fake CPU descriptors and no GPU."""
import os
from pathlib import Path
import subprocess
import tempfile
from msvc_env import environ

if os.name != "nt":
    print("SKIP: Windows D3D12")
    raise SystemExit(0)

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="draw-views-") as tmp:
    out = Path(tmp) / "test.exe"
    src = root / "libs/video/tests/test_d3d12_draw_views.c"
    for extra in ([], ["/DPS3RECOMP_D3D12_VIEW_HINTS"]):
        cmd = [os.environ.get("CC", "clang-cl"), "/nologo", "/std:c17", "/O2", "/UNDEBUG", *extra,
               str(src), "dxguid.lib", "/Fe:" + str(out)]
        subprocess.run(cmd, cwd=tmp, env=environ(), check=True)
        subprocess.run([str(out)], cwd=tmp, check=True, timeout=30)
