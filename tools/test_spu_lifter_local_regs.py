#!/usr/bin/env python3
"""--local-regs must not change what lifted code does. Random programs (loops, jumps into the middle
of loops, computed jumps, calls, channel operations) are lifted chunk by chunk, with --local-regs,
and with --merge-chunks --local-regs; the registers must agree at every channel operation and at
the end, and so must the local store."""
import os
import platform
import random
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
RUNTIME = TOOLS.parent / 'runtime' / 'spu'
sys.path.insert(0, str(TOOLS))

from spu_disasm import disassemble_spu  # noqa: E402
from spu_lifter import SPULifter, constant_chunk_starts, localize_registers, merge_chunk_groups  # noqa: E402
from test_spu_lifter_merge_chunks import ri10, ri16, rr  # noqa: E402

FUEL, BASE, LINK = 127, 126, 0
JUMP = (10, 11)                         # registers that hold the address of a block


def program(rng):
    """Blocks of a few operations, each ending in a random transfer. Every jump back burns fuel."""
    reg = lambda: rng.randint(3, 9)
    n = rng.randint(6, 14)
    code, fix, start = [ri16(0x081, rng.randint(5, 60), FUEL), ri16(0x081, 0x4000, BASE)], [], []

    def branch(op9, rt, block):
        fix.append((len(code), op9, rt, block))
        code.append(0)

    def address(block, rt):             # as a constant, or computed (off != 0): not in the image
        off = rng.choice([0, 0, 0, 4])
        fix.append((len(code), 'ila', rt, block, off))
        code.extend([0, ri10(0x1C, off, rt, rt)])

    for rt in JUMP * 4:                 # both: an unset one leads to the start, which refuels
        address(rng.randint(1, n), rt)
    for b in range(n):
        start.append(len(code))
        for _ in range(rng.randint(1, 5)):
            code.append(rng.choice([
                lambda: ri10(0x1C, rng.randint(-512, 511), reg(), reg()),       # ai
                lambda: rr(0x0C0, reg(), reg(), reg()),                         # a
                lambda: rr(0x040, reg(), reg(), reg()),                         # sf
                lambda: rr(0x241, reg(), reg(), reg()),                         # xor
                lambda: ri10(0x7C, rng.randint(-4, 4), reg(), reg()),           # ceqi
                lambda: ri10(0x24, rng.randint(0, 7), BASE, reg()),             # stqd
                lambda: ri10(0x34, rng.randint(0, 7), BASE, reg())])())         # lqd
        if rng.randrange(3) == 0:
            address(rng.randint(0, n), rng.choice(JUMP))
        kind = rng.randrange(10)
        target = rng.randint(0, n)          # n: the return at the end
        if kind == 0:
            code.append(rr(0x10D, 0, 22, reg()))                                # wrch
        elif kind == 1:
            code.append(rr(0x00D, 0, 24, reg()))                                # rdch
        elif kind == 2:
            branch(0x066, LINK, n + 1)                                          # brsl to the leaf
        elif kind < 7:
            if target <= b:
                code.append(ri10(0x1C, -1, FUEL, FUEL))
                branch(0x040, FUEL, n)                                          # out of fuel: leave
            if kind < 6:
                branch(rng.choice([0x040, 0x042, 0x044, 0x046]), reg(), target)  # brz brnz brhz brhnz
            else:
                branch(0x064, 0, target)                                        # br
        elif kind > 7:
            code.append(ri10(0x1C, -1, FUEL, FUEL))
            branch(0x040, FUEL, n)
            code.append(rr(0x1A8, 0, rng.choice(JUMP), 0) if kind == 8 else    # bi, biz binz bihz bihnz
                        rr(rng.choice([0x128, 0x129, 0x12A, 0x12B]), 0, rng.choice(JUMP), reg()))
    start.append(len(code))
    code += [ri16(0x081, -4, LINK), rr(0x1A8, 0, LINK, 0)]                      # bi $0, to no code
    start.append(len(code))
    code += [ri10(0x1C, 3, 3, 4), rr(0x0C0, 4, 5, 5), rr(0x1A8, 0, LINK, 0)]    # the leaf
    for at, op9, rt, block, *off in fix:
        code[at] = (0x21 << 25 | (4 * start[block] - off[0]) << 7 | rt if op9 == 'ila' else
                    ri16(op9, start[block] - at, rt))
    return code, [4 * s for s in start]


