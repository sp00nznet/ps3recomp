/* spu_fa/fs/fm/fma/fms/fnms and the compares (the NEON, AVX2 or scalar form this build selects) against the exact
 * per-lane references (spu_*_ref: integer arithmetic, one truncation) -- every lane must match
 * bit for bit. Four passes:
 *  1. classes: a word set with every biased exponent 0..255, both signs and edge fractions (0, 1,
 *     2, half, all-ones, ...); fa/fs/fm over every pair of it, so every exponent pair and gap,
 *     zero and denormal pattern and extended-range word meets every other (the compares too);
 *  2. fma/fms/fnms over every triple of biased exponents (16.7M), fractions drawn per lane from
 *     the edge set or at random;
 *  3. random vectors from a mix of generators aimed at the hard spots: results near 2^-126 and
 *     2^128, cancellation in fa/fs and fma (z close to -x*y), fma sums rounded onto a 24-bit
 *     boundary, wide exponent gaps, zeros of every kind, extended-range words, raw words;
 *  4. csflt/cuflt at every scale, over integers of every magnitude.
 * Build (arm64; x86 with -msse4.1 for the SSE4.1 form, or -mavx2 -mfma for the AVX2 form):
 *   cc -O2 -I runtime/spu -I include runtime/spu/tests/test_spu_float_exact.c -lm -o t && ./t [scale]
 * On x86 also with -mavx2 alone (the fma's double form) and with -msse4.1 alone (the scalar forms
 * the interpreter uses); each runs the passes again in SPU_FLOAT_RZ's MXCSR mode.
 * scale (default 1) multiplies the pass-3 size: 1 = 64M vectors (256M lanes). */
#include "spu_helpers.h"
#include "../../../tests/spu_ls_watch_fixture.h"
#include <stdio.h>
#include <stdlib.h>

static uint64_t s_rng = 0x2545F4914F6CDD1Dull;
static inline uint32_t rnd32(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17;
    return (uint32_t)(s_rng >> 16);
}

static const uint32_t k_frac[] = { 0x000000u, 0x000001u, 0x000002u, 0x400000u, 0x7FFFFFu, 0x7FFFFEu,
                                   0x3FFFFFu, 0x555555u, 0x0F0F0Fu, 0x100000u };
#define NFRAC (sizeof k_frac / sizeof k_frac[0])

static long s_bad, s_lanes;
#define NOPS 10
static const char* const k_ops[NOPS] = { "fa", "fs", "fm", "fma", "fms", "fnms", "fceq", "fcgt", "fcmeq", "fcmgt" };

static void run(int op, u128 a, u128 b, u128 c)
{
    u128 got, ref;
    switch (op) {
    case 0:  got = spu_fa(a, b);      ref = spu_fa_ref(a, b); break;
    case 1:  got = spu_fs(a, b);      ref = spu_fs_ref(a, b); break;
    case 2:  got = spu_fm(a, b);      ref = spu_fm_ref(a, b); break;
    case 3:  got = spu_fma(a, b, c);  ref = spu_fma_ref(a, b, c); break;
    case 4:  got = spu_fms(a, b, c);  ref = spu_fms_ref(a, b, c); break;
    case 5:  got = spu_fnms(a, b, c); ref = spu_fnms_ref(a, b, c); break;
    case 6:  got = spu_fceq(a, b);    ref = spu_fceq_ref(a, b); break;
    case 7:  got = spu_fcgt(a, b);    ref = spu_fcgt_ref(a, b); break;
    case 8:  got = spu_fcmeq(a, b);   ref = spu_fcmeq_ref(a, b); break;
    default: got = spu_fcmgt(a, b);   ref = spu_fcmgt_ref(a, b); break;
    }
    s_lanes += 4;
    for (int i = 0; i < 4; i++)
        if (got._u32[i] != ref._u32[i] && s_bad++ < 20)
            printf("MISMATCH %s a=%08X b=%08X c=%08X got=%08X ref=%08X\n", k_ops[op],
                   a._u32[i], b._u32[i], c._u32[i], got._u32[i], ref._u32[i]);
}

static inline uint32_t word(uint32_t sign, uint32_t be, uint32_t frac) { return sign << 31 | be << 23 | frac; }
static inline uint32_t frac_any(void) { return (rnd32() & 1) ? k_frac[rnd32() % NFRAC] : rnd32() & 0x7FFFFFu; }
static inline uint32_t clampe(int e) { return e < 0 ? 0 : e > 255 ? 255 : (uint32_t)e; }

