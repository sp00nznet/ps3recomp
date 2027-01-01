#!/usr/bin/env python3
"""Real bounded SPURS scheduling with manufactured policy modules only."""
import os, platform, subprocess, tempfile
from pathlib import Path
if os.name == 'nt':
    print('SKIP: POSIX fixture'); raise SystemExit(0)
r=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='spurs-scheduler-') as tmp:
    out=Path(tmp)/'test'
    units=['spu_channels','spu_drain','spu_lockstep','spu_coherency','spu_workload',
           'spurs_policy','spurs_job','spu_tsp_weak','spu_vm_pagemap',
           'spurs_policy_blob_weak','spu_interp']
    subprocess.run([os.environ.get('CC','cc'),'-std=gnu17','-O1','-UNDEBUG',
        '-ffunction-sections','-fdata-sections',
        '-Wl,-dead_strip' if platform.system()=='Darwin' else '-Wl,--gc-sections',
        '-I'+str(r/'include'),'-I'+str(r/'runtime/spu'),'-I'+str(r/'runtime/platform'),
        str(r/'tests/test_spurs_scheduler.c'),
        *[str(r/'runtime/spu'/f'{u}.c') for u in units],
        str(r/'runtime/platform/win32_compat.c'),'-pthread','-lm','-o',str(out)],check=True)
    subprocess.run([str(out)],check=True,timeout=15)
    subprocess.run([str(out),'wake'],check=True,timeout=30,
                   env=dict(os.environ,SPURS_IDLE_PROBE='0',PS3RECOMP_SPURS_STORE_WAKE='1'))