def lift(code, starts, name, local, merge):
    data = b''.join(struct.pack('>I', w) for w in code)
    insns = disassemble_spu(data, 0)
    end = 4 * len(code)
    lifter = SPULifter(prefix=name)
    lifter.local_regs = local
    cuts = sorted({0, *starts, end})
    bounds = list(zip(cuts, cuts[1:]))
    lifter.func_starts = {s for s, _ in bounds}
    groups = merge_chunk_groups(insns, bounds, 4096, entry_points={0}) if merge else {}
    if merge:
        lifter.jump_targets = constant_chunk_starts(insns, data, lifter.func_starts)
    for s, e in bounds:
        lifter.lift_function(insns, s, groups.get(s, e))
    return lifter


DRIVER = r'''
#define CHUNKS 512
#include "spu_context.h"
#include <stdio.h>
#include <string.h>
SPU_THREAD_LOCAL void (*g_spu_trampoline_fn)(spu_context*);
volatile int g_spu_direct = 1;
int g_spu_ls_watch_n = 0;
uint8_t g_spu_stack_reset_hint[1024];
static int returned;
static void (*const *table)(spu_context*);      /* the program's chunks by address / 4 */
static uint64_t h;
static void mix(const void* p, size_t n) { for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t*)p)[i]) * 1099511628211ull; }
void spu_ls_watch_slow(uint32_t a, int w, const uint8_t* p, uint32_t pc, uint32_t lr) { (void)a; (void)w; (void)p; (void)pc; (void)lr; }
void spu_register_function(uint32_t addr, void (*fn)(spu_context*)) { (void)addr; (void)fn; }
void spu_indirect_branch(spu_context* ctx) {
    const uint32_t pc = ctx->pc & SPU_LS_MASK;
    if (pc < 4 * CHUNKS && table[pc / 4]) g_spu_trampoline_fn = table[pc / 4];
    else returned = 1;
}
void spu_img_restore(spu_context* ctx, int32_t image) { ctx->image_id = image; }
void spu_drain_call(spu_context* ctx, uint32_t ret) {
    (void)ret;
    while (g_spu_trampoline_fn) { void (*fn)(spu_context*) = g_spu_trampoline_fn; g_spu_trampoline_fn = 0; fn(ctx); }
}
void spu_wrch(spu_context* ctx, uint32_t ch, u128 v) { mix(&ch, 4); mix(&v, 16); mix(ctx->gpr, sizeof ctx->gpr); ctx->gpr[6]._u32[1] ^= 5; }
u128 spu_rdch(spu_context* ctx, uint32_t ch) { u128 v; mix(&ch, 4); mix(ctx->gpr, sizeof ctx->gpr); memset(&v, 0, 16); v._u32[0] = (uint32_t)h & 3; return v; }
static spu_context c;
static uint8_t ls[SPU_LS_SIZE];
static void run(void (*const *t)(spu_context*)) {
    memset(&c, 0, sizeof c); memset(ls, 0, sizeof ls);
    c.ls = ls; c.steps = 1; returned = 0; h = 1469598103934665603ull;
    /* every third register: words that differ from 0 in the high half only, for brhz and brz */
    for (int r = 0; r < 128; r++) for (int k = 0; k < 4; k++) c.gpr[r]._u32[k] = (uint32_t)(r * 7 + k) % 5 << (r % 3 ? 0 : 16);
    table = t; g_spu_trampoline_fn = t[0];
    while (g_spu_trampoline_fn && !returned) { void (*fn)(spu_context*) = g_spu_trampoline_fn; g_spu_trampoline_fn = 0; fn(&c); }
    mix(c.gpr, sizeof c.gpr); mix(ls, sizeof ls);
    printf("%llx ", (unsigned long long)h);
}
'''

