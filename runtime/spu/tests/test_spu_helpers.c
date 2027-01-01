/*
 * Unit tests for SPU instruction-semantics helpers (runtime/spu/spu_helpers.h).
 *
 * Each test fixes a known input and asserts the bit-exact output. Vectors
 * are taken from the IBM Cell BE Architecture / SPU ISA reference; tricky
 * cases (selector specials in shufb, boundary shifts at 0 and >=width,
 * negative-direction rotates in rotmi/rotmai, insertion-mask generation)
 * have multiple vectors.
 *
 * Build:
 *   gcc -std=c11 -I../.. test_spu_helpers.c -o test_spu_helpers
 *   (add -mssse3 on x86 to cover the SPU_LS_VEC quadword path of spu_context.h)
 *
 * Exit code: 0 if all passed, 1 if any failed. Final line prints summary.
 */

#include "../spu_helpers.h"
#include "../../../tests/spu_ls_watch_fixture.h"
#include <stdio.h>
#include <string.h>

static int g_pass = 0;
static int g_fail = 0;
static const char* g_current = "(none)";

static u128 make128(uint64_t hi, uint64_t lo) {
    u128 r; r._u64[0] = hi; r._u64[1] = lo; return r;
}

/* Construct from four SPU words: w0 is SPU word 0 (most significant).
 * Use this rather than make128 whenever the lanes differ, because make128
 * writes _u64[] and the union is host-native -- on a little-endian host
 * _u64[0]'s low half is _u32[0], i.e. SPU word 0, so the word order comes out
 * reversed within each dword. */
static u128 make128_words(uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    u128 r; r._u32[0] = w0; r._u32[1] = w1; r._u32[2] = w2; r._u32[3] = w3;
    return r;
}

/* Construct from 16 explicit bytes — endianness-neutral (writes _u8[i]=b[i]).
 * Use this for any test that cares about specific byte layout (shufb, cwd,
 * fsmbi, byte permutations). make128 above interprets values according to
 * host endianness, which is fine only for lane-symmetric vectors. */
static u128 from_bytes(const uint8_t b[16]) {
    /* Adapted to THIS runtime's u128 convention. Our u128 is host-native
     * little-endian (_u32[i] = SPU word i as a value), so SPU byte i lives at
     * _u8[SPU_W(i)], not _u8[i]. Upstream's u128 is a big-endian byte array
     * (_u8[i] = SPU byte i), which is what these ISA vectors were written for.
     * Routing the byte vector through SPU_W is the only change needed to make
     * the byte-layout tests (shufb, cwd/cbd/chd/cdd, byte shifts) evaluate in
     * our representation; every byte-position op already maps through SPU_W. */
    u128 r;
    for (int i = 0; i < 16; i++) r._u8[SPU_W(i)] = b[i];
    return r;
}

static int u128_eq(u128 a, u128 b) {
    return a._u64[0] == b._u64[0] && a._u64[1] == b._u64[1];
}

static void print_u128(const char* label, u128 v) {
    fprintf(stderr, "  %-8s %016llX %016llX\n", label,
            (unsigned long long)v._u64[0],
            (unsigned long long)v._u64[1]);
}

#define EXPECT_EQ(actual, expected) do {                          \
    u128 _a = (actual), _e = (expected);                          \
    if (u128_eq(_a, _e)) { g_pass++; }                            \
    else {                                                        \
        g_fail++;                                                 \
        fprintf(stderr, "FAIL: %s\n", g_current);                 \
        print_u128("actual",   _a);                               \
        print_u128("expected", _e);                               \
    }                                                             \
} while (0)

#define TEST(name) g_current = name

/* ===========================================================================
 * Immediate loaders: broadcast semantics
 * ===========================================================================*/
