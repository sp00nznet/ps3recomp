#!/usr/bin/env python3
"""A function that only a short vtable points at is a function start; a word that points
into the middle of one is not. A jump table is read to its end. And --return-entries
reaches the lifter under --images."""
import os, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from find_spu_functions import detect_functions
from wrap_spu_elf import wrap

LNOP, BI_LR, IL_R3 = 0x00200000, 0x35000000, 0x40800003
elf = wrap(struct.pack(">12I",
    0x33000200, IL_R3, BI_LR, LNOP,     # 00 brsl $r0, 0x10; its return address is 04
    BI_LR, LNOP,                        # 10 called; 14 padding
    IL_R3, BI_LR,                       # 18 only the table points here; 1C is inside it
    0x18, 0x1C, 0xFFFFFFFF, 0xFFFFFFFF))   # 20 the table

starts = {s for s, e in detect_functions(elf, verbose=False)[0]}
assert {0x00, 0x10, 0x18} <= starts and 0x1C not in starts, [hex(s) for s in sorted(starts)]

# ila $r4, 0x10; a switch of 60 cases, as offsets from the table; the cases, 8 bytes each
table = [0x10 + 60 * 4 + 8 * n for n in range(60)]
switch = struct.pack(">4I", 0x42000804, LNOP, BI_LR, LNOP) + struct.pack(">60I", *(c - 0x10 for c in table))
starts = {s for s, e in detect_functions(wrap(switch + struct.pack(">2I", IL_R3, BI_LR) * 60), verbose=False)[0]}
assert set(table) <= starts, [hex(c) for c in table if c not in starts]

with tempfile.TemporaryDirectory() as d:
    os.mkdir(f"{d}/spu")
    open(f"{d}/spu/job.elf", "wb").write(elf)
    for opts, resumable in (([], False), (["--return-entries", "job"], True), (["--return-entries", "ALL"], True)):
        subprocess.run([sys.executable, f"{HERE}/build_spu_workloads.py", "--images", f"{d}/spu", "--relift",
                        "--lifted", f"{d}/gen", "--out", f"{d}/reg.c", *opts], check=True, capture_output=True)
        header = open(f"{d}/gen/job/spu_recomp.h").read()
        assert ("spu_func_00000004(" in header) == resumable, (opts, header)
        assert "spu_func_00000018(" in header, header

print("find_spu_functions: PASS")
