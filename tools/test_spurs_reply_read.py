#!/usr/bin/env python3
"""Run the mailbox regression with the SPURS stack fixture's runtime units."""
import os
from pathlib import Path
import subprocess
import tempfile
from msvc_env import environ

root = Path(__file__).resolve().parents[1]
env = {k: v for k, v in environ().items() if not k.startswith('SPURS_')}
units = ['spu_drain', 'spu_lockstep', 'spu_coherency', 'spu_workload',
         'spurs_policy', 'spurs_job', 'spu_tsp_weak', 'spu_vm_pagemap',
         'spurs_policy_blob_weak', 'spu_interp']
sources = [root / 'tests/test_spurs_reply_read.c',
           *(root / 'runtime/spu' / (u + '.c') for u in units),
           root / 'runtime/platform/win32_compat.c']
includes = [root / p for p in ('include', 'runtime/spu', 'runtime/platform')]
with tempfile.TemporaryDirectory(prefix='spurs-reply-') as tmp:
    out = Path(tmp) / ('runner.exe' if os.name == 'nt' else 'runner')
    if os.name == 'nt':
        cmd = [os.environ.get('CC', 'clang-cl'), '/nologo', '/W0', '/O1', '/UNDEBUG',
               '/std:c17', '/D_CRT_SECURE_NO_WARNINGS', '-msse4.1',
               *('/I' + str(i) for i in includes), *sources, '/Fe:' + str(out)]
    else:
        cmd = [os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG',
               *('-I' + str(i) for i in includes), *sources, '-pthread', '-lm', '-o', out]
    subprocess.run(cmd, cwd=tmp, env=env, check=True)
    subprocess.run([out], cwd=tmp, env=env, check=True, timeout=30)