static void test_immediate_loaders(void) {
    TEST("il splats sign-extended 16-bit to 4 words");
    EXPECT_EQ(spu_il(5),    make128(0x0000000500000005ULL, 0x0000000500000005ULL));
    EXPECT_EQ(spu_il(-1),   make128(0xFFFFFFFFFFFFFFFFULL, 0xFFFFFFFFFFFFFFFFULL));
    EXPECT_EQ(spu_il(-2),   make128(0xFFFFFFFEFFFFFFFEULL, 0xFFFFFFFEFFFFFFFEULL));

    TEST("ilh splats 16-bit to 8 halfwords");
    EXPECT_EQ(spu_ilh(0xABCD), make128(0xABCDABCDABCDABCDULL, 0xABCDABCDABCDABCDULL));

    TEST("ilhu shifts immediate left 16 then splats to words");
    EXPECT_EQ(spu_ilhu(0x1234), make128(0x1234000012340000ULL, 0x1234000012340000ULL));

    TEST("iohl OR's halfword lower into each word");
    EXPECT_EQ(spu_iohl(spu_ilhu(0x1234), 0x5678),
              make128(0x1234567812345678ULL, 0x1234567812345678ULL));
}

/* ===========================================================================
 * Per-lane SIMD arithmetic
 * ===========================================================================*/
static void test_simd_arith(void) {
    TEST("a (add word) per-lane");
    u128 a4 = make128(0x0000000100000002ULL, 0x0000000300000004ULL);
    u128 b4 = make128(0x0000001000000020ULL, 0x0000003000000040ULL);
    EXPECT_EQ(spu_a(a4, b4),
              make128(0x0000001100000022ULL, 0x0000003300000044ULL));

    TEST("sf (subtract from word) does rb-ra, not ra-rb");
    EXPECT_EQ(spu_sf(spu_il(3), spu_il(7)), spu_il(4));   /* 7-3 = 4 */

    TEST("ah (add halfword) per-lane");
    EXPECT_EQ(spu_ah(spu_ilh(10), spu_ilh(20)), spu_ilh(30));

    TEST("ai (add immediate, sign-extended)");
    EXPECT_EQ(spu_ai(spu_il(100), -5), spu_il(95));

    TEST("cg (carry generate, per word) — sets 1 when overflow");
    u128 cg_in_a = spu_il((int32_t)0xFFFFFFFF);
    u128 cg_in_b = spu_il(1);
    EXPECT_EQ(spu_cg(cg_in_a, cg_in_b), spu_il(1));

    TEST("cg — no overflow returns 0");
    EXPECT_EQ(spu_cg(spu_il(1), spu_il(2)), spu_il(0));

    TEST("addx (add extended w/ carry-in from rt LSB)");
    u128 carry_one = spu_il(1);   /* rt._u32[i] & 1 = 1 */
    EXPECT_EQ(spu_addx(spu_il(10), spu_il(20), carry_one), spu_il(31));
    u128 carry_zero = spu_il(2);  /* LSB = 0 */
    EXPECT_EQ(spu_addx(spu_il(10), spu_il(20), carry_zero), spu_il(30));
}

/* ===========================================================================
 * Multiply family — these mix lanes; common to get wrong
 * ===========================================================================*/
static void test_multiply(void) {
    /* mpy: low halfword of each word × low halfword → 32-bit word. */
    TEST("mpy multiplies low halfwords of each word");
    /* word i = 0x00030007 -> low half = 7, high half = 3.
       For mpy: low * low = 7*5 = 35 per word. */
    u128 a = make128(0x0003000700030007ULL, 0x0003000700030007ULL);
    u128 b = make128(0x0002000500020005ULL, 0x0002000500020005ULL);
    EXPECT_EQ(spu_mpy(a, b), spu_il(35));

    TEST("mpyh multiplies high half of ra by low half of rb, then <<16");
    /* per word: (high_a * low_b) << 16 = (3 * 5) << 16 = 15 << 16 = 0xF0000 */
    EXPECT_EQ(spu_mpyh(a, b), spu_il(0xF0000));

    TEST("mpyhh multiplies high halves of both");
    /* high_a * high_b = 3 * 2 = 6 per word */
    EXPECT_EQ(spu_mpyhh(a, b), spu_il(6));

    TEST("mpyu unsigned matches mpy for positive small values");
    EXPECT_EQ(spu_mpyu(a, b), spu_il(35));
}

/* ===========================================================================
 * Compares — produce all-ones or all-zeros per lane
 * ===========================================================================*/
