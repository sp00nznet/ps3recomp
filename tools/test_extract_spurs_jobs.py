#!/usr/bin/env python3
"""extract_spu_images.py finds the raw SPURS jobs of an executable, and what it
writes is registered under the fingerprint the runtime looks a job up by."""
import os, re, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from extract_spu_images import JOB_INFO, find_spurs_jobs
from spu_elf import fnv1a64
from wrap_spu_elf import wrap

GUID = struct.pack(">4I", *(0x42000002 | n << 7 for n in (0x111, 0x222, 0x333, 0x444)))
BI_LR = struct.pack(">I", 0x35000000)
STOP = b"\xff" * 8


def job(body, *lists):
    """A job binary: GUID, code, and the trailer with its lists of pairs."""
    raw = GUID + BI_LR + body
    raw += bytes(-len(raw) % 16) + JOB_INFO
    for pairs in lists:
        raw += b"".join(struct.pack(">II", *p) for p in pairs) + STOP
    return raw


plain = job(b"", [(0x40, 0x40)], [(0x3C, 8)])
# an odd number of pairs: the size in the job header counts whole quadwords
odd = job(b"", [(0x40, 0x60)], [(0x3C, 8), (0x44, 4)])
# looks for its own trailer, so the text is in there twice; an empty second list
twice = job(bytes(12) + JOB_INFO + bytes(16), [(0x80, 0x20)], [])
assert len(plain) % 16 == 0 and len(odd) % 16 == 8

exe, want = bytearray(b"\x7fELF" + bytes(0x7C)), []
for raw in (plain, odd, twice):
    want.append((len(exe), len(raw) + 15 & ~15))
    exe += raw + bytes(-len(raw) % 0x80)
exe += JOB_INFO + struct.pack(">II", 0x3E00, 0x50) + STOP + STOP    # a trailer with no job
exe += bytes(-len(exe) % 0x80) + b"see " + JOB_INFO                 # and just the text, at the end
assert list(find_spurs_jobs(bytes(exe))) == want, list(find_spurs_jobs(bytes(exe)))

exe += bytes(-len(exe) % 0x80) + wrap(job(b"elf ", [(0x40, 0x40)], [(0x3C, 8)]))  # a job as an ELF

with tempfile.TemporaryDirectory() as d:
    open(f"{d}/exe", "wb").write(exe)
    run = lambda tool, *a: subprocess.run([sys.executable, f"{HERE}/{tool}", *a], check=True,
                                          capture_output=True, text=True).stdout
    out = run("extract_spu_images.py", f"{d}/exe", "-o", f"{d}/spu")
    assert "1 SPU image(s) and 3 raw SPURS job(s)" in out, out
    fps = [fnv1a64(bytes(exe[o:o + n])) for o, n in want]
    assert sorted(os.listdir(f"{d}/spu"))[1:] == sorted(f"spujob_{fp:016X}.elf" for fp in fps)

    run("build_spu_workloads.py", "--images", f"{d}/spu", "--lifted", f"{d}/merged", "--out", f"{d}/m.c", "--merge-chunks")
    run("build_spu_workloads.py", "--images", f"{d}/spu", "--lifted", f"{d}/gen", "--out", f"{d}/reg.c")
    reg = open(f"{d}/reg.c").read()
    for fp in fps:
        assert re.search(rf"register_img\(0x{fp:016X}ULL, spujob_{fp:016X}_spu_func_00000000,", reg), reg
    assert "spu_begin_image(1); spu_0000_at_" in reg, reg           # the ELF keeps its image id

print("extract_spurs_jobs: PASS")
