#!/usr/bin/env python3
"""Execute real Task2 HLE/async dispatch/coherence on Windows and POSIX."""
import os
import argparse
from pathlib import Path
import platform
import subprocess
import tempfile
import re
from msvc_env import environ

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--negative-control', choices=['wake', 'identity', 'retirement', 'owner'])
parser.add_argument('--sanitize', action='store_true', help='POSIX ASan/UBSan behavior run')
args = parser.parse_args()
sources = ['tests/test_spurs_task2.c', 'libs/spurs/spurs_taskset.c',
           'libs/spurs/spurs_pm.c', 'runtime/spu/spu_workload.c',
           'runtime/spu/spu_coherency.c', 'runtime/syscalls/sys_event.c']
with tempfile.TemporaryDirectory(prefix='spurs-task2-') as tmp:
    temp = Path(tmp)
    binary = temp / ('test.exe' if os.name == 'nt' else 'test')
    includes = [root / 'include', root / 'runtime', root / 'runtime/spu']
    units = [root / p for p in sources]
    # Real interrupt-mailbox delivery, without unrelated LV2 syscall registration.
    delivery = (root / 'runtime/syscalls/lv2_register.c').read_text(encoding='utf-8')
    start = delivery.index('/* User-event ports are independent')
    end = delivery.index('static int64_t sys_spu_thread_group_disconnect_event_handler', start)
    delivery = delivery[start:end]
    start = delivery.index('static int64_t sys_spu_thread_group_connect_event_all_threads_handler')
    end = delivery.index('/* The interrupt mailbox', start)
    (temp / 'task2_delivery_under_test.inc').write_text(delivery[:start] + delivery[end:])
    includes.append(temp)
    # Faults affect allocation/submission boundaries only. The production
    # transaction, loader, worker, exit publication and cleanup stay unchanged.
    workload = units[3].read_text()
    workload = workload.replace('#include "spu_workload.h"',
        'extern int task2_test_fail(int);\n#include "spu_workload.h"', 1)
    workload = workload.replace('spu_async_job* j = calloc(1, sizeof(*j));',
        'spu_async_job* j = task2_test_fail(1) ? NULL : calloc(1, sizeof(*j));')
    workload = workload.replace('uint8_t* ls = j ? calloc(1, SPU_LS_SIZE) : NULL;',
        'uint8_t* ls = j && !task2_test_fail(2) ? calloc(1, SPU_LS_SIZE) : NULL;')
    workload = workload.replace('if (spu_async_submit(j)) {',
        'if (!task2_test_fail(3) && spu_async_submit(j)) {')
    workload = workload.replace('if (!spu_elf_load_to_ls(image, size, ls, &entry)) rc = -3;',
        'if (task2_test_fail(4) || !spu_elf_load_to_ls(image, size, ls, &entry)) rc = -3;')
    workload = re.sub(r'#include "([^"\n]+)"', lambda m:
        '#include "'+(units[3].parent/m[1]).resolve().as_posix()+'"'
        if (units[3].parent/m[1]).is_file() else m[0], workload)
    if args.negative_control == 'retirement':
        target = 'if (state == 2 || state == 3) j->guest_completed = 1;'
        assert workload.count(target) == 1
        workload = workload.replace(target, 'if (state == 2 || state == 3) j->guest_completed = 0;')
    if args.negative_control == 'owner':
        target = 'j->spurs_ea = spu_taskset_owner(ea);'
        assert workload.count(target) == 1
        workload = workload.replace(target, 'j->spurs_ea = 0;')
    units[3] = temp / 'workload.c'
    units[3].write_text(workload)
    if args.negative_control in ('wake', 'identity'):
        # Mutate only a disposable compilation unit, never the working tree.
        cell = root / 'libs/spurs/cellSpurs.c'
        text = cell.read_text()
        if args.negative_control == 'wake':
            assert text.count('wait->notified = 1;') == 2
            text = text.replace('wait->notified = 1;', 'wait->notified = 0;')
        else:
            target = '(u32)context_ea, ea, slot);'
            assert text.count(target) == 1
            text = text.replace(target, '(u32)context_ea, g_ydkj_real_taskset_ea, g_ydkj_real_taskid);')
        def absolute_includes(source, parent):
            def replace(match):
                name = match[1]
                path = parent / name
                return '#include "' + path.resolve().as_posix() + '"' if path.is_file() else match[0]
            return re.sub(r'#include "([^"\n]+)"', replace, source)
        text = absolute_includes(text, cell.parent)
        fixture = units[0]
        source = fixture.read_text().replace('#include "../libs/spurs/cellSpurs.c"', text)
        source = absolute_includes(source, fixture.parent)
        units[0] = temp / 'negative.c'
        units[0].write_text(source)
    if os.name == 'nt':
        command = [os.environ.get('CC', 'clang-cl'), '/nologo', '/W0', '/O1',
                   '/UNDEBUG', '/Gy', '/Gw', '-fuse-ld=lld', '/D_CRT_SECURE_NO_WARNINGS',
                   *['/I' + str(p) for p in includes],
                   *map(str, units), '/Fe:' + str(binary),
                   '/link', '/OPT:REF']
    else:
        command = [os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG',
                   '-ffunction-sections', '-fdata-sections',
                   *['-I' + str(p) for p in includes],
                   *map(str, units),
                   str(root / 'runtime/platform/win32_compat.c'),
                   '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections',
                   '-pthread', '-lm', '-o', str(binary)]
    if args.sanitize:
        assert os.name != 'nt', 'sanitizer mode requires POSIX'
        command += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    if not args.negative_control:
        subprocess.run(command, cwd=temp, env=environ(), check=True)
        subprocess.run([str(binary)], cwd=temp, env=environ(), check=True, timeout=15)
        print('PASS: compatibility Taskset2 footprint, exit code and disabled entry points')
    command.insert(1, '-DPS3RECOMP_SPURS_TASK2=1')
    command.insert(1, '-DPS3RECOMP_SPURS_OWNER_PORTS=1')
    subprocess.run(command, cwd=temp, env=environ(), check=True)
    if args.negative_control:
        try:
            result = subprocess.run([str(binary)], cwd=temp, env=environ(),
                                    capture_output=True, timeout=10 if args.negative_control == 'retirement' else 3)
        except subprocess.TimeoutExpired:
            assert args.negative_control == 'wake', 'identity control must fail at the dispatch assertion'
            print('PASS: negative control removed wake latch and deterministic Join stalled')
        else:
            assert result.returncode != 0
            if args.negative_control == 'identity':
                assert b'taskset == 0x1000 || taskset == 0x4000' in result.stderr
                print('PASS: negative control restored global handoff and explicit-identity assertion failed')
            elif args.negative_control == 'owner':
                assert b'ctx->spurs_ea ==' in result.stderr
                print('PASS: negative control omitted Task2 owner capture and context-owner assertion failed')
            else:
                assert args.negative_control == 'retirement'
                assert b'vm_read32(0x9300)==0x87654321u' in result.stderr
                print('PASS: negative control removed guest completion tracking and exit-code assertion failed')
    else:
        subprocess.run([str(binary)], cwd=temp, env=environ(), check=True, timeout=60)