static void test_compares(void) {
    TEST("ceq word equal");
    u128 x = make128(0x0000000A0000000BULL, 0x0000000C0000000BULL);
    u128 y = spu_il(0xB);
    EXPECT_EQ(spu_ceq(x, y),
              make128(0x00000000FFFFFFFFULL, 0x00000000FFFFFFFFULL));

    TEST("cgt signed greater (negative is less)");
    EXPECT_EQ(spu_cgt(spu_il(1), spu_il(-1)), spu_il(-1));   /* 1 > -1 */
    EXPECT_EQ(spu_cgt(spu_il(-1), spu_il(1)), spu_il(0));    /* -1 not > 1 */

    TEST("clgt unsigned greater");
    /* 0xFFFFFFFF > 1 unsigned */
    EXPECT_EQ(spu_clgt(spu_il(-1), spu_il(1)), spu_il(-1));

    TEST("ceqb byte-wise equal produces 0xFF per matching byte");
    {
        uint8_t zb_bytes[16] = {1,2,3,4,5,6,7,8, 1,2,3,4,5,6,7,8};
        uint8_t wb_bytes[16] = {1,0,3,0,4,6,5,8, 1,0,3,0,4,6,5,8};
        /* per byte: ==FF / !=00; expected mask: FF,00,FF,00,00,FF,00,FF (x2) */
        uint8_t exp_bytes[16] = {0xFF,0,0xFF,0,0,0xFF,0,0xFF,
                                 0xFF,0,0xFF,0,0,0xFF,0,0xFF};
        EXPECT_EQ(spu_ceqb(from_bytes(zb_bytes), from_bytes(wb_bytes)),
                  from_bytes(exp_bytes));
    }
}

/* ===========================================================================
 * Shift / rotate: boundary cases at 0 and >= width
 * ===========================================================================*/
