#!/usr/bin/env python3
"""Verify that gen_hle_nids.py generates PPC64 ELFv1 context wrappers for HLE
exports with by-value float/double parameters so FP arguments are read from
ctx->fpr[1..] and trailing GPR arguments skip the consumed parameter slots."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r'''
#include "ppu_context.h"
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern "C" {
void ppu_hle_init(void);
void ps3_hle_call(uint32_t nid, ppu_context* ctx);

/* Required by ppu_hle.cpp */
uint8_t* vm_base = nullptr;
uint32_t ppu_vm_size = 4096;
uint32_t g_ydkj_real_spurs_ea = 0, g_ydkj_real_taskset_ea = 0;
uint32_t prx_resolve_export(uint32_t) { return 0; }
void ps3_indirect_call(ppu_context*) {}
uint64_t ppu_guest_call(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t, uint64_t, uint64_t) { return 0; }
void ppu_prof_stamp(void*, unsigned) {}
void ppu_gcm_pump(void) {}
uint32_t ppu_prof_resolve_host(void*) { return 0; }
int ppu_prof_snapshot(int, unsigned*, unsigned*, const char**) { return 0; }
uint32_t cellGcm_flip_request_count(void) { return 0; }
void ps3_msf(const char*, ...) {}
void ppu_dump_guest_stack(ppu_context*, const char*) {}
void ppu_dump_bctrl_ring(uint32_t, const char*) {}
void ppu_guest_callstack(const char*) {}
uint32_t vm_read32(uint64_t addr) { (void)addr; return 0; }
void vm_write32(uint64_t addr, uint32_t val) { (void)addr; (void)val; }
uint64_t vm_read64(uint64_t addr) { (void)addr; return 0; }

/* Instrumented targets matching the real C signatures in cellFont.c,
 * cellMsgDialog.c, and cellResc.c. */
static void*    g_font = nullptr;
static uint32_t g_code = 0;
static void*    g_surface = nullptr;
static float    g_x = 0.0f, g_y = 0.0f;
static void*    g_metrics = nullptr;
static void*    g_image = nullptr;

int32_t cellFontRenderCharGlyphImage(void* font, uint32_t code, void* surface,
                                     float x, float y,
                                     void* metrics, void* image) {
    g_font = font; g_code = code; g_surface = surface;
    g_x = x; g_y = y; g_metrics = metrics; g_image = image;
    return 0;
}

static float g_scale_w = 0.0f, g_scale_h = 0.0f;
int32_t cellFontSetScalePixel(void* font, float w, float h) {
    g_font = font; g_scale_w = w; g_scale_h = h;
    return 0;
}

static float g_delay = -1.0f;
int32_t cellMsgDialogClose(float delayMs) {
    g_delay = delayMs;
    return 0;
}

static void*    g_resc_buf = nullptr;
static float    g_resc_ea = 0.0f;
static uint32_t g_resc_len = 0;
static int32_t  g_resc_depth = 0;
int32_t cellRescCreateInterlaceTable(void* buf, float ea, uint32_t len, int32_t depth) {
    g_resc_buf = buf; g_resc_ea = ea; g_resc_len = len; g_resc_depth = depth;
    return 0;
}
}
void vm_write64(uint64_t addr, uint64_t val) { (void)addr; (void)val; }

int main(void) {
    uint8_t mem[4096] = {0};
    vm_base = mem;
    ppu_hle_init();

    /* cellFontRenderCharGlyphImage (0x88BE4799):
     * PPC64 ELFv1: r3=font, r4=code, r5=surface, fpr1=x (consumes r6),
     * fpr2=y (consumes r7), r8=metrics, r9=image. */
    ppu_context ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.gpr[1] = 0x800;
    ctx.gpr[3] = 0x10001000u;
    ctx.gpr[4] = 0x00000041u;
    ctx.gpr[5] = 0x10002000u;
    ctx.gpr[6] = 0xDEADBEEFu; /* skipped slot for float x */
    ctx.gpr[7] = 0xCAFEBABEu; /* skipped slot for float y */
    ctx.gpr[8] = 0x10003000u;
    ctx.gpr[9] = 0x10004000u;
    ctx.fpr[1] = 12.5;
    ctx.fpr[2] = 34.25;
    ps3_hle_call(0x88BE4799u, &ctx);
    assert(ctx.gpr[3] == 0);
    assert((uintptr_t)g_font == 0x10001000u);
    assert(g_code == 0x41u);
    assert((uintptr_t)g_surface == 0x10002000u);
    assert(fabsf(g_x - 12.5f) < 1e-6f);
    assert(fabsf(g_y - 34.25f) < 1e-6f);
    assert((uintptr_t)g_metrics == 0x10003000u);
    assert((uintptr_t)g_image == 0x10004000u);

    /* cellFontSetScalePixel (0x3D16A2E5? computed NID): r3=font, fpr1=w, fpr2=h */
    memset(&ctx, 0, sizeof(ctx));
    ctx.gpr[1] = 0x800;
    ctx.gpr[3] = 0x10005000u;
    ctx.fpr[1] = 24.0;
    ctx.fpr[2] = 28.5;
    ps3_hle_call(NID_SET_SCALE_PIXEL, &ctx);
    assert(ctx.gpr[3] == 0);
    assert((uintptr_t)g_font == 0x10005000u);
    assert(fabsf(g_scale_w - 24.0f) < 1e-6f);
    assert(fabsf(g_scale_h - 28.5f) < 1e-6f);

    /* cellMsgDialogClose: fpr1=delayMs */
    memset(&ctx, 0, sizeof(ctx));
    ctx.gpr[1] = 0x800;
    ctx.fpr[1] = 150.0;
    ps3_hle_call(NID_MSG_CLOSE, &ctx);
    assert(ctx.gpr[3] == 0);
    assert(fabsf(g_delay - 150.0f) < 1e-6f);

    /* cellRescCreateInterlaceTable: r3=buf, fpr1=ea (consumes r4), r5=len, r6=depth */
    memset(&ctx, 0, sizeof(ctx));
    ctx.gpr[1] = 0x800;
    ctx.gpr[3] = 0x10006000u;
    ctx.gpr[4] = 0xBAD00000u; /* skipped slot for float ea */
    ctx.gpr[5] = 64u;
    ctx.gpr[6] = 2u;
    ctx.fpr[1] = 0.75;
    ps3_hle_call(NID_RESC_TABLE, &ctx);
    assert(ctx.gpr[3] == 0);
    assert((uintptr_t)g_resc_buf == 0x10006000u);
    assert(fabsf(g_resc_ea - 0.75f) < 1e-6f);
    assert(g_resc_len == 64u);
    assert(g_resc_depth == 2);

    puts("PASS: PPC64 ELFv1 float/double HLE ABI marshalling");
    return 0;
}
'''


def main():
    if os.name == "nt":
        print("SKIP: standalone HLE bridge regression needs a POSIX toolchain")
        return 0

    sys.path.insert(0, str(ROOT / "tools"))
    from nid_database import compute_nid

    with tempfile.TemporaryDirectory(prefix="ps3-hle-float-abi-") as d:
        tmp = Path(d)
        (tmp / "ppu_recomp.h").write_text('#include "ppu_context.h"\n')
        gen = tmp / "nids.cpp"
        subprocess.run(
            [sys.executable, str(ROOT / "tools/gen_hle_nids.py"),
             "cellFont", "cellMsgDialog", "cellResc", "--out", str(gen)],
            check=True, timeout=15,
        )
        # Keep only the 4 functions under test so unrelated stubs need no link targets.
        keep = {
            "cellFontRenderCharGlyphImage",
            "cellFontSetScalePixel",
            "cellMsgDialogClose",
            "cellRescCreateInterlaceTable",
        }
        lines = []
        skip_fn = False
        for line in gen.read_text().splitlines():
            if line.startswith("static void _hle_fp_"):
                fn_name = line.split("_hle_fp_", 1)[1].split("(", 1)[0]
                skip_fn = fn_name not in keep
            if skip_fn:
                if line == "}":
                    skip_fn = False
                continue
            if line.lstrip().startswith("ps3_hle_register(0x"):
                continue
            if line.lstrip().startswith("ps3_hle_register_ctx(0x") and not any(f'"{k}"' in line for k in keep):
                continue
            lines.append(line)
        gen.write_text("\n".join(lines) + "\n")

        harness_src = tmp / "harness.cpp"
        harness_src.write_text(HARNESS)
        includes = ["-I" + str(p) for p in (ROOT / "include", ROOT / "runtime/ppu", tmp)]
        defs = [
            f"-DNID_SET_SCALE_PIXEL=0x{compute_nid('cellFontSetScalePixel'):08X}u",
            f"-DNID_MSG_CLOSE=0x{compute_nid('cellMsgDialogClose'):08X}u",
            f"-DNID_RESC_TABLE=0x{compute_nid('cellRescCreateInterlaceTable'):08X}u",
        ]
        exe = tmp / "fixture"
        subprocess.run(
            [os.environ.get("CXX", "c++"), "-std=c++17", "-O1", "-UNDEBUG",
             *includes, *defs,
             str(harness_src), str(ROOT / "runtime/ppu/ppu_hle.cpp"), str(gen),
             "-o", str(exe)],
            check=True, timeout=45,
        )
        subprocess.run([str(exe)], check=True, timeout=10)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