/* one lane of pass 3: kind picks the generator */
static void gen_lane(int kind, uint32_t* x, uint32_t* y, uint32_t* z)
{
    const uint32_t s0 = rnd32() & 1, s1 = rnd32() & 1, s2 = rnd32() & 1;
    switch (kind) {
    case 0:                                             /* raw words */
        *x = rnd32(); *y = rnd32(); *z = rnd32(); break;
    case 1: {                                           /* ordinary */
        *x = word(s0, 100 + rnd32() % 56, rnd32() & 0x7FFFFF); *y = word(s1, 100 + rnd32() % 56, rnd32() & 0x7FFFFF);
        *z = word(s2, 100 + rnd32() % 56, rnd32() & 0x7FFFFF); break; }
    case 2: {                                           /* products near 2^-126 (and the 2^-102 band) */
        const int ex = 1 + (int)(rnd32() % 254), ey = 254 - ex - (int)(rnd32() % 32) + 8;
        *x = word(s0, (uint32_t)ex, frac_any()); *y = word(s1, clampe(ey), frac_any());
        *z = word(s2, clampe(1 + (int)(rnd32() % 30)), frac_any()); break; }
    case 3: {                                           /* products and sums near 2^128 */
        const int ex = 1 + (int)(rnd32() % 254), ey = 254 + 127 - ex - 2 + (int)(rnd32() % 4);
        *x = word(s0, (uint32_t)ex, frac_any()); *y = word(s1, clampe(ey), frac_any());
        *z = word(s2, 250 + rnd32() % 6, frac_any()); break; }
    case 4: {                                           /* fa/fs cancellation: y = -x nudged */
        *x = rnd32(); if (rnd32() & 1) *x = (*x & 0x807FFFFFu) | (1 + rnd32() % 254) << 23;
        *y = (*x ^ 0x80000000u) + (rnd32() % 512) - 256; *z = rnd32(); break; }
    case 5: {                                           /* fma cancellation: z = -(x*y), nudged */
        *x = word(s0, 1 + rnd32() % 254, rnd32() & 0x7FFFFF); *y = word(s1, 1 + rnd32() % 254, rnd32() & 0x7FFFFF);
        u128 a, b; memset(&a, 0, 16); memset(&b, 0, 16); a._u32[0] = *x; b._u32[0] = *y;
        *z = (spu_fm_ref(a, b)._u32[0] ^ 0x80000000u) + (rnd32() % 16) - 8;
        if (rnd32() & 1) *z = (*z & 0xFF800000u) | (rnd32() & 0x7FFFFF); break; }
    case 6: {                                           /* fma onto a boundary: short significands, tiny z */
        const uint32_t ea = 100 + rnd32() % 56, eb = 100 + rnd32() % 56;
        *x = word(s0, ea, (rnd32() & 7u) << 20); *y = word(s1, eb, (rnd32() & 7u) << 20);
        const int ep = (int)ea + (int)eb - 127;
        *z = (rnd32() & 1) ? word(s2, clampe(ep - (int)(rnd32() % 24)), (rnd32() & 7u) << 20)
                           : word(s2, clampe(ep - 24 - (int)(rnd32() % 80)), rnd32() & 1 ? 0 : rnd32() & 0x7FFFFF);
        break; }
    case 7: {                                           /* wide exponent gaps */
        const uint32_t ex = 1 + rnd32() % 254;
        *x = word(s0, ex, frac_any()); *y = word(s1, clampe((int)ex - 20 - (int)(rnd32() % 120)), frac_any());
        if (rnd32() & 1) { const uint32_t t = *x; *x = *y; *y = t; }
        *z = word(s2, clampe((int)ex + (int)(rnd32() % 120) - 60), frac_any()); break; }
    case 8: {                                           /* fma results at and just below 2^-126 */
        const int ex = 1 + (int)(rnd32() % 254), ey = 128 - ex + (int)(rnd32() % 40);
        *x = word(s0, (uint32_t)ex, rnd32() & 0x7FFFFF); *y = word(s1, clampe(ey), rnd32() & 0x7FFFFF);
        const double pd = (double)spu__sf_f(*x) * (double)spu__sf_f(*y);
        const float zf = (float)((pd < 0 ? -0x1p-126 : 0x1p-126) - pd);   /* z ~ +-2^-126 - x*y */
        memcpy(z, &zf, 4);
        *z += (rnd32() % 9) - 4;
        break; }
    default: {                                          /* zeros, denormals, extended range, mixed */
        uint32_t* w[3] = { x, y, z };
        for (int k = 0; k < 3; k++) {
            const uint32_t r = rnd32() % 6, sg = rnd32() & 1;
            *w[k] = r == 0 ? word(sg, 0, 0) : r == 1 ? word(sg, 0, frac_any() | (rnd32() & 1))
                  : r == 2 ? word(sg, 255, frac_any()) : r == 3 ? word(sg, 254, frac_any())
                  : r == 4 ? word(sg, 1 + rnd32() % 3, frac_any()) : word(sg, 100 + rnd32() % 56, rnd32() & 0x7FFFFF);
        }
        break; }
    }
}

