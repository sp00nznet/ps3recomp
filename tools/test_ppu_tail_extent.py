#!/usr/bin/env python3
"""A mid-function tail entry stops where control flow does (ppu_lifter._tail_end).

Hand-assembled words, no SDK and no ELF. Each case puts an entry inside a larger
function and checks how far the generated func_<entry> runs: a linker-stub table
must not copy the stubs after the entry, and the tail must not be cut where a
forward branch, a bctr or a patched instruction still reaches past a `b`/`blr`.

Run: python tools/test_ppu_tail_extent.py
"""

import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import ppu_disasm                                   # noqa: E402
from ppu_lifter import PPULifter                    # noqa: E402

BASE = 0x10000
NOP, BLR, BCTR = 0x60000000, 0x4E800020, 0x4E800420
LI3 = 0x38600001                                    # li r3, 1


def b(rel, link=0):  return (18 << 26) | (rel & 0x3FFFFFC) | link
def beq(rel):        return (16 << 26) | (12 << 21) | (2 << 16) | (rel & 0xFFFC)


def tail(words, entry, patches=()):
    """Lift `words` as one function plus an entry at word `entry`; return how
    many words func_<entry> covers."""
    insns = [ppu_disasm.decode(w, BASE + 4 * i) for i, w in enumerate(words)]
    lifter = PPULifter()
    for i in patches:
        lifter.insn_patches[BASE + 4 * i] = None
    end = BASE + 4 * len(words)
    lifter.lift_function(insns, BASE, end)
    lifter.insn_patches = dict.fromkeys(lifter.insn_patches) if patches else {}
    target = BASE + 4 * entry
    span = [x for x in insns if x.addr >= target]
    return (lifter._tail_end(span, end) - target) // 4


def main():
    stub = [0xF8410028, 0x3C420003, 0x3842FF50, b(0x1000)]    # std r2; addis; addi; b
    table = [LI3, b(0x2000, 1)] + stub * 50
    cases = [
        ("linker stub stops at its b",        tail(table, 2), 4),
        ("blr ends the tail",                 tail([NOP, LI3, BLR, LI3, BLR], 1), 2),
        ("beq over a blr keeps the far side", tail([NOP, beq(12), LI3, BLR, LI3, BLR, NOP], 1), 5),
        ("b forward inside the tail is kept", tail([NOP, b(8), LI3, LI3, BLR, NOP], 1), 4),
        ("beq out of the function is no reach", tail([NOP, beq(0x400), BLR, LI3, BLR], 1), 2),
        ("a backward b ends the tail",        tail([NOP, LI3, b(-8), LI3, BLR], 1), 2),
        ("bctr keeps the full span",          tail([NOP, LI3, BCTR, LI3, BLR, LI3], 1), 5),
        ("no terminator keeps the full span", tail([NOP, LI3, LI3, LI3], 1), 3),
    ]
    bad = 0
    for name, got, want in cases:
        bad += got != want
        print(f"{'ok  ' if got == want else 'FAIL'} {name}: {got} words, want {want}")

    # End to end: 50 stubs, every one an entry, and each body stays 4 words.
    insns = [ppu_disasm.decode(w, BASE + 4 * i) for i, w in enumerate(table)]
    lifter = PPULifter()
    lifter.lift_function(insns, BASE, BASE + 4 * len(table))
    lifter.call_targets |= {BASE + 8 + 16 * i for i in range(50)}
    n = lifter.generate_mid_function_entries(insns)
    spans = {f.end_addr - f.start_addr for f in lifter.functions if f.start_addr != BASE
             and f.start_addr < BASE + 4 * len(table)}
    ok = n >= 50 and spans == {16}
    bad += not ok
    print(f"{'ok  ' if ok else 'FAIL'} stub table: {n} entries, spans {sorted(spans)}")
    print("PASS" if not bad else f"FAIL: {bad}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
