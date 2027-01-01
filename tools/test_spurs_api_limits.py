#!/usr/bin/env python3
"""cellSpurs argument limits (maxContention clamp, RequestIdleSpu workload check, GetInfo's SPU thread ids)."""
import os, platform, subprocess, tempfile
from pathlib import Path
if os.name == 'nt':
    print('SKIP: POSIX fixture'); raise SystemExit(0)
r=Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='spurs-limits-') as tmp:
    out=Path(tmp)/'test'
    units=['spu_channels','spu_drain','spu_lockstep','spu_coherency','spu_workload',
           'spurs_policy','spurs_job','spu_tsp_weak','spu_vm_pagemap',
           'spurs_policy_blob_weak','spu_interp']
    subprocess.run([os.environ.get('CC','cc'),'-std=gnu17','-O1','-UNDEBUG',
        '-ffunction-sections','-fdata-sections',
        '-Wl,-dead_strip' if platform.system()=='Darwin' else '-Wl,--gc-sections',
        '-I'+str(r/'include'),'-I'+str(r/'runtime/spu'),'-I'+str(r/'runtime/platform'),
        str(r/'tests/test_spurs_api_limits.c'),
        *[str(r/'runtime/spu'/f'{u}.c') for u in units],
        str(r/'runtime/platform/win32_compat.c'),'-pthread','-lm','-o',str(out)],check=True)
    env = os.environ.copy()
    env.pop('SPURS_LANES', None)
    subprocess.run([str(out)],check=True,timeout=15,env=env)
    cases = [
        (None, 5, 5), ('', 5, 5), ('6', 5, 6), ('1', 5, 1),
        ('06', 2, 6), ('4', 6, 4), ('0', 5, 5), ('7', 5, 5),
        ('x', 5, 5), ('-1', 5, 5), ('+6', 5, 5), ('6 ', 5, 5),
        ('4294967297', 5, 5), ('99999999999999999999', 5, 5),
        ('6', 1, 1), ('4', 1, 1), ('1', 1, 1), ('', 1, 1),
    ]
    for setting, requested, expected in cases:
        if setting is None:
            env.pop('SPURS_LANES', None)
        else:
            env['SPURS_LANES'] = setting
        subprocess.run([str(out), str(requested), str(expected)],
                       check=True, timeout=15, env=env)
