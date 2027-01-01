#!/usr/bin/env python3
"""The control register's get follows the walker across a JUMP
(libs/video/tests/test_gcm_get_on_jump.c, which compiles cellGcmSys.c in)."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from msvc_env import environ

root = Path(__file__).resolve().parents[1]

with tempfile.TemporaryDirectory(prefix='gcm-get-on-jump-') as tmp:
    binary = Path(tmp) / ('test.exe' if os.name == 'nt' else 'test')
    sources = [root / 'libs/video/tests/test_gcm_get_on_jump.c',
               root / 'runtime/platform/win32_compat.c']
    includes = [root / 'include', root / 'libs/video']
    if os.name == 'nt':
        # Let LTO discard the unused HLE entry points and their dependencies.
        cmd = [os.environ.get('CC', 'clang-cl'), '/nologo', '/W0', '/O2', '/std:c17',
               '-flto', '-fuse-ld=lld', '/D_CRT_SECURE_NO_WARNINGS',
               *('/I' + str(i) for i in includes), *sources, '/Fe:' + str(binary),
               '/link', '/OPT:REF']
    else:
        linker = ['-Wl,-dead_strip'] if sys.platform == 'darwin' else ['-Wl,--gc-sections', '-pthread', '-lm']
        cmd = [os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG',
               '-ffunction-sections', '-fdata-sections',
               *('-I' + str(i) for i in includes), *sources, *linker, '-o', binary]
    subprocess.run(cmd, cwd=tmp, env=environ(), check=True)
    result = subprocess.run([str(binary)], timeout=60, capture_output=True, text=True)
    print(result.stdout.strip())
    if result.returncode:
        print(result.stderr[-2000:])
        raise SystemExit('test_gcm_get_on_jump failed')
