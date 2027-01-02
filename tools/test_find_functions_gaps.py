#!/usr/bin/env python3
"""find_functions.py --fill-gaps lists the code no pass attributed to a function.

Without it that code is never lifted, and a call that lands there does nothing:
it held a quarter of You Don't Know Jack's code and both of Twisted Metal's
first boot blockers.

Run: python tools/test_find_functions_gaps.py
"""
import json
import os
import struct
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, TOOLS)
from find_functions import Function, fill_gaps  # noqa: E402
from ppu_disasm import disassemble_bytes  # noqa: E402

BASE = 0x10000
LI, BLR, NOP, MFLR, STDU, STD = 0x38600001, 0x4E800020, 0x60000000, 0x7C0802A6, 0xF821FF91, 0xF8010080
words = [LI, BLR, LI, LI, BLR, NOP, 0, 0, LI, BLR, LI, BLR]
blob = struct.pack(">%dI" % len(words), *words)
insns = disassemble_bytes(blob, BASE, True)
found = [Function(start=BASE, end=BASE + 8), Function(start=BASE + 0x20, end=BASE + 0x28)]


def spans(functions):
    return [(f.start - BASE, f.end - BASE) for f in functions]


whole = [(BASE, BASE + len(blob))]
# The code between the two and behind the last one, up to the end of the code.
assert spans(fill_gaps(found, insns, whole)) == [(0x08, 0x20), (0x28, 0x30)]
assert spans(fill_gaps(found, insns, whole, BASE + 0x28)) == [(0x08, 0x20)]
# Padding is no function, and a covered range has no gaps.
pad = [Function(start=BASE, end=BASE + 0x14), Function(start=BASE + 0x20, end=BASE + 0x30)]
assert fill_gaps(pad, insns, whole) == []
# Nor is what lies before the first function: an ELF's headers are mapped there.
assert spans(fill_gaps(found[1:], insns, whole)) == [(0x28, 0x30)]

# The option: every word of code is in the list ppu_lifter reads, none twice.
with tempfile.TemporaryDirectory() as d:
    image, out = os.path.join(d, "a.bin"), os.path.join(d, "f.json")
    # a function with a frame, then code only a pointer could reach: bctr, no blr
    code = [STDU, MFLR, STD, LI, BLR] + [LI] * 6 + [0x4E800420]
    with open(image, "wb") as f:
        f.write(struct.pack(">%dI" % len(code), *code))
    run = [sys.executable, os.path.join(TOOLS, "find_functions.py"), image, "--raw",
           "--base", hex(BASE), "--output", out]
    subprocess.run(run + ["--fill-gaps"], check=True, capture_output=True)
    got = sorted((int(x["start"], 16), int(x["end"], 16)) for x in json.load(open(out)))
    assert got[0][0] == BASE and got[-1][1] == BASE + 4 * len(code), got
    assert all(a[1] == b[0] for a, b in zip(got, got[1:])), got
    subprocess.run(run, check=True, capture_output=True)
    plain = json.load(open(out))
    assert len(plain) < len(got), "the fixture leaves no gap, so this proves nothing"
print("PASS")