static __attribute__((noinline)) int all_passes(long scale, const char* mode)
{
    s_bad = 0; s_lanes = 0;
    printf("test_spu_float_exact: FPCR %s\n", mode);

    /* pass 1: every pair of the class words for fa, fs, fm and the compares */
    static uint32_t cls[256 * NFRAC * 2];
    int n = 0;
    for (uint32_t e = 0; e < 256; e++)
        for (unsigned f = 0; f < NFRAC; f++)
            for (uint32_t sg = 0; sg < 2; sg++) cls[n++] = word(sg, e, k_frac[f]);
    for (int op = 0; op < NOPS; op = op == 2 ? 6 : op + 1)
        for (int i = 0; i < n; i++) {
            u128 a, b, c; memset(&c, 0, 16);
            for (int j = 0; j < n; j += 4) {
                for (int k = 0; k < 4; k++) { a._u32[k] = cls[i]; b._u32[k] = cls[j + k]; }
                run(op, a, b, c);
                for (int k = 0; k < 4; k++) { a._u32[k] = cls[j + k]; b._u32[k] = cls[i]; }   /* both orders, mixed lanes */
                run(op, a, b, c);
            }
        }
    printf("test_spu_float_exact: pass 1 (class pairs, %d words): %ld lanes, %ld mismatches\n", n, s_lanes, s_bad);

    /* pass 2: every biased exponent triple for fma, fms, fnms */
    const long lanes1 = s_lanes;
    for (uint32_t ex = 0; ex < 256; ex++)
        for (uint32_t ey = 0; ey < 256; ey++)
            for (uint32_t ez = 0; ez < 256; ez += 4) {
                u128 a, b, c;
                for (int k = 0; k < 4; k++) {
                    a._u32[k] = word(rnd32() & 1, ex, frac_any());
                    b._u32[k] = word(rnd32() & 1, ey, frac_any());
                    c._u32[k] = word(rnd32() & 1, ez + (uint32_t)k, frac_any());
                }
                run(3 + (int)((ex + ey + ez) % 3), a, b, c);
                for (int k = 0; k < 4; k++) c._u32[k] = word(rnd32() & 1, ez + (uint32_t)k, frac_any());
                run(3 + (int)((ex + ey + ez + 1) % 3), a, b, c);
            }
    printf("test_spu_float_exact: pass 2 (fma exponent triples): %ld lanes, %ld mismatches\n", s_lanes - lanes1, s_bad);

    /* pass 3: random vectors, lanes from mixed generators */
    const long lanes2 = s_lanes, N = 64L * 1000 * 1000 * scale;
    for (long it = 0; it < N; it++) {
        u128 a, b, c;
        const int kind = (int)(it % 10);
        for (int k = 0; k < 4; k++) {
            /* mostly one generator per vector, sometimes one per lane */
            gen_lane((it & 0x30) ? kind : (int)(rnd32() % 10), &a._u32[k], &b._u32[k], &c._u32[k]);
        }
        run((int)((it / 10) % NOPS), a, b, c);
    }
    printf("test_spu_float_exact: pass 3 (random): %ld lanes, %ld mismatches\n", s_lanes - lanes2, s_bad);

    /* pass 4: integers to floats */
    const long lanes3 = s_lanes;
    for (int i8 = 0; i8 < 256; i8++)
        for (int it = 0; it < 4096; it++) {
            u128 a, got, ref;
            for (int k = 0; k < 4; k++) {
                const uint32_t v = it < 256 ? (1u << (it & 31)) + (uint32_t)k - 2u : rnd32() >> (rnd32() & 31);
                a._u32[k] = rnd32() & 1 ? 0u - v : v;
            }
            for (int u = 0; u < 2; u++) {
                got = u ? spu_cuflt(a, i8) : spu_csflt(a, i8); ref = u ? spu_cuflt_ref(a, i8) : spu_csflt_ref(a, i8);
                s_lanes += 4;
                for (int k = 0; k < 4; k++)
                    if (got._u32[k] != ref._u32[k] && s_bad++ < 20)
                        printf("MISMATCH %s i8=%d a=%08X got=%08X ref=%08X\n", u ? "cuflt" : "csflt", i8, a._u32[k], got._u32[k], ref._u32[k]);
            }
        }
    printf("test_spu_float_exact: pass 4 (csflt/cuflt): %ld lanes, %ld mismatches\n", s_lanes - lanes3, s_bad);

    if (s_bad) { printf("test_spu_float_exact: FAILED, %ld mismatching lanes of %ld\n", s_bad, s_lanes); return 1; }
    printf("test_spu_float_exact: ok, %ld lanes bit-identical\n", s_lanes);
    return 0;
}

