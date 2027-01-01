#!/usr/bin/env python3
"""
Scan a PPU ELF / EBOOT for embedded SPU programs and extract each one.

PS3 games carry SPU programs as ELF blobs embedded in the PPU binary's data
section (often referenced by sys_spu_image_open via spu_image structs).  An
SPU ELF is identified by:

    bytes 0..3 : 7F 45 4C 46     ELF magic
    byte  5    : 02              EI_DATA = big-endian
    bytes 18-19: 00 17           e_machine = EM_SPU (23)

ELF32 headers, tables, file extents and local-store bounds are validated before
extraction. Image size matches the runtime fingerprint extent, including every
segment, section headers and non-NOBITS section content.

SPURS jobs are embedded as raw binaries, with no ELF header. Those are found by
their own trailer (find_spurs_jobs) and written as spujob_<fingerprint>.elf, the
raw bytes as the one executable segment: build_spu_workloads.py --images
registers an image under the fingerprint of that segment too, which is the one
the runtime looks a job up by. Their names sort after the spu_ images, so the
image ids of those stay what they were.

Usage:
    python extract_spu_images.py <ppu_elf> [--output DIR]
"""

from __future__ import annotations

import argparse
import os
import struct
import sys

ELF_MAGIC = b"\x7FELF"
EM_SPU    = 23


# python -I (isolated mode) leaves the script's own directory off sys.path.
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from spu_elf import LS_SIZE, InvalidSPUELF, fnv1a64, scan_spu_candidates, validate_spu_elf
from wrap_spu_elf import wrap

JOB_INFO = b"%SPURS JOB INFO%"


def parse_spu_elf_size(buf: bytes, off: int) -> int | None:
    """Return the bounded runtime-compatible extent, or None if invalid."""
    try:
        return validate_spu_elf(buf, off)["size"]
    except InvalidSPUELF:
        return None


def find_spu_images(buf: bytes):
    """Yield (offset, size) for every valid embedded SPU ELF occurrence."""
    for offset, info, error in scan_spu_candidates(buf):
        if info is not None:
            yield offset, info["size"]


def find_spurs_jobs(buf: bytes):
    """Yield (offset, size) for every raw SPURS job binary.

    A job begins with the SPU GUID, four `ila $2`, and ends with JOB_INFO and
    two lists of (address, size) pairs, each closed by a pair of all ones. A job
    header gives the size in units of 16 bytes, so it is rounded up to that.
    Anything else after JOB_INFO means the text is a string inside a job.
    """
    mark = last = -1
    while (mark := buf.find(JOB_INFO, mark + 1)) >= 0:
        end, lists = mark + 16, 0
        while lists < 2 and end + 8 <= len(buf):
            addr, size = struct.unpack_from(">II", buf, end)
            if addr == size == 0xFFFFFFFF:
                lists += 1
            elif not 0 < size <= LS_SIZE - addr:
                break
            end += 8
        if lists < 2:
            continue
        for start in range(mark - 16, max(mark - LS_SIZE, -1), -16):
            if all(w & 0xFE00007F == 0x42000002
                   for w in struct.unpack_from(">4I", buf, start)):
                if start != last:           # one trailer a job, the first
                    yield start, (end - start + 15) & ~15
                last = start
                break


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input", help="PPU ELF / EBOOT.elf to scan")
    ap.add_argument("--output", "-o", default="spu_images",
                    help="Output directory (default: ./spu_images)")
    args = ap.parse_args()

    with open(args.input, "rb") as f:
        buf = f.read()

    os.makedirs(args.output, exist_ok=True)
    count = 0
    total_bytes = 0
    print(f"Scanning {len(buf):,} bytes of {args.input}")
    images = list(find_spu_images(buf))
    for idx, (off, size) in enumerate(images):
        out_path = os.path.join(args.output, f"spu_{idx:04d}_at_{off:08X}.elf")
        with open(out_path, "wb") as g:
            g.write(buf[off:off + size])
        print(f"  [{idx:3d}]  offset 0x{off:08X}  size {size:>8,} B  -> {out_path}")
        count += 1
        total_bytes += size

    jobs = 0
    for off, size in find_spurs_jobs(buf):
        if any(o <= off < o + n for o, n in images):
            continue                        # the code segment of an SPU ELF above
        code = buf[off:off + size]
        out_path = os.path.join(args.output, f"spujob_{fnv1a64(code):016X}.elf")
        with open(out_path, "wb") as g:
            g.write(wrap(code))
        print(f"  [job]  offset 0x{off:08X}  size {size:>8,} B  -> {out_path}")
        jobs += 1
        total_bytes += size

    if count + jobs == 0:
        print("No SPU images found.")
        return 1
    print(f"\nExtracted {count} SPU image(s) and {jobs} raw SPURS job(s), {total_bytes:,} bytes total.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