static void test_shift_rotate_boundaries(void) {
    TEST("shli with sh=0 is identity (no UB)");
    EXPECT_EQ(spu_shli(spu_il(0xAB), 0), spu_il(0xAB));

    TEST("shli with sh=31 keeps only LSB");
    EXPECT_EQ(spu_shli(spu_il(1), 31), spu_il((int32_t)0x80000000));

    TEST("shli with sh>=32 is zero");
    EXPECT_EQ(spu_shli(spu_il(0x1234), 32), spu_il(0));

    TEST("shlhi halfword sh=0 is identity");
    EXPECT_EQ(spu_shlhi(spu_ilh(0xABCD), 0), spu_ilh(0xABCD));

    TEST("shlhi sh>=16 is zero");
    EXPECT_EQ(spu_shlhi(spu_ilh(0xABCD), 16), spu_ilh(0));

    TEST("roti at sh=0 is identity (was UB pre-fix)");
    EXPECT_EQ(spu_roti(spu_il((int32_t)0xDEADBEEF), 0), spu_il((int32_t)0xDEADBEEF));

    TEST("roti with sh=8 rotates left 8 bits per word");
    EXPECT_EQ(spu_roti(spu_il((int32_t)0x12345678), 8), spu_il((int32_t)0x34567812));

    TEST("rotmi: sh effective = (-i7) & 0x3F; i7=1 -> shift right by 63 -> 0");
    EXPECT_EQ(spu_rotmi(spu_il((int32_t)0x80000000), 1), spu_il(0));

    TEST("rotmi: i7=-4 -> shift right by 4");
    EXPECT_EQ(spu_rotmi(spu_il((int32_t)0xFFFF0000), -4), spu_il(0x0FFFF000));

    TEST("rotmai: signed right shift, sign-extends");
    EXPECT_EQ(spu_rotmai(spu_il((int32_t)0x80000000), -4),
              spu_il((int32_t)0xF8000000));

    TEST("shlqbyi shifts whole quadword left by 4 bytes");
    {
        uint8_t v[16]   = {1,2,3,4,5,6,7,8, 9,10,11,12,13,14,15,16};
        uint8_t exp[16] = {5,6,7,8,9,10,11,12, 13,14,15,16,0,0,0,0};
        EXPECT_EQ(spu_shlqbyi(from_bytes(v), 4), from_bytes(exp));
    }

    TEST("rotqby uses only the low four bits of the preferred word");
    {
        uint8_t v[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
        for (unsigned shift = 0; shift < 16; ++shift) {
            uint8_t expected[16];
            u128 count = {0};
            count._u32[0] = 0xfffffff0u | shift;
            for (unsigned i = 0; i < 16; ++i)
                expected[i] = v[(i + shift) & 15];
            EXPECT_EQ(spu_rotqby(from_bytes(v), count), from_bytes(expected));
        }
    }

    TEST("rotqbyi rotates whole quadword by 4 bytes (no zero fill)");
    {
        uint8_t v[16]   = {1,2,3,4,5,6,7,8, 9,10,11,12,13,14,15,16};
        uint8_t exp[16] = {5,6,7,8,9,10,11,12, 13,14,15,16,1,2,3,4};
        EXPECT_EQ(spu_rotqbyi(from_bytes(v), 4), from_bytes(exp));
    }
}

/* ===========================================================================
 * shufb: special selector values and byte permutation
 * ===========================================================================*/
static void test_shufb(void) {
    uint8_t a_bytes[16] = {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,
                           0x08,0x09,0x0A,0x0B,0x0C,0x0D,0x0E,0x0F};
    uint8_t b_bytes[16] = {0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                           0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F};
    u128 a = from_bytes(a_bytes);
    u128 b = from_bytes(b_bytes);

    TEST("shufb identity (selectors 0x00..0x0F pick a in order)");
    EXPECT_EQ(spu_shufb(a, b, from_bytes(a_bytes)), a);

    TEST("shufb selectors 0x10..0x1F pick b in order");
    EXPECT_EQ(spu_shufb(a, b, from_bytes(b_bytes)), b);

    TEST("shufb special: sel & 0xE0 == 0xE0 -> 0x80");
    EXPECT_EQ(spu_shufb(a, b, spu_splat_u8(0xE0)), spu_splat_u8(0x80));
    EXPECT_EQ(spu_shufb(a, b, spu_splat_u8(0xE3)), spu_splat_u8(0x80));

    TEST("shufb special: sel & 0xC0 == 0xC0 (and not 0xE0) -> 0xFF");
    EXPECT_EQ(spu_shufb(a, b, spu_splat_u8(0xC0)), spu_splat_u8(0xFF));

    TEST("shufb special: sel & 0xC0 == 0x80 -> 0x00");
    EXPECT_EQ(spu_shufb(a, b, spu_splat_u8(0x80)), spu_splat_u8(0x00));

    TEST("shufb mixed: reverse first 4 bytes of a, rest from b");
    {
        uint8_t sel[16] = {0x03,0x02,0x01,0x00,
                           0x14,0x15,0x16,0x17,0x18,0x19,0x1A,0x1B,
                           0x1C,0x1D,0x1E,0x1F};
        uint8_t expected[16] = {0x03,0x02,0x01,0x00,
                                0x14,0x15,0x16,0x17,0x18,0x19,0x1A,0x1B,
                                0x1C,0x1D,0x1E,0x1F};
        EXPECT_EQ(spu_shufb(a, b, from_bytes(sel)), from_bytes(expected));
    }
}

/* ===========================================================================
 * selb: bitwise select (c-bit ? b : a)
 * ===========================================================================*/
static void test_selb(void) {
    TEST("selb with c=all-zeros returns a");
    u128 a = make128(0xAAAAAAAAAAAAAAAAULL, 0xAAAAAAAAAAAAAAAAULL);
    u128 b = make128(0xBBBBBBBBBBBBBBBBULL, 0xBBBBBBBBBBBBBBBBULL);
    EXPECT_EQ(spu_selb(a, b, spu_zero()), a);

    TEST("selb with c=all-ones returns b");
    EXPECT_EQ(spu_selb(a, b, spu_splat_u8(0xFF)), b);

    TEST("selb per-bit mix");
    /* c = 0x0F repeating -> low nibble picks b, high nibble picks a */
    u128 c = spu_splat_u8(0x0F);
    u128 expected = spu_splat_u8(0xAB);   /* high nibble A from a, low nibble B from b */
    EXPECT_EQ(spu_selb(a, b, c), expected);
}

/* ===========================================================================
 * Constant generators: insertion mask shape
 * ===========================================================================*/
static void test_constant_generators(void) {
    /* Default selector pattern = identity-from-B: 0x10, 0x11, ..., 0x1F. */
    uint8_t identity_b[16] = {0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,
                              0x18,0x19,0x1A,0x1B,0x1C,0x1D,0x1E,0x1F};

    TEST("cwd_pos at byte 0 inserts word at slot 0");
    {
        uint8_t exp[16]; memcpy(exp, identity_b, 16);
        exp[0]=0x00; exp[1]=0x01; exp[2]=0x02; exp[3]=0x03;
        EXPECT_EQ(spu_cwd_pos(0), from_bytes(exp));
    }
    TEST("cwd_pos at byte 4 inserts word at slot 1");
    {
        uint8_t exp[16]; memcpy(exp, identity_b, 16);
        exp[4]=0x00; exp[5]=0x01; exp[6]=0x02; exp[7]=0x03;
        EXPECT_EQ(spu_cwd_pos(4), from_bytes(exp));
    }
    TEST("cwd_pos at byte 12 inserts word at slot 3");
    {
        uint8_t exp[16]; memcpy(exp, identity_b, 16);
        exp[12]=0x00; exp[13]=0x01; exp[14]=0x02; exp[15]=0x03;
        EXPECT_EQ(spu_cwd_pos(12), from_bytes(exp));
    }
    TEST("cwd_pos byte 5 aligns down to slot 1 (offset 4)");
    EXPECT_EQ(spu_cwd_pos(5), spu_cwd_pos(4));

    TEST("cbd_pos at byte 7 inserts single byte 0x03 at offset 7");
    {
        uint8_t exp[16]; memcpy(exp, identity_b, 16);
        exp[7]=0x03;
        EXPECT_EQ(spu_cbd_pos(7), from_bytes(exp));
    }
    TEST("chd_pos at byte 6 inserts halfword [02,03] at offset 6 (aligned)");
    {
        uint8_t exp[16]; memcpy(exp, identity_b, 16);
        exp[6]=0x02; exp[7]=0x03;
        EXPECT_EQ(spu_chd_pos(6), from_bytes(exp));
    }
    TEST("cdd_pos at byte 0 inserts dword [00..07] at slot 0");
    {
        uint8_t exp[16]; memcpy(exp, identity_b, 16);
        for (int j = 0; j < 8; j++) exp[j] = (uint8_t)j;
        EXPECT_EQ(spu_cdd_pos(0), from_bytes(exp));
    }
}

/* ===========================================================================
 * fsmbi: bit-mask to byte-mask
 * ===========================================================================*/
static void test_fsmbi(void) {
    TEST("fsmbi 0x0000 -> all zeros");
    EXPECT_EQ(spu_fsmbi(0x0000), spu_zero());

    TEST("fsmbi 0xFFFF -> all 0xFF");
    EXPECT_EQ(spu_fsmbi(0xFFFF), spu_splat_u8(0xFF));

    TEST("fsmbi 0x8000 -> byte 0 = 0xFF (MSB bit -> first byte)");
    {
        uint8_t exp[16] = {0xFF,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0};
        EXPECT_EQ(spu_fsmbi(0x8000), from_bytes(exp));
    }
    TEST("fsmbi 0x0001 -> byte 15 = 0xFF (LSB bit -> last byte)");
    {
        uint8_t exp[16] = {0,0,0,0,0,0,0,0, 0,0,0,0,0,0,0,0xFF};
        EXPECT_EQ(spu_fsmbi(0x0001), from_bytes(exp));
    }
}

/* ===========================================================================
 * Sign extension
 * ===========================================================================*/
static void test_sign_extend(void) {
    TEST("xsbh: sign-extend low byte of each halfword");
    /* halfword 0xFF80 -> low byte = 0x80 = -128 -> sign-extend to 0xFF80 */
    u128 in_xsbh = spu_ilh(0xFF80);
    EXPECT_EQ(spu_xsbh(in_xsbh), spu_ilh(0xFF80));

    TEST("xsbh: positive small low byte stays the same");
    EXPECT_EQ(spu_xsbh(spu_ilh(0x007F)), spu_ilh(0x007F));

    TEST("xshw: sign-extend low halfword of each word");
    EXPECT_EQ(spu_xshw(spu_il(0x0000FFFE)), spu_il((int32_t)0xFFFFFFFE));

    TEST("xswd: sign-extend low word of each dword to 64-bit");
    /* dword 0: low word 0xFFFFFFFF -> sign-extends to all ones.
     * dword 1: low word 0x7FFFFFFF -> stays positive, high word cleared.
     * Built by word lane: make128 would reverse the words within each dword
     * (see make128_words), which is why this case read as all zeros. */
    u128 in_xswd       = make128_words(0x00000000u, 0xFFFFFFFFu,
                                       0x00000000u, 0x7FFFFFFFu);
    u128 expected_xswd = make128_words(0xFFFFFFFFu, 0xFFFFFFFFu,
                                       0x00000000u, 0x7FFFFFFFu);
    EXPECT_EQ(spu_xswd(in_xswd), expected_xswd);
}

/* ===========================================================================
 * Floating-point fused multiply / negative variants
 * ===========================================================================*/
static void float_splat(u128* r, float v) {
    for (int i = 0; i < 4; i++) r->_f32[i] = v;
}
static int u128_f32_eq_all(u128 a, float v) {
    for (int i = 0; i < 4; i++) if (a._f32[i] != v) return 0;
    return 1;
}
static void test_float_fused(void) {
    u128 a, b, c;
    float_splat(&a, 2.0f);
    float_splat(&b, 3.0f);
    float_splat(&c, 1.0f);

    TEST("fma: a*b + c = 7.0");
    if (u128_f32_eq_all(spu_fma(a, b, c), 7.0f)) g_pass++;
    else { g_fail++; fprintf(stderr, "FAIL: %s\n", g_current); }

    TEST("fms: a*b - c = 5.0");
    if (u128_f32_eq_all(spu_fms(a, b, c), 5.0f)) g_pass++;
    else { g_fail++; fprintf(stderr, "FAIL: %s\n", g_current); }

    TEST("fnms: c - a*b = -5.0  (note: NEG-multiply-SUB convention)");
    if (u128_f32_eq_all(spu_fnms(a, b, c), -5.0f)) g_pass++;
    else { g_fail++; fprintf(stderr, "FAIL: %s\n", g_current); }
}

/* ===========================================================================
 * Float compares: extended range, any two zeros equal, and the vector forms
 * bit for bit against the _ref loops
 * ===========================================================================*/
static uint32_t cmp_rand(uint32_t* s) { *s = *s * 1664525u + 1013904223u; return *s; }
static void test_float_compares(void) {
    TEST("fceq: +0, -0 and denormals are all zero");
    EXPECT_EQ(spu_fceq(make128_words(0x00000000, 0x80000000, 0x007FFFFF, 0x80000001),
                       make128_words(0x80000000, 0x00000001, 0x00000000, 0x00000000)),
              spu_il(-1));
    TEST("fcgt: signed order, zero never greater, exponent 255 is a number");
    EXPECT_EQ(spu_fcgt(make128_words(0x3F800000, 0xC0000000, 0x00800000, 0x7FFFFFFF),
                       make128_words(0xBF800000, 0xC0400000, 0x807FFFFF, 0x7F800000)),
              spu_il(-1));
    EXPECT_EQ(spu_fcgt(make128_words(0xBF800000, 0xC0400000, 0x80000000, 0x00000001),
                       make128_words(0x3F800000, 0xC0000000, 0x00000000, 0x80000000)),
              spu_il(0));
    TEST("fcmgt/fcmeq: magnitudes");
    EXPECT_EQ(spu_fcmgt(make128_words(0xC0000000, 0xFFFFFFFF, 0x80800000, 0x00000000),
                        make128_words(0x3F800000, 0x7F800000, 0x007FFFFF, 0x80000000)),
              make128_words(0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0));
    EXPECT_EQ(spu_fcmeq(make128_words(0xC0000000, 0x80000001, 0x3F800000, 0xFF800000),
                        make128_words(0x40000000, 0x00000000, 0xBF800000, 0x7F800000)),
              spu_il(-1));

    TEST("fceq/fcgt/fcmeq/fcmgt = _ref, every pair of edge values");
    static const uint32_t edge[] = {
        0x00000000, 0x80000000, 0x00000001, 0x807FFFFF, 0x00800000, 0x80800000,
        0x00800001, 0x3F800000, 0xBF800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000,
        0xFF800000, 0x7FC00000, 0xFFFFFFFF, 0x7FFFFFFF, 0x40000000, 0xC0000000 };
    const int ne = (int)(sizeof(edge) / sizeof(edge[0]));
    int bad = 0;
    for (int i = 0; i < ne; i++)
        for (int j = 0; j < ne; j += 4) {
            u128 a = make128_words(edge[i], edge[i], edge[i], edge[i]);
            u128 b = make128_words(edge[j], edge[(j + 1) % ne], edge[(j + 2) % ne], edge[(j + 3) % ne]);
            bad += !u128_eq(spu_fceq(a, b),  spu_fceq_ref(a, b));
            bad += !u128_eq(spu_fcgt(a, b),  spu_fcgt_ref(a, b));
            bad += !u128_eq(spu_fcmeq(a, b), spu_fcmeq_ref(a, b));
            bad += !u128_eq(spu_fcmgt(a, b), spu_fcmgt_ref(a, b));
        }
    if (!bad) g_pass++; else { g_fail++; fprintf(stderr, "FAIL: %s (%d)\n", g_current, bad); }

    TEST("fceq/fcgt/fcmeq/fcmgt = _ref, 1,000,000 random pairs");
    uint32_t seed = 12345;
    bad = 0;
    for (int n = 0; n < 1000000; n++) {
        u128 a, b;
        for (int k = 0; k < 4; k++) {
            a._u32[k] = cmp_rand(&seed);
            /* Often the same exponent, or a near value, or its negation. */
            switch (cmp_rand(&seed) >> 30) {
            case 0:  b._u32[k] = a._u32[k] ^ (cmp_rand(&seed) & 0x807FFFFFu); break;
            case 1:  b._u32[k] = a._u32[k] + (cmp_rand(&seed) & 3u) - 1u; break;
            case 2:  b._u32[k] = a._u32[k] & (cmp_rand(&seed) & 1u ? 0x807FFFFFu : 0xFFFFFFFFu); break;
            default: b._u32[k] = cmp_rand(&seed); break;
            }
        }
        bad += !u128_eq(spu_fceq(a, b),  spu_fceq_ref(a, b));
        bad += !u128_eq(spu_fcgt(a, b),  spu_fcgt_ref(a, b));
        bad += !u128_eq(spu_fcmeq(a, b), spu_fcmeq_ref(a, b));
        bad += !u128_eq(spu_fcmgt(a, b), spu_fcmgt_ref(a, b));
    }
    if (!bad) g_pass++; else { g_fail++; fprintf(stderr, "FAIL: %s (%d)\n", g_current, bad); }
}

/* ===========================================================================
 * main: run all and report
 * ===========================================================================*/
static void test_ls_quadwords(void) {
    static spu_context ctx;
    ctx.ls = ctx.ls_store;
    for (unsigned i = 0; i < 16; ++i) ctx.ls[i] = (uint8_t)i;
    TEST("lqd: big-endian words, aligned and wrapped address");
    EXPECT_EQ(spu_ls_read128(&ctx, SPU_LS_SIZE + 7),
              make128_words(0x00010203, 0x04050607, 0x08090A0B, 0x0C0D0E0F));
    TEST("stqd: big-endian bytes, aligned and wrapped address");
    spu_ls_write128(&ctx, SPU_LS_SIZE + 23,
                   make128_words(0x01234567, 0x89ABCDEF, 0x76543210, 0xFEDCBA98));
    static const uint8_t want[16] = {
        0x01,0x23,0x45,0x67,0x89,0xAB,0xCD,0xEF,
        0x76,0x54,0x32,0x10,0xFE,0xDC,0xBA,0x98};
    if (!memcmp(ctx.ls + 16, want, sizeof want)) g_pass++;
    else { g_fail++; fprintf(stderr, "FAIL: %s\n", g_current); }
}

int main(void) {
    test_ls_quadwords();
    test_immediate_loaders();
    test_simd_arith();
    test_multiply();
    test_compares();
    test_shift_rotate_boundaries();
    test_shufb();
    test_selb();
    test_constant_generators();
    test_fsmbi();
    test_sign_extend();
    test_float_fused();
    test_float_compares();

    printf("\nSPU helper tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
