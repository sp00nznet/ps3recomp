#!/usr/bin/env python3
"""The PPU end of a SPURS LFQueue (initialize, push) against the SPU end's own protocol."""
import os
from pathlib import Path
import platform
import subprocess
import tempfile
from gen_hle_nids import scan
ROOT = Path(__file__).resolve().parents[1]
assert (0x8A85674D, '_cellSpursLFQueuePushBody') in scan(ROOT / 'libs/spurs/cellSpurs.c'), \
    '_cellSpursLFQueuePushBody is not exported'
if os.name == 'nt':
    print('SKIP: POSIX fixture; export checked')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='spurs-lfqueue-') as tmp:
    out = Path(tmp) / 'test'
    units = ['spu_channels', 'spu_drain', 'spu_lockstep', 'spu_coherency', 'spu_workload', 'spurs_policy',
             'spurs_job', 'spu_tsp_weak', 'spu_vm_pagemap', 'spurs_policy_blob_weak', 'spu_interp']
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-D_GNU_SOURCE', '-O1', '-UNDEBUG',
                    '-ffunction-sections', '-fdata-sections',
                    '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections',
                    *['-I' + str(ROOT / d) for d in ('include', 'runtime/spu', 'runtime/platform', 'libs/spurs')],
                    str(ROOT / 'tests/test_spurs_lfqueue.c'),
                    str(ROOT / 'libs/spurs/spurs_taskset.c'), str(ROOT / 'libs/spurs/spurs_pm.c'),
                    *[str(ROOT / 'runtime/spu' / f'{u}.c') for u in units],
                    str(ROOT / 'runtime/platform/win32_compat.c'), '-pthread', '-lm', '-o', str(out)], check=True)
    subprocess.run([str(out)], check=True, timeout=60)
