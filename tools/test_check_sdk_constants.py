#!/usr/bin/env python3
"""check_sdk_constants.py: finds a swapped pair, follows enums, macros and casts, and leaves the rest alone."""
import os
import tempfile

from check_sdk_constants import differences

SDK = """
#define CELL_ERROR_CAST(err) ((int)(err))
#define CELL_T_ERROR_BUSY CELL_ERROR_CAST(0x80310702)   /* as the SDK writes them */
#define CELL_T_STATUS_PLAY (0)
#define CELL_T_STATUS_STOP (1)
enum { CELL_T_FIRST = 4, CELL_T_SECOND, CELL_T_THIRD, CELL_T_LAST = CELL_T_PACK(1, 2) };
#define CELL_PAD_CTRL_CROSS (1 << 6)
#define CELL_T_THEIRS 7
"""
OURS = """
#define CELL_T_ERROR_BASE 0x80310700
#define CELL_T_ERROR_BUSY (CELL_T_ERROR_BASE | 0x02)
#define CELL_T_STATUS_PLAY 1u
#define CELL_T_STATUS_STOP 0
#define CELL_T_SECOND 5
#define CELL_T_THIRD 7          // wrong: 6
#define CELL_PAD_CTRL_CROSS 0x4000
#define CELL_T_MINE 9
"""
with tempfile.TemporaryDirectory() as tmp:
    for path, text in (('sdk/ppu/include/t.h', SDK), ('repo/libs/t.h', OURS)):
        path = os.path.join(tmp, path)
        os.makedirs(os.path.dirname(path))
        with open(path, 'w') as f:
            f.write(text)
    checked, wrong = differences(os.path.join(tmp, 'sdk'), os.path.join(tmp, 'repo'))
assert checked == 5, checked
assert [w[0] for w in wrong] == ['CELL_T_STATUS_PLAY', 'CELL_T_STATUS_STOP', 'CELL_T_THIRD'], wrong
print('PASS')
