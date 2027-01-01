#!/usr/bin/env python3
"""Lifted vector, byte-reversed and dcbz stores respect SPU reservations.

On a 128-byte line an SPU has reserved, each takes the lock-line lock and raises
the lost-reservation event once, as the ordinary stores do; on any other line it
does neither. Real lifter output and the real runtime/ppu/ppu_loader.cpp.
"""
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

V = bytes(range(0xA0, 0xB0))                       # v4
R = bytes.fromhex('1122334455667788')[::-1]        # r4, byte-reversed
# name, extended opcode, EA inside the line, where the bytes land, the bytes
CASES = [
    ('stwbrx', 662, 0x24, 0x24, R[:4]),
    ('sthbrx', 918, 0x22, 0x22, R[:2]),
    ('stdbrx', 660, 0x28, 0x28, R),
    ('stvebx', 135, 0x25, 0x25, V[5:6]),
    ('stvehx', 167, 0x25, 0x24, V[4:6]),
    ('stvewx', 199, 0x25, 0x24, V[4:8]),
    ('stvx', 231, 0x25, 0x20, V),
    ('stvxl', 487, 0x25, 0x20, V),
    ('stvlx', 647, 0x25, 0x25, V[:11]),
    ('stvlxl', 903, 0x25, 0x25, V[:11]),
    ('stvrx', 679, 0x25, 0x20, V[11:]),
    ('stvrxl', 935, 0x25, 0x20, V[11:]),
    ('stvrx, aligned: stores nothing', 679, 0x20, 0x20, b''),
    ('dcbz', 1014, 0x25, 0x00, bytes(128)),
]

TEST = r'''
#include "ppu_recomp.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
#include "win32_compat.h"
static int held, notes; static uint32_t noted;
extern "C" {
uint8_t* vm_base;
void ps3_stdio_init(void) {}
uint32_t ppu_hle_inject_base = 0x20000000;
int spu_coh_is_reserved(uint32_t) { std::abort(); }
void spu_lockline_lock(void) { ++held; }
void spu_lockline_unlock(void) { --held; }
void spu_coh_notify_write(uint32_t ea) { if (held != 1) std::abort(); ++notes; noted = ea; }
int spu_raw_reg_load(uint32_t, uint32_t*) { std::abort(); }
void spu_raw_reg_store(uint32_t, uint32_t, unsigned) { std::abort(); }
void cellGcm_ref_on_poll(void) { std::abort(); }
void cellGcm_put_on_store(void) { std::abort(); }
uint32_t g_gcm_consumer_put_wake_ea = 0;
void cellGcm_fifo_kick_notify(void) { std::abort(); }
void sys_memory_set_image_query(uint64_t (*)(uint64_t, uint64_t)) {}
HANDLE CreateThread(void*, SIZE_T, PS3_THREAD_FN, LPVOID, DWORD, DWORD*) { std::abort(); }
BOOL CloseHandle(HANDLE) { std::abort(); }
DWORD GetFileAttributesA(const char*) { std::abort(); }
}
struct Case { const char* name; void (*fn)(ppu_context*); uint32_t ea, at, n; uint8_t want[128]; };
static const Case cases[] = {
@CASES@
};
int main()
{
    const uint32_t size = 0x200000, line[2] = {0x100000, 0x100080};   // the second is reserved
    vm_base = (uint8_t*)mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (vm_base == MAP_FAILED) { std::perror("mmap"); return 1; }
    static unsigned char bits[size >> 10];
    bits[(line[1] >> 7) >> 3] |= 1u << ((line[1] >> 7) & 7);
    g_spu_coh_bits = bits;
    int bad = 0;
    for (const Case& c : cases) for (int resv = 0; resv < 2; resv++) {
        uint8_t want[384]; std::memset(want, 0xCC, sizeof want);
        std::memcpy(want + 128 + c.at, c.want, c.n);
        std::memset(vm_base + line[resv] - 128, 0xCC, sizeof want);
        ppu_context ctx; std::memset(&ctx, 0, sizeof ctx);
        ctx.gpr[3] = line[resv] + c.ea; ctx.gpr[4] = 0x1122334455667788ull;
        for (int i = 0; i < 16; i++) ctx.vr[4].b[i] = (uint8_t)(0xA0 + i);
        notes = 0; noted = 0;
        c.fn(&ctx);
        const bool mem = !std::memcmp(vm_base + line[resv] - 128, want, sizeof want);
        const bool told = resv && c.n ? notes == 1 && (noted & ~127u) == line[resv] : notes == 0;
        if (!mem || !told || held) {
            std::printf("FAIL %s, %s line: %s, %d notifications\n", c.name, resv ? "reserved" : "plain",
                        mem ? "right bytes" : "wrong bytes", notes);
            bad = 1;
        }
    }
    return bad;
}
'''


def main():
    if os.name == 'nt':
        print('SKIP: fixture uses POSIX mmap')
        return
    code, rows = b'', []
    for i, (name, xo, ea, at, want) in enumerate(CASES):
        rs = 0 if name == 'dcbz' else 4
        code += (31 << 26 | rs << 21 | 3 << 11 | xo << 1).to_bytes(4, 'big') + bytes.fromhex('4e800020')
        rows.append('    {"%s", func_%08X, 0x%X, 0x%X, %d, {%s}},' % (
            name, 0x10000 + 8 * i, ea, at, len(want), ','.join(map(str, want)) or '0'))
    with tempfile.TemporaryDirectory(prefix='ppu-line-stores-') as tmp:
        tmp = Path(tmp)
        (tmp / 'code.bin').write_bytes(code)
        (tmp / 'functions.json').write_text(json.dumps(
            [{'start': hex(a), 'end': hex(a + 8)} for a in range(0x10000, 0x10000 + len(code), 8)]))
        (tmp / 'test.cpp').write_text(TEST.replace('@CASES@', '\n'.join(rows)))
        out = tmp / 'lift'
        subprocess.run([sys.executable, str(ROOT / 'tools/ppu_lifter.py'), str(tmp / 'code.bin'), '--raw',
                        '--base', '0x10000', '--functions', str(tmp / 'functions.json'), '--jobs', '1',
                        '--single-file', '--output', str(out)],
                       check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        linker = ['-Wl,-dead_strip'] if sys.platform == 'darwin' else ['-Wl,--gc-sections', '-ldl']
        subprocess.run([os.environ.get('CXX', 'c++'), '-O1', '-w', '-ffunction-sections', '-fdata-sections', '-pthread',
                        '-std=c++17', '-I' + str(out), '-I' + str(ROOT / 'include'),
                        '-I' + str(ROOT / 'runtime/ppu'), '-I' + str(ROOT / 'runtime/platform'),
                        '-x', 'c++', str(out / 'ppu_recomp.c'), str(ROOT / 'runtime/ppu/ppu_loader.cpp'),
                        str(tmp / 'test.cpp'), *linker, '-o', str(tmp / 'test')], check=True)
        env = {k: v for k, v in os.environ.items() if not k.startswith(('PPU_', 'PS3_', 'PS3RECOMP_', 'SPU_'))}
        r = subprocess.run([str(tmp / 'test')], env=env, capture_output=True, text=True, timeout=30)
        print(r.stdout, end='')
        if r.returncode:
            raise SystemExit('FAIL: line stores and SPU reservations\n' + r.stderr[-2000:])
    print('PASS: %d store forms on a plain and a reserved line' % len(CASES))


if __name__ == '__main__':
    main()
