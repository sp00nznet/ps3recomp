#!/usr/bin/env python3
"""ppu_vperm() as the lifter emits it, with and without SSSE3, against the
architecture's definition: byte i of the result is byte (vC[i] & 0x1F) of vA:vB."""
import os
from pathlib import Path
import platform
import re
import subprocess
import tempfile

from ppu_lifter import SOURCE_PREAMBLE

helper = re.search(r"#ifdef __SSSE3__\n#include <tmmintrin.h>.*?\n}\n", SOURCE_PREAMBLE, re.S).group(0)
TEST = """#include <stdint.h>
#include <stdio.h>
#include <string.h>
""" + helper + """
static uint32_t rnd(void) { static uint32_t s = 1; s ^= s << 13; s ^= s >> 17; return s ^= s << 5; }
int main(void)
{
    for (int n = 0; n < 1000000; n++) {
        uint8_t v[4][16], want[16];
        for (int i = 0; i < 64; i++) v[i / 16][i % 16] = (uint8_t)(rnd() >> 11);
        /* d is a register of its own, or the same one as a, b or c */
        const int d = n & 3;
        for (int i = 0; i < 16; i++) {
            const int s = v[2][i] & 0x1F;
            want[i] = s < 16 ? v[0][s] : v[1][s - 16];
        }
        ppu_vperm(v[d], v[0], v[1], v[2]);
        if (memcmp(v[d], want, 16)) { printf("case %d differs\\n", n); return 1; }
    }
    return 0;
}
"""
if os.name == "nt":
    print("SKIP: needs a cc command line")
    raise SystemExit(0)
builds = [[]] + ([["-mssse3"]] if platform.machine() in ("x86_64", "AMD64") else [])
with tempfile.TemporaryDirectory(prefix="ppu-vperm-") as tmp:
    source, binary = Path(tmp) / "t.c", Path(tmp) / "t"
    source.write_text(TEST)
    for flags in builds:
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-O2", *flags, str(source), "-o", str(binary)], check=True)
        out = subprocess.run([str(binary)], capture_output=True, text=True)
        if out.returncode:
            raise SystemExit("vperm " + " ".join(flags) + ": " + out.stdout)
print("vperm matches its definition,", "with and without SSSE3" if len(builds) == 2 else "portable build")
