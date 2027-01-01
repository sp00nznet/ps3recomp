#!/usr/bin/env python3
"""sceNpTrophy: registration delivers its completion through the guest's sysutil
callbacks (test_trophy_registration.c, which links cellSysutil.c), and contexts,
handles and the big-endian info structs (test_trophy_start.c). Both compile
sceNpTrophy.c in."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
if os.name == 'nt':
    print('SKIP: the trophy fixtures use POSIX linking')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='trophy-') as tmp:
    linker = ['-Wl,-dead_strip', '-pthread'] if sys.platform == 'darwin' else ['-Wl,--gc-sections', '-pthread', '-lm']
    for name, extra in (('test_trophy_registration', ['libs/system/cellSysutil.c']), ('test_trophy_start', [])):
        binary = Path(tmp) / name
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG',
                        '-ffunction-sections', '-fdata-sections', '-I' + str(root / 'include'),
                        str(root / 'libs/network/tests' / (name + '.c')),
                        *(str(root / f) for f in extra), *linker,
                        '-o', str(binary)], check=True)
        result = subprocess.run([str(binary)], timeout=30, capture_output=True, text=True)
        print(result.stdout.strip())
        if result.returncode:
            print(result.stderr[-2000:])
            raise SystemExit(name + ' failed')
