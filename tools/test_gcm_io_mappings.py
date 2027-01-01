#!/usr/bin/env python3
"""cellGcm IO mapping table: many mappings, no leak on refusal, no slot reuse.

Builds the real populate_offset_table, clear_offset_table, find_mapping_by_io,
find_free_mapping, gcm_io_alloc, cellGcmMapMainMemory, cellGcmUnmapIoAddress,
cellGcm_syscall_iomap and the offset resolvers (pulled verbatim out of libs/video/cellGcmSys.c,
with CELL_GCM_MAX_IO_MAPPINGS from cellGcmSys.h and GCM_IO_PAGES from the .c)
against a small stub for guest memory, and checks:

0. cellGcmMapMainMemory before cellGcmInit is refused with
   CELL_GCM_ERROR_NO_IO_PAGE_TABLE, maps nothing and leaves the out-param;
1. a title mapping separate 1 MB chunks gets at least 40 distinct IO offsets
   before the first refusal (Killzone 3 maps up to 38);
2. a refused cellGcmMapMainMemory does not consume IO address space (no IO
   page changes);
3. a sys_rsx iomap after an unmap does not overwrite a live mapping;
4. once the tables have been handed to the title, a map and an unmap reach
   the guest's copy (titles index it themselves; God of War: Ascension's
   `put` came out -1 from a stale one);
5. an offset resolves without the address bits above the 512 MB IO window
   (Starhawk's decals give their index buffer's EA as its offset), while an
   unmapped one still goes to video memory.

Run: python tools/test_gcm_io_mappings.py
"""
import os
import re
import subprocess
import tempfile
from pathlib import Path

if os.name == 'nt':
    print('SKIP: fixture currently requires a POSIX C compiler')
    raise SystemExit(0)

root = Path(__file__).resolve().parents[1]
src = (root / 'libs/video/cellGcmSys.c').read_text()
hdr = (root / 'libs/video/cellGcmSys.h').read_text()


def function(signature):
    m = re.search(signature, src)
    assert m, f'{signature} not found'
    i, depth = src.index('{', m.start()) + 1, 1
    while depth:
        depth += {'{': 1, '}': -1}.get(src[i], 0)
        i += 1
    return src[m.start():i]


slots = re.search(r'^#define CELL_GCM_MAX_IO_MAPPINGS\s+(\d+)', hdr, re.M).group(1)
io_pages = re.search(r'^#define GCM_IO_PAGES\s+(\w+)', src, re.M).group(1)
parts = [function(r'static void gcm_mirror_offset_entry\(u32 ea_page, u32 io_page\)'),
         function(r'static void populate_offset_table\(u32 ea, u32 io, u32 size\)'),
         function(r'static void clear_offset_table\(u32 ea, u32 io, u32 size\)'),
         function(r'static IoMapping\* find_mapping_by_io\(u32 io\)'),
         function(r'static IoMapping\* find_free_mapping\(void\)'),
         function(r'static u32 gcm_io_alloc\(u32 size\)\n\{'),
         function(r's32 cellGcmMapMainMemory\(u32 ea, u32 size, u32\* offset\)'),
         function(r's32 cellGcmUnmapIoAddress\(u32 io\)'),
         function(r'void cellGcm_syscall_iomap\(u32 ea, u32 io, u32 size\)'),
         function(r'u32 cellGcmResolveOffset\(u32 offset\)\n\{'),
         function(r'u32 cellGcmResolveIO\(u32 offset\)\n\{'),
         function(r'u32 cellGcmResolveLocated\(int local, u32 offset\)\n\{')]

HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ps3emu/ps3types.h>
#include <ps3emu/error_codes.h>
#ifndef CELL_OK
#define CELL_OK 0
#endif
#ifndef CELL_GCM_MAX_IO_MAPPINGS
#define CELL_GCM_MAX_IO_MAPPINGS %s
#endif
#define GCM_IO_PAGES %s
typedef struct { u32 ioAddress, ioSize, localAddress; } CellGcmConfig;
static CellGcmConfig s_config = { 0x100000u, 0x200000u, 0xC0000000u };
typedef struct IoMapping { u32 ea; u32 io; u32 size; int active; } IoMapping;
static IoMapping s_io_mappings[CELL_GCM_MAX_IO_MAPPINGS];
static int s_io_mapping_count = 0;
static int s_io_mapping_hw = 0;
static unsigned char mem[0x1000];
static void vm_write32(u32 a, u32 v) { for (int i = 0; i < 4; i++) mem[a + i] = (unsigned char)(v >> (24 - 8 * i)); }
static u32 rd32(u32 a) { return (u32)mem[a] << 24 | mem[a + 1] << 16 | mem[a + 2] << 8 | mem[a + 3]; }
static int s_gcm_initialized = 0;
static u16 s_ea_address_table[65536];   /* IO page -> EA page, 0xFFFF = free */
static u16 s_io_address_table[65536];   /* EA page -> IO page */
static unsigned char s_local_offset_page[4096];
/* The guest's copy of the two tables, as cellGcmGetOffsetTable hands it out. */
#define GCM_OFFSET_TABLE_PAGES   4096u
#define GCM_OFFSET_TABLE_IO_ADDR 0x10000u
#define GCM_OFFSET_TABLE_EA_ADDR 0x20000u
static u16 guest_io[4096], guest_ea[4096];
static int s_offset_tables_published = 0;
static void vm_write16(u32 a, u16 v)
{
    if (a >= GCM_OFFSET_TABLE_EA_ADDR) guest_ea[(a - GCM_OFFSET_TABLE_EA_ADDR) / 2] = v;
    else if (a >= GCM_OFFSET_TABLE_IO_ADDR) guest_io[(a - GCM_OFFSET_TABLE_IO_ADDR) / 2] = v;
}
static int io_pages_used(void)
{
    int n = 0;
    for (u32 p = 0; p < 65536; p++) n += s_ea_address_table[p] != 0xFFFF;
    return n;
}
static u32 gcm_io_alloc(u32 size);
%s
int main(void)
{
    u32* out = (u32*)(uintptr_t)0x100;     /* guest out-param address */
    int ok = 1;
    memset(s_ea_address_table, 0xFF, sizeof s_ea_address_table);
    memset(s_io_address_table, 0xFF, sizeof s_io_address_table);

    /* 0: no IO page table before cellGcmInit. */
    vm_write32(0x100, 0xDEADBEEFu);
    s32 rc0 = cellGcmMapMainMemory(0x40000000u, 0x200000u, out);
    int pre_ok = rc0 == (s32)CELL_GCM_ERROR_NO_IO_PAGE_TABLE && io_pages_used() == 0 && s_io_mapping_count == 0
                 && rd32(0x100) == 0xDEADBEEFu;
    printf("%%s map before cellGcmInit refused: rc 0x%%08X, %%d IO pages used\n",
           pre_ok ? "ok  " : "FAIL", (u32)rc0, io_pages_used());
    ok &= pre_ok;
    s_gcm_initialized = 1;

    /* 3: map A and B, unmap A with cellGcmUnmapIoAddress, then iomap C. */
    cellGcmMapMainMemory(0x20000000u, 0x100000u, out);
    u32 io_a = rd32(0x100);
    cellGcmMapMainMemory(0x20100000u, 0x100000u, out);
    cellGcmUnmapIoAddress(io_a);
    cellGcm_syscall_iomap(0x30000000u, 0x00A00000u, 0x100000u);
    int b_kept = 0, c_found = 0;
    for (int i = 0; i < CELL_GCM_MAX_IO_MAPPINGS; i++) {
        b_kept  |= s_io_mappings[i].active && s_io_mappings[i].ea == 0x20100000u;
        c_found |= s_io_mappings[i].active && s_io_mappings[i].ea == 0x30000000u;
    }
    printf("%%s live mapping kept after unmap + iomap: %%s\n",
           b_kept && c_found ? "ok  " : "FAIL", b_kept ? (c_found ? "yes" : "new one lost") : "overwritten");
    ok &= b_kept && c_found;

    /* 5: io 0x00A00000 is EA 0x30000000 since the iomap above. */
    const u32 plain = cellGcmResolveLocated(0, 0x00A12340u), high = cellGcmResolveLocated(0, 0x40A12340u),
              none = cellGcmResolveLocated(0, 0x0F012340u), vram = cellGcmResolveLocated(1, 0x00A12340u);
    const int bits = plain == 0x30012340u && high == plain && none == 0xCF012340u && vram == 0xC0A12340u &&
                     cellGcmResolveIO(0x4F012340u) == 0;
    printf("%%s address bits above the IO window are ignored: 0x%%08X 0x%%08X, unmapped 0x%%08X, local 0x%%08X\n",
           bits ? "ok  " : "FAIL", plain, high, none, vram);
    ok &= bits;

    /* 4: the guest's copy follows a map and an unmap once handed out. */
    memset(guest_io, 0xFF, sizeof guest_io);
    memset(guest_ea, 0xFF, sizeof guest_ea);
    s_offset_tables_published = 1;
    cellGcmMapMainMemory(0x75200000u, 0x200000u, out);
    u32 io_m = rd32(0x100);
    int mapped = guest_io[0x752] == (u16)(io_m >> 20) && guest_io[0x753] == (u16)((io_m >> 20) + 1)
                 && guest_ea[io_m >> 20] == 0x752;
    cellGcmUnmapIoAddress(io_m);
    int unmapped = guest_io[0x752] == 0xFFFF && guest_ea[io_m >> 20] == 0xFFFF;
    printf("%%s guest offset tables follow map and unmap: %%s\n",
           mapped && unmapped ? "ok  " : "FAIL", mapped ? (unmapped ? "yes" : "unmap missed") : "map missed");
    ok &= mapped && unmapped;
    s_offset_tables_published = 0;

    /* 1 + 2: map 1 MB chunks until the first refusal. */
    static u32 offs[4096];
    int n = 0, distinct = 1, leaked = -1;
    for (int i = 0; i < 4096; i++) {
        int before = io_pages_used();
        if (cellGcmMapMainMemory(0x40000000u + (u32)i * 0x100000u, 0x100000u, out) != CELL_OK) {
            leaked = io_pages_used() != before;
            break;
        }
        offs[n++] = rd32(0x100);
    }
    for (int i = 0; i < n; i++)
        for (int j = 0; j < i; j++)
            if (offs[i] == offs[j]) distinct = 0;
    printf("%%s 1 MB chunks mapped before the first refusal: %%d (want >= 40, distinct offsets: %%s)\n",
           n >= 40 && distinct ? "ok  " : "FAIL", n, distinct ? "yes" : "no");
    ok &= n >= 40 && distinct;
    printf("%%s refused call leaves the IO allocator alone: %%s\n",
           leaked == 0 ? "ok  " : "FAIL", leaked < 0 ? "no refusal" : leaked ? "leaked" : "yes");
    ok &= leaked == 0;
    return ok ? 0 : 1;
}
'''

with tempfile.TemporaryDirectory(prefix='gcm-io-') as tmp:
    c = Path(tmp) / 'io.c'
    exe = Path(tmp) / 'io'
    c.write_text(HARNESS % (slots, io_pages, '\n'.join(parts)))
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-w',
                    '-I' + str(root / 'include'), str(c), '-o', str(exe)], check=True)
    r = subprocess.run([str(exe)], timeout=10, stdout=subprocess.PIPE, text=True)
    print(''.join(l for l in r.stdout.splitlines(True) if not l.startswith('[cellGcmSys]')), end='')
    print('PASS' if r.returncode == 0 else 'FAIL')
    raise SystemExit(r.returncode)