#if defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
#define TEST_RZ 1
static uint64_t fpcr_get(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
static void fpcr_set(uint64_t v) { __asm__ volatile("msr fpcr, %0" :: "r"(v)); }
#define FPCR_DEFAULT 0
#define FPCR_RZ SPU_FPCR_RZFZ
#elif defined(__x86_64__) || defined(_M_X64)
/* MXCSR, as spu_run_with_halt sets it with SPU_FLOAT_RZ=1, and the flag the AVX2 forms read */
#define TEST_RZ 1
static unsigned s_csr0;
static uint64_t fpcr_get(void) { return _mm_getcsr() & ~0x3Fu; }   /* without the sticky flags */
static void fpcr_set(uint64_t v) { _mm_setcsr((unsigned)v); spu_float_rz_set(((unsigned)v & SPU_MXCSR_RZFZ) != 0); }
#define FPCR_DEFAULT s_csr0
#define FPCR_RZ (s_csr0 | SPU_MXCSR_RZFZ)
#endif
#if TEST_RZ
/* SPU_FLOAT_RZ: an op on compile-time constants, which the compiler may compute itself, in its
 * default rounding. These all round up there. */
static u128 splat(uint32_t v) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = v; return r; }
static long constants_under_rz(void)
{
    long bad = 0;
    fpcr_set(FPCR_RZ);
#define KONST(got, ref) bad += (got)._u32[0] != (ref)
    KONST(spu_fa(splat(0x3DCCCCCD), splat(0x3E4CCCCD)), 0x3E999999u);                           /* 0.1 + 0.2 */
    KONST(spu_fs(splat(0x3F8CCCCD), splat(0xBE99999A)), 0x3FB33333u);                           /* 1.1 - -0.3 */
    KONST(spu_fm(splat(0x3FC00000), splat(0x3F8CCCCD)), 0x3FD33333u);                           /* 1.5 * 1.1 */
    KONST(spu_fma(splat(0x3FC00000), splat(0x3F8CCCCD), splat(0)), 0x3FD33333u);
    KONST(spu_fms(splat(0x3FC00000), splat(0x3F8CCCCD), splat(0)), 0x3FD33333u);
    KONST(spu_fnms(splat(0xBFC00000), splat(0x3F8CCCCD), splat(0)), 0x3FD33333u);
    KONST(spu_fa(splat(0x00400000), splat(0x3F800000)), 0x3F800000u);                           /* a denormal is 0 */
    KONST(spu_fm(splat(0x80000000), splat(0x3F800000)), 0u);                                    /* and -0 is +0 */
    KONST(spu_fcgt(splat(0x00400000), splat(0)), 0u);
    KONST(spu_fceq(splat(0x80400000), splat(0)), 0xFFFFFFFFu);
    KONST(spu_csflt(splat(0x01000003), 155), 0x4B800001u);                                      /* 2^24 + 3 */
    KONST(spu_cuflt(splat(0xFFFFFFFF), 123), 0x3F7FFFFFu);                                      /* just below 1 */
    fpcr_set(FPCR_DEFAULT);
    return bad;
}

/* SPU_FLOAT_RZ: double precision and frds must give the default-FPCR answer on a thread whose
 * FPCR is round toward zero with flush-to-zero; FPCR must be back afterwards. */
