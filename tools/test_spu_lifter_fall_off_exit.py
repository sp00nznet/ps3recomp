#!/usr/bin/env python3
"""A function that falls off its lifted range must exit to the dispatcher.

The fixture is a small image: the entry branches with `brz $r80` to a block B
(`ai $r3,$r3,0x100`, `il $r19,0`) whose closing `br` sits one word past a
--code-end. Before the fix, B's lifted function ended with no exit: it returned
with ctx->pc still at B's own start and the dispatch loop ran B again, for
ever. Now it sets ctx->pc to the cut address and leaves through
spu_indirect_branch, and the lifter prints one warning line for it.

Usage:
    python3 tools/test_spu_lifter_fall_off_exit.py
"""

import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS))

from wrap_spu_elf import wrap  # noqa: E402


def ri16(op9, rt, imm):
    return (op9 << 23) | ((imm & 0xFFFF) << 7) | rt


def ai(rt, ra, imm):
    return (0x1C << 24) | ((imm & 0x3FF) << 14) | (ra << 7) | rt


BASE = 0x100
LNOP = 0x00200000
CODE = [
    ai(3, 3, 1),                          # 0x100
    ri16(0x040, 80, (0x120 - 0x104) >> 2),  # 0x104 brz $r80, 0x120 (B)
    ai(3, 3, 0x10),                       # 0x108
    (0x1A8 << 21),                        # 0x10C bi $r0
    LNOP, LNOP, LNOP, LNOP,               # 0x110..0x11C
    ai(3, 3, 0x100),                      # 0x120 B
    ri16(0x081, 19, 0),                   # 0x124 il $r19, 0
    ri16(0x064, 0, (0x108 - 0x128) >> 2),   # 0x128 br 0x108 (cut by --code-end 0x128)
    LNOP,                                 # 0x12C
]
EXIT = "{ ctx->pc = 0x128; g_spu_trampoline_fn = spu_indirect_branch; return; }"


def lift(tmp, code_end):
    elf = Path(tmp) / "fixture.elf"
    elf.write_bytes(wrap(b"".join(struct.pack(">I", w) for w in CODE), base=BASE, entry=BASE))
    out = Path(tmp) / ("out_%x" % code_end)
    r = subprocess.run([sys.executable, str(TOOLS / "spu_lifter.py"), "--auto-functions", str(elf),
                        "--base", hex(BASE), "--symbol-prefix", "fx_", "-o", str(out),
                        "--code-end", hex(code_end)], capture_output=True, text=True)
    if r.returncode:
        raise AssertionError(r.stderr)
    return (out / "spu_recomp.c").read_text(), r.stderr


class FallOffExit(unittest.TestCase):
    def test_cut_block_exits_to_dispatcher(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, err = lift(tmp, 0x128)
        body = src.split("fx_spu_func_00000120(spu_context* ctx) {", 1)[1].split("\n}\n", 1)[0]
        self.assertTrue(body.rstrip().endswith(EXIT), body)
        warnings = [l for l in err.splitlines() if l.startswith("[spu_lifter] warning:")]
        self.assertEqual(len(warnings), 1, err)
        self.assertIn("function 0x120 falls off its lifted range at 0x128", warnings[0])

    def test_range_past_the_branch_has_no_exit(self):
        with tempfile.TemporaryDirectory() as tmp:
            src, err = lift(tmp, 0x130)
        self.assertNotIn("g_spu_trampoline_fn = spu_indirect_branch; return; }\n}", src.split("fx_spu_func_00000120", 2)[-1])
        self.assertNotIn("[spu_lifter] warning:", err)


if __name__ == "__main__":
    unittest.main()