# the shape: loaded where the loop is entered, stored back where it is left, nothing else touched
body = localize_registers('''    if (ctx->gpr[9]._u32[0] == 0) goto loc_00000020;
loc_00000010:
    ctx->gpr[3] = spu_ai(ctx->gpr[3], 1);
    if (ctx->gpr[3]._u32[0] == 7) goto loc_00000040;
loc_00000020:
    if (ctx->gpr[6]._u32[0] != 0) goto loc_00000010;
    spu_wrch(ctx, MFC_Cmd, ctx->gpr[3]);
loc_00000040:
    SPU_RET(ctx);'''.split('\n'))
assert body == '''    u128 r3, r6;
    if (ctx->gpr[9]._u32[0] == 0) goto loc_00000020;
loc_00000010:
    r3 = ctx->gpr[3]; r6 = ctx->gpr[6];
loc_00000010_in:
    r3 = spu_ai(r3, 1);
    if (spu_w0(r3) == 7) { ctx->gpr[3] = r3; goto loc_00000040; }
    goto loc_00000020_in;
loc_00000020:
    r3 = ctx->gpr[3]; r6 = ctx->gpr[6];
loc_00000020_in:
    if (spu_w0(r6) != 0) goto loc_00000010_in;
    ctx->gpr[3] = r3;
    spu_wrch(ctx, MFC_Cmd, ctx->gpr[3]);
loc_00000040:
    SPU_RET(ctx);'''.split('\n'), '\n'.join(body)

cc = shutil.which('clang') or shutil.which('cc')
if not cc:
    assert not os.environ.get('CI'), 'a C compiler is required in CI'
    print('SKIP: no C compiler')
    sys.exit()
rng = random.Random(int(sys.argv[1]) if len(sys.argv) > 1 else 1)
N = 60
source, calls, localized, jumps = ['#include "spu_helpers.h"\n'], [], 0, 0
for i in range(N):
    code, starts = program(rng)
    for v, (local, merge) in enumerate(((False, False), (True, False), (True, True))):
        name = f'p{i}v{v}_'
        lifter = lift(code, starts, name, local, merge)
        source += [f'void {f.name}(spu_context* ctx);\n' for f in lifter.functions]
        for f in lifter.functions:
            source.append(f'void {f.name}(spu_context* ctx) {{\n' + '\n'.join(f.body_lines) + '\n}\n')
            localized += '_in:' in '\n'.join(f.body_lines)
            jumps += sum(line.startswith('    case ') for line in f.body_lines)
        source.append(f'static void (*const {name}table[CHUNKS])(spu_context*) = {{ ' +
                      ', '.join(f'[{f.start_addr // 4}] = {f.name}' for f in lifter.functions) + ' };\n')
        calls.append(f'run({name}table);' + (' printf("\\n");' if v == 2 else ''))
assert localized > N // 2, localized                # the programs do have loops to work on
assert jumps > N, jumps                             # and computed jumps that can stay inside a function
with tempfile.TemporaryDirectory() as tmp:
    c, exe = Path(tmp) / 'p.c', Path(tmp) / 'p.exe'
    c.write_text(DRIVER + ''.join(source) + 'int main(void) {\n' + '\n'.join(calls) + '\nreturn 0; }\n')
    subprocess.run([cc, '-O1', '-w', '-I', str(RUNTIME), '-o', str(exe), str(c),
                    *(['-msse4.1'] if platform.machine().lower() in ('x86_64', 'amd64') else []),
                    *([] if sys.platform == 'win32' else ['-lm'])], check=True)
    rows = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=60).stdout.splitlines()
assert len(rows) == N and len(set(rows)) > N // 2, rows
bad = [i for i, row in enumerate(rows) if len(set(row.split())) != 1]
assert not bad, f'programs {bad} behave differently'
print(f'spu_lifter_local_regs: PASS ({N} programs, {localized} functions with localized loops, '
      f'{jumps} computed jump targets inside merged functions)')