static long dp_under_rz(long n)
{
    long bad = 0;
    for (long it = 0; it < n; it++) {
        u128 a, b, c;
        for (int k = 0; k < 4; k++) {
            a._u32[k] = rnd32(); b._u32[k] = rnd32(); c._u32[k] = rnd32();
            if (it & 1) { a._u32[k & ~1] &= 0x800FFFFFu; }   /* denormal doubles */
            if (it & 2) { b._u32[k & ~1] = (b._u32[k & ~1] & 0x800FFFFFu) | 0x3FF00000u; }
        }
        /* The double compares are not here: a CBE SPU raises an invalid-instruction error for
         * them (console probe, CECHC04 on FW 4.81), so no helper exists to keep FPCR-clean. */
        u128 want[8], got[8];
        want[0] = spu_dfa(a, b); want[1] = spu_dfs(a, b); want[2] = spu_dfm(a, b);
        want[3] = spu_dfma(a, b, c); want[4] = spu_dfms(a, b, c); want[5] = spu_dfnms(a, b, c);
        want[6] = spu_dfnma(a, b, c); want[7] = spu_frds(a);
        fpcr_set(FPCR_RZ);
        got[0] = spu_dfa(a, b); got[1] = spu_dfs(a, b); got[2] = spu_dfm(a, b);
        got[3] = spu_dfma(a, b, c); got[4] = spu_dfms(a, b, c); got[5] = spu_dfnms(a, b, c);
        got[6] = spu_dfnma(a, b, c); got[7] = spu_frds(a);
        const uint64_t after = fpcr_get();
        fpcr_set(FPCR_DEFAULT);
        if (after != FPCR_RZ) bad++;
        for (int k = 0; k < 8; k++) bad += memcmp(&want[k], &got[k], 16) != 0;
    }
    return bad;
}
#endif

int main(int argc, char** argv)
{
    const long scale = argc > 1 ? atol(argv[1]) : 1;
    int rc = all_passes(scale, "default (round to nearest)");
#if TEST_RZ
    /* SPU_FLOAT_RZ: the same passes on a thread running round toward zero with flush-to-zero,
     * where spu_fa.. take their native form. */
#if defined(__x86_64__) || defined(_M_X64)
    s_csr0 = _mm_getcsr() & ~0x3Fu;
#endif
    fpcr_set(FPCR_RZ);
    rc |= all_passes(scale, "round toward zero, flush-to-zero (SPU_FLOAT_RZ)");
    fpcr_set(FPCR_DEFAULT);
    const long kbad = constants_under_rz();
    printf("test_spu_float_exact: constants under SPU_FLOAT_RZ: %ld mismatches\n", kbad);
    rc |= kbad != 0;
    const long dbad = dp_under_rz(4L * 1000 * 1000);
    printf("test_spu_float_exact: double precision under SPU_FLOAT_RZ: %ld mismatches\n", dbad);
    rc |= dbad != 0;
#endif
#if defined(PS3RECOMP_SPU_NATIVE_RZ) && defined(PS3RECOMP_SPU_WIDE_REPAIR) && \
    defined(__AVX512F__) && defined(__AVX512VL__) && !defined(SPU_SCALAR_HELPERS)
    /* Embedded truncation must not inherit the caller's rounding direction.
     * Mix ordinary and extended values, with and without FTZ and DAZ. */
    const unsigned saved = _mm_getcsr();
    const long before = s_lanes;
    for (unsigned mode = 0; mode < 8; ++mode) {
        unsigned control = (saved & ~(0x6000u | 0x8040u)) | ((mode & 3) << 13);
        if (mode & 4) control |= 0x8040u;
        _mm_setcsr(control);
        for (int j = 0; j < 4096; ++j) {
            u128 a, b, c;
            for (int i = 0; i < 4; ++i) {
                a._u32[i] = rnd32();
                b._u32[i] = rnd32();
                c._u32[i] = rnd32();
            }
            if (j & 1) a._u32[0] |= 0x7f800000u;
            if (j & 2) b._u32[1] &= 0x807fffffu;
            for (int op = 0; op < 6; ++op) run(op, a, b, c);
        }
        if ((_mm_getcsr() & 0xffc0u) != (control & 0xffc0u)) rc = 1;
    }
    _mm_setcsr(saved);
    printf("MXCSR variants: %ld lanes, %ld total mismatches\n", s_lanes - before, s_bad);
    rc |= s_bad != 0;
#endif
    return rc;
}
