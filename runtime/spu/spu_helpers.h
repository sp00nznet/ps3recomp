/*
 * ps3recomp - SPU instruction semantics helpers
 *
 * Pure-C, header-only implementation of the per-instruction semantics used
 * by lifter-generated code. Extracted from spu_lifter.py so the helpers
 * have one source of truth and can be unit-tested directly (see
 * runtime/spu/tests/test_spu_helpers.c).
 *
 * Each helper is `static inline u128 spu_<mnemonic>(...)`. Naming, lane
 * widths and big-endian conventions match runtime/spu/spu_context.h.
 */

#ifndef SPU_HELPERS_H
#define SPU_HELPERS_H

#include "spu_context.h"
#include <string.h>
#include <math.h>
#include "../ppu/ps3_fma.h"   /* correctly rounded fma without hardware FMA */

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _MSC_VER
#include <intrin.h>
static inline int spu_clz32(uint32_t x) {
    unsigned long idx;
    if (!x) return 32;
    _BitScanReverse(&idx, x);
    return 31 - (int)idx;
}
#else
static inline int spu_clz32(uint32_t x) { return x ? __builtin_clz(x) : 32; }
#endif

/* Architectural SPU barrier -- the lifted `sync`/`dsync`/`syncc` emission.
 * SPU ISA v1.2 §13 (+ the per-instruction pages): order all earlier LS and
 * channel accesses before later ones; LS must be consistent "if it were\n * observed by another entity" (Table 13-6 is exactly this runtime's
 * host-thread producer -> SPU consumer handoff). A no-op is neither a
 * compiler nor a CPU barrier -- MSVC at /O2 may reorder plain LS accesses
 * across an empty statement (the PPU twin of this bug is LESSONS #11d). A
 * full fence: the locked exchange forces total order and is opaque to the
 * optimizer. */
#ifdef _MSC_VER
static inline void spu_arch_fence(void) { long spu_fence_tmp = 0; _InterlockedExchange(&spu_fence_tmp, 1); }
#else
static inline void spu_arch_fence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#endif

/* SPU byte position -> our _u8 index.
 * Our u128 is HOST-NATIVE little-endian (_u32[i]=SPU word i as a value via
 * spu_ls_read128's big-endian load), so within each 4-byte word the _u8[]
 * bytes are reversed vs SPU big-endian byte order. Any op defined in terms of
 * SPU *byte positions* (quadword byte rotates/shifts, gen-controls, shuffle
 * insertion) must map SPU byte P to our index W(P). Word-aligned operations
 * are unaffected (W is identity modulo the within-word reversal). */
#define SPU_W(P) (((P) & ~3) | (3 - ((P) & 3)))

#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
#include <arm_neon.h>
/* NEON forms of the hot integer ops. Each scalar definition stays as spu_X_ref
 * (tests/test_spu_int_neon.c compares them). */
static inline uint32x4_t spu__ld(u128 a) { return vld1q_u32(a._u32); }
static inline u128 spu__st(uint32x4_t v) { u128 r; vst1q_u32(r._u32, v); return r; }
/* Byte permute in SPU byte order: result SPU byte i = a's SPU byte I[i], or 0
 * when I[i] >= 16. SPU byte P is host byte P^3, so the host-order table index
 * is rev32(I) ^ 3 (out-of-range stays out of range). */
static inline u128 spu__perm(u128 a, uint8x16_t I) {
    uint8x16_t ih = veorq_u8(vrev32q_u8(I), vdupq_n_u8(3));
    u128 r; vst1q_u8(r._u8, vqtbl1q_u8(vld1q_u8(a._u8), ih)); return r;
}
static inline uint8x16_t spu__iota(void) {
    static const uint8_t k[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
    return vld1q_u8(k);
}
#endif
/* x86-64 (SSE4.1) forms of the same ops: the NEON ones have no x86 twin, and the scalar byte
 * loops (rotqby & co. are 16 byte moves each) were most of the lifted SPU code's time on x86 --
 * a Bink video decoder ran at 6-7 fps. The per-lane variable shifts (shl/rot/rotm/rotma) also
 * need AVX2 (vpsllvd & co.) and keep the scalar form without it. Each stays bit-identical to
 * spu_X_ref (tests/test_spu_int_x86.c). */
#if !defined(__ARM_NEON) && defined(__SSE4_1__) && \
    !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
#define SPU_X86 1
#include <immintrin.h>
#define SPU__XI static inline __attribute__((always_inline))
SPU__XI __m128i spu__xl(u128 a) { __m128i v; memcpy(&v, &a, 16); return v; }
SPU__XI u128 spu__xs(__m128i v) { u128 r; memcpy(&r, &v, 16); return r; }
/* Host lane h holds SPU byte h^3. ir[h] = the SPU source byte for the result's SPU byte h^3
 * (>= 16 unsigned: zero); the host table index is ir ^ 3, bit 7 set for zero. */
SPU__XI u128 spu__xperm(u128 a, __m128i ir) {
    const __m128i oob = _mm_cmpeq_epi8(_mm_max_epu8(ir, _mm_set1_epi8(16)), ir);
    return spu__xs(_mm_shuffle_epi8(spu__xl(a), _mm_or_si128(_mm_xor_si128(ir, _mm_set1_epi8(3)), oob)));
}
/* SPU byte index of each host lane: rev32(0..15). */
SPU__XI __m128i spu__xiota(void) { return _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12); }
SPU__XI __m128i spu__xshl(int sh) { return _mm_add_epi8(spu__xiota(), _mm_set1_epi8((char)sh)); }   /* bytes left  */
SPU__XI __m128i spu__xrot(int sh) {                                                                    /* rotate left */
    return _mm_and_si128(_mm_add_epi8(spu__xiota(), _mm_set1_epi8((char)sh)), _mm_set1_epi8(15));
}
SPU__XI __m128i spu__xshr(int sh) { return _mm_sub_epi8(spu__xiota(), _mm_set1_epi8((char)sh)); }   /* bytes right */
SPU__XI __m128i spu__xflip(__m128i x) { return _mm_xor_si128(x, _mm_set1_epi32((int)0x80000000u)); } /* unsigned cmp */
/* The quadword shifted left (xshlqb) or right (xshrqb) by 0..7 bits. Word lanes are in SPU
 * order, lane 0 the most significant, so a lane takes the bits that cross in from the next lane
 * (`nb`: that lane, or 0 past the end, or lane 0 again for a rotate) or from the previous one. A
 * count of 32 makes _mm_sll/_mm_srl give 0, so a zero shift needs no branch. The scalar forms
 * build the value from two 64-bit halves and store it back a word at a time, and the next load
 * of it waits on those four stores. */
SPU__XI __m128i spu__xshlqb(__m128i v, __m128i nb, int sh) {
    return _mm_or_si128(_mm_sll_epi32(v, _mm_cvtsi32_si128(sh)), _mm_srl_epi32(nb, _mm_cvtsi32_si128(32 - sh)));
}
SPU__XI __m128i spu__xshrqb(__m128i v, int sh) {
    return _mm_or_si128(_mm_srl_epi32(v, _mm_cvtsi32_si128(sh)),
                        _mm_sll_epi32(_mm_slli_si128(v, 4), _mm_cvtsi32_si128(32 - sh)));
}
#else
#define SPU_X86 0
#endif


/* Integer ops with a NEON form further down (end of file); the scalar definitions are
 * spu_X_ref, checked against the NEON forms by tests/test_spu_int_neon.c. */
static inline u128 spu_absdb(u128 a, u128 b);
static inline u128 spu_avgb(u128 a, u128 b);
static inline u128 spu_ceqb(u128 a, u128 b);
static inline u128 spu_cgtb(u128 a, u128 b);
static inline u128 spu_clgtb(u128 a, u128 b);
static inline u128 spu_ceqh(u128 a, u128 b);
static inline u128 spu_cgth(u128 a, u128 b);
static inline u128 spu_clgth(u128 a, u128 b);
static inline u128 spu_ah(u128 a, u128 b);
static inline u128 spu_sfh(u128 a, u128 b);
static inline u128 spu_shlh(u128 a, u128 b);
static inline u128 spu_roth(u128 a, u128 b);
static inline u128 spu_rothm(u128 a, u128 b);
static inline u128 spu_rothma(u128 a, u128 b);
static inline u128 spu_shl(u128 a, u128 b);
static inline u128 spu_rot(u128 a, u128 b);
static inline u128 spu_rotm(u128 a, u128 b);
static inline u128 spu_rotma(u128 a, u128 b);
static inline u128 spu_cg(u128 a, u128 b);
static inline u128 spu_bg(u128 a, u128 b);
static inline u128 spu_mpy(u128 a, u128 b);
static inline u128 spu_mpyu(u128 a, u128 b);
static inline u128 spu_mpyh(u128 a, u128 b);
static inline u128 spu_mpyhh(u128 a, u128 b);
static inline u128 spu_mpyhhu(u128 a, u128 b);
static inline u128 spu_mpys(u128 a, u128 b);
static inline u128 spu_sumb(u128 a, u128 b);
static inline u128 spu_ceqbi(u128 a, int32_t imm);
static inline u128 spu_cgtbi(u128 a, int32_t imm);
static inline u128 spu_clgtbi(u128 a, int32_t imm);
static inline u128 spu_ceqhi(u128 a, int32_t imm);
static inline u128 spu_cgthi(u128 a, int32_t imm);
static inline u128 spu_clgthi(u128 a, int32_t imm);
static inline u128 spu_ahi(u128 a, int32_t imm);
static inline u128 spu_sfhi(u128 a, int32_t imm);
static inline u128 spu_mpyi(u128 a, int32_t imm);
static inline u128 spu_mpyui(u128 a, int32_t imm);
static inline u128 spu_rothi(u128 a, int sh);
static inline u128 spu_roti(u128 a, int sh);
static inline u128 spu_rotmahi(u128 a, int i7);
static inline u128 spu_rotmai(u128 a, int i7);
static inline u128 spu_mpya(u128 a, u128 b, u128 c);
static inline u128 spu_mpyhha(u128 a, u128 b, u128 t);
static inline u128 spu_mpyhhau(u128 a, u128 b, u128 t);
static inline u128 spu_addx(u128 a, u128 b, u128 t);
static inline u128 spu_sfx(u128 a, u128 b, u128 t);
static inline u128 spu_cgx(u128 a, u128 b, u128 t);
static inline u128 spu_bgx(u128 a, u128 b, u128 t);
static inline u128 spu_cntb(u128 a);
static inline u128 spu_xsbh(u128 a);
static inline u128 spu_xshw(u128 a);
static inline u128 spu_clz(u128 a);
static inline u128 spu_xswd(u128 a);
static inline u128 spu_orx(u128 a);
static inline u128 spu_gb(u128 a);
static inline u128 spu_gbh(u128 a);
static inline u128 spu_gbb(u128 a);
static inline u128 spu_fsm(u128 a);
static inline u128 spu_fsmh(u128 a);
static inline u128 spu_fsmb(u128 a);

/* ---- constructors ---- */
static inline u128 spu_splat_u32(uint32_t v) {
    u128 r; r._u32[0]=v; r._u32[1]=v; r._u32[2]=v; r._u32[3]=v; return r;
}
/* Link register value for brsl/bisl/bisled: the SPU writes the return address
 * into the PREFERRED word (word 0) and ZEROS the other three slots (matches
 * RPCS3 v128::from32r, SPUInterpreter.cpp BRSL). Splatting it (the old bug)
 * corrupts any code that saves/reloads/operates on the full 128-bit link. */
/* An SPU instruction the lifter could not translate. It emits a bare comment,
 * so an unsupported opcode on a live path silently does NOTHING and the guest
 * computes garbage from there on -- which surfaces much later as a wild DMA or
 * atomic address with no hint of where it came from. Most of these are data
 * embedded in .text that never executes; this fires only if one actually runs.
 * One line per site. */
static inline void spu_unsupported(uint32_t pc, const char* mnemonic)
{
    static int warned;
    if (warned < 64) {
        warned++;
        fprintf(stderr, "[spu] UNSUPPORTED %s at LS 0x%05X -- executed, "
                        "result is wrong from here\n", mnemonic, pc);
        fflush(stderr);
    }
}

static inline u128 spu_link(uint32_t addr) {
    u128 r; r._u32[0]=addr; r._u32[1]=0; r._u32[2]=0; r._u32[3]=0; return r;
}
/* Preferred-slot scalar: value in word 0, remaining slots ZERO. CBEA's scalar
 * channel convention -- rchcnt returns the count this way (RPCS3 measured
 * {1,0,0,0} where the old splat gave {1,1,1,1}). Same bug class as spu_link. */
static inline u128 spu_pref_u32(uint32_t v) {
    u128 r; r._u32[0]=v; r._u32[1]=0; r._u32[2]=0; r._u32[3]=0; return r;
}
static inline u128 spu_splat_u16(uint16_t v) {
    u128 r; for (int i=0;i<8;i++) r._u16[i]=v; return r;
}
static inline u128 spu_splat_u8(uint8_t v) {
    u128 r; for (int i=0;i<16;i++) r._u8[i]=v; return r;
}
static inline u128 spu_zero(void) { u128 r; memset(&r,0,sizeof r); return r; }

/* ---- integer arithmetic (SIMD) ---- */
static inline u128 spu_a_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]+b._u32[i]; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_a(u128 a, u128 b) {
    return spu__st(vaddq_u32(spu__ld(a), spu__ld(b)));
}
#elif SPU_X86
static inline u128 spu_a(u128 a, u128 b) {
    return spu__xs(_mm_add_epi32(spu__xl(a), spu__xl(b)));
}
#else
static inline u128 spu_a(u128 a, u128 b) { return spu_a_ref(a, b); }
#endif
static inline u128 spu_sf_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=b._u32[i]-a._u32[i]; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_sf(u128 a, u128 b) {
    return spu__st(vsubq_u32(spu__ld(b), spu__ld(a)));
}
#elif SPU_X86
static inline u128 spu_sf(u128 a, u128 b) {
    return spu__xs(_mm_sub_epi32(spu__xl(b), spu__xl(a)));
}
#else
static inline u128 spu_sf(u128 a, u128 b) { return spu_sf_ref(a, b); }
#endif
static inline u128 spu_ah_ref(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]+b._u16[i]; return r; }
static inline u128 spu_sfh_ref(u128 a, u128 b){ u128 r; for(int i=0;i<8;i++) r._u16[i]=b._u16[i]-a._u16[i]; return r; }
static inline u128 spu_ai_ref(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]+(uint32_t)imm; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_ai(u128 a, int32_t imm) {
    return spu__st(vaddq_u32(spu__ld(a), vdupq_n_u32((uint32_t)imm)));
}
#elif SPU_X86
static inline u128 spu_ai(u128 a, int32_t imm) {
    return spu__xs(_mm_add_epi32(spu__xl(a), _mm_set1_epi32(imm)));
}
#else
static inline u128 spu_ai(u128 a, int32_t imm) { return spu_ai_ref(a, imm); }
#endif
static inline u128 spu_ahi_ref(u128 a, int32_t imm){ u128 r; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]+(uint16_t)imm; return r; }
static inline u128 spu_sfi_ref(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)imm-a._u32[i]; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_sfi(u128 a, int32_t imm) {
    return spu__st(vsubq_u32(vdupq_n_u32((uint32_t)imm), spu__ld(a)));
}
#elif SPU_X86
static inline u128 spu_sfi(u128 a, int32_t imm) {
    return spu__xs(_mm_sub_epi32(_mm_set1_epi32(imm), spu__xl(a)));
}
#else
static inline u128 spu_sfi(u128 a, int32_t imm) { return spu_sfi_ref(a, imm); }
#endif
static inline u128 spu_sfhi_ref(u128 a, int32_t imm){ u128 r; for(int i=0;i<8;i++) r._u16[i]=(uint16_t)imm-a._u16[i]; return r; }

/* ---- multiply (low halfword of each word × ... -> 32-bit, per SPU mpy) ----
 * Sub-lane indexing assumes a little-endian host (matches the recompiler's
 * target). The "low halfword of word i" in SPU BE semantics is _s16[2i] on
 * an LE host (NOT _s16[2i+1], which would be correct on a BE host). */
static inline u128 spu_mpy_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[i*2]*(int32_t)b._s16[i*2]; return r; }
/* mpya: 16x16 signed multiply of low halves + add rc (per word, RRR form). */
static inline u128 spu_mpya_ref(u128 a, u128 b, u128 c) { u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[i*2]*(int32_t)b._s16[i*2]+c._s32[i]; return r; }
/* sfx: extended subtract rb-ra-1+carry; carry-in = low bit of old rt (RT is 3rd src). */
static inline u128 spu_sfx_ref(u128 a, u128 b, u128 t) { u128 r; for(int i=0;i<4;i++) r._u32[i]=b._u32[i]+~a._u32[i]+(t._u32[i]&1u); return r; }
static inline u128 spu_mpyu_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)a._u16[i*2]*(uint32_t)b._u16[i*2]; return r; }
static inline u128 spu_mpyi_ref(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[i*2]*(int16_t)imm; return r; }

/* ---- bitwise logic (whole 128 bits) ---- */
static inline u128 spu_and_ref(u128 a, u128 b) { u128 r; r._u64[0]=a._u64[0]&b._u64[0]; r._u64[1]=a._u64[1]&b._u64[1]; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_and(u128 a, u128 b) {
    return spu__st(vandq_u32(spu__ld(a), spu__ld(b)));
}
#elif SPU_X86
static inline u128 spu_and(u128 a, u128 b) {
    return spu__xs(_mm_and_si128(spu__xl(a), spu__xl(b)));
}
#else
static inline u128 spu_and(u128 a, u128 b) { return spu_and_ref(a, b); }
#endif
static inline u128 spu_or_ref(u128 a, u128 b)  { u128 r; r._u64[0]=a._u64[0]|b._u64[0]; r._u64[1]=a._u64[1]|b._u64[1]; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_or(u128 a, u128 b) {
    return spu__st(vorrq_u32(spu__ld(a), spu__ld(b)));
}
#elif SPU_X86
static inline u128 spu_or(u128 a, u128 b) {
    return spu__xs(_mm_or_si128(spu__xl(a), spu__xl(b)));
}
#else
static inline u128 spu_or(u128 a, u128 b) { return spu_or_ref(a, b); }
#endif
static inline u128 spu_xor_ref(u128 a, u128 b) { u128 r; r._u64[0]=a._u64[0]^b._u64[0]; r._u64[1]=a._u64[1]^b._u64[1]; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_xor(u128 a, u128 b) {
    return spu__st(veorq_u32(spu__ld(a), spu__ld(b)));
}
#elif SPU_X86
static inline u128 spu_xor(u128 a, u128 b) {
    return spu__xs(_mm_xor_si128(spu__xl(a), spu__xl(b)));
}
#else
static inline u128 spu_xor(u128 a, u128 b) { return spu_xor_ref(a, b); }
#endif
static inline u128 spu_nand(u128 a, u128 b){ u128 r; r._u64[0]=~(a._u64[0]&b._u64[0]); r._u64[1]=~(a._u64[1]&b._u64[1]); return r; }
static inline u128 spu_nor(u128 a, u128 b) { u128 r; r._u64[0]=~(a._u64[0]|b._u64[0]); r._u64[1]=~(a._u64[1]|b._u64[1]); return r; }
static inline u128 spu_andc(u128 a, u128 b){ u128 r; r._u64[0]=a._u64[0]&~b._u64[0]; r._u64[1]=a._u64[1]&~b._u64[1]; return r; }
static inline u128 spu_orc(u128 a, u128 b) { u128 r; r._u64[0]=a._u64[0]|~b._u64[0]; r._u64[1]=a._u64[1]|~b._u64[1]; return r; }
static inline u128 spu_andi_ref(u128 a, int32_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]&(uint32_t)imm; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_andi(u128 a, int32_t imm) {
    return spu__st(vandq_u32(spu__ld(a), vdupq_n_u32((uint32_t)imm)));
}
#elif SPU_X86
static inline u128 spu_andi(u128 a, int32_t imm) {
    return spu__xs(_mm_and_si128(spu__xl(a), _mm_set1_epi32(imm)));
}
#else
static inline u128 spu_andi(u128 a, int32_t imm) { return spu_andi_ref(a, imm); }
#endif
static inline u128 spu_ori_ref(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]|(uint32_t)imm; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_ori(u128 a, int32_t imm) {
    return spu__st(vorrq_u32(spu__ld(a), vdupq_n_u32((uint32_t)imm)));
}
#elif SPU_X86
static inline u128 spu_ori(u128 a, int32_t imm) {
    return spu__xs(_mm_or_si128(spu__xl(a), _mm_set1_epi32(imm)));
}
#else
static inline u128 spu_ori(u128 a, int32_t imm) { return spu_ori_ref(a, imm); }
#endif
static inline u128 spu_xori_ref(u128 a, int32_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]^(uint32_t)imm; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_xori(u128 a, int32_t imm) {
    return spu__st(veorq_u32(spu__ld(a), vdupq_n_u32((uint32_t)imm)));
}
#elif SPU_X86
static inline u128 spu_xori(u128 a, int32_t imm) {
    return spu__xs(_mm_xor_si128(spu__xl(a), _mm_set1_epi32(imm)));
}
#else
static inline u128 spu_xori(u128 a, int32_t imm) { return spu_xori_ref(a, imm); }
#endif

/* ---- count leading zeros / population count per byte ---- */
static inline u128 spu_clz_ref(u128 a)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)spu_clz32(a._u32[i]); return r; }
static inline u128 spu_cntb_ref(u128 a) { u128 r; for(int i=0;i<16;i++){ uint8_t v=a._u8[i],c=0; while(v){c+=v&1;v>>=1;} r._u8[i]=c; } return r; }

/* ---- compares: all-ones / all-zeros per lane ---- */
static inline u128 spu_ceq_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._u32[i]==b._u32[i])?0xFFFFFFFFu:0; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_ceq(u128 a, u128 b) {
    return spu__st(vceqq_u32(spu__ld(a), spu__ld(b)));
}
#elif SPU_X86
static inline u128 spu_ceq(u128 a, u128 b) {
    return spu__xs(_mm_cmpeq_epi32(spu__xl(a), spu__xl(b)));
}
#else
static inline u128 spu_ceq(u128 a, u128 b) { return spu_ceq_ref(a, b); }
#endif
static inline u128 spu_ceqh_ref(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++) r._u16[i]=(a._u16[i]==b._u16[i])?0xFFFFu:0; return r; }
static inline u128 spu_ceqb_ref(u128 a, u128 b) { u128 r; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]==b._u8[i])?0xFFu:0; return r; }
static inline u128 spu_cgt_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._s32[i]>b._s32[i])?0xFFFFFFFFu:0; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_cgt(u128 a, u128 b) {
    return spu__st(vcgtq_s32(vreinterpretq_s32_u32(spu__ld(a)), vreinterpretq_s32_u32(spu__ld(b))));
}
#elif SPU_X86
static inline u128 spu_cgt(u128 a, u128 b) {
    return spu__xs(_mm_cmpgt_epi32(spu__xl(a), spu__xl(b)));
}
#else
static inline u128 spu_cgt(u128 a, u128 b) { return spu_cgt_ref(a, b); }
#endif
static inline u128 spu_cgth_ref(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++) r._u16[i]=(a._s16[i]>b._s16[i])?0xFFFFu:0; return r; }
static inline u128 spu_cgtb_ref(u128 a, u128 b) { u128 r; for(int i=0;i<16;i++) r._u8[i]=(a._s8[i]>b._s8[i])?0xFFu:0; return r; }
static inline u128 spu_clgt_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._u32[i]>b._u32[i])?0xFFFFFFFFu:0; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_clgt(u128 a, u128 b) {
    return spu__st(vcgtq_u32(spu__ld(a), spu__ld(b)));
}
#elif SPU_X86
static inline u128 spu_clgt(u128 a, u128 b) {
    return spu__xs(_mm_cmpgt_epi32(spu__xflip(spu__xl(a)), spu__xflip(spu__xl(b))));
}
#else
static inline u128 spu_clgt(u128 a, u128 b) { return spu_clgt_ref(a, b); }
#endif
static inline u128 spu_clgth_ref(u128 a, u128 b){ u128 r; for(int i=0;i<8;i++) r._u16[i]=(a._u16[i]>b._u16[i])?0xFFFFu:0; return r; }
static inline u128 spu_clgtb_ref(u128 a, u128 b){ u128 r; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]>b._u8[i])?0xFFu:0; return r; }
static inline u128 spu_ceqi_ref(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._s32[i]==imm)?0xFFFFFFFFu:0; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_ceqi(u128 a, int32_t imm) {
    return spu__st(vceqq_u32(spu__ld(a), vdupq_n_u32((uint32_t)imm)));
}
#elif SPU_X86
static inline u128 spu_ceqi(u128 a, int32_t imm) {
    return spu__xs(_mm_cmpeq_epi32(spu__xl(a), _mm_set1_epi32(imm)));
}
#else
static inline u128 spu_ceqi(u128 a, int32_t imm) { return spu_ceqi_ref(a, imm); }
#endif
static inline u128 spu_cgti_ref(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._s32[i]>imm)?0xFFFFFFFFu:0; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_cgti(u128 a, int32_t imm) {
    return spu__st(vcgtq_s32(vreinterpretq_s32_u32(spu__ld(a)), vdupq_n_s32(imm)));
}
#elif SPU_X86
static inline u128 spu_cgti(u128 a, int32_t imm) {
    return spu__xs(_mm_cmpgt_epi32(spu__xl(a), _mm_set1_epi32(imm)));
}
#else
static inline u128 spu_cgti(u128 a, int32_t imm) { return spu_cgti_ref(a, imm); }
#endif
static inline u128 spu_clgti_ref(u128 a, int32_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(a._u32[i]>(uint32_t)imm)?0xFFFFFFFFu:0; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_clgti(u128 a, int32_t imm) {
    return spu__st(vcgtq_u32(spu__ld(a), vdupq_n_u32((uint32_t)imm)));
}
#elif SPU_X86
static inline u128 spu_clgti(u128 a, int32_t imm) {
    return spu__xs(_mm_cmpgt_epi32(spu__xflip(spu__xl(a)), spu__xflip(_mm_set1_epi32(imm))));
}
#else
static inline u128 spu_clgti(u128 a, int32_t imm) { return spu_clgti_ref(a, imm); }
#endif

/* ---- select / shuffle ---- */
static inline u128 spu_selb_ref(u128 a, u128 b, u128 c) {
    u128 r;
    r._u64[0]=(a._u64[0]&~c._u64[0])|(b._u64[0]&c._u64[0]);
    r._u64[1]=(a._u64[1]&~c._u64[1])|(b._u64[1]&c._u64[1]);
    return r;
}
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_selb(u128 a, u128 b, u128 c) {
    return spu__st(vbslq_u32(spu__ld(c), spu__ld(b), spu__ld(a)));
}
#elif SPU_X86
static inline u128 spu_selb(u128 a, u128 b, u128 c) {
    const __m128i m = spu__xl(c); return spu__xs(_mm_or_si128(_mm_andnot_si128(m, spu__xl(a)), _mm_and_si128(m, spu__xl(b))));
}
#else
static inline u128 spu_selb(u128 a, u128 b, u128 c) { return spu_selb_ref(a, b, c); }
#endif
/* shufb special selectors per Cell BE ISA:
 *   sel & 0xE0 == 0xE0 -> 0x80
 *   sel & 0xC0 == 0xC0 -> 0xFF
 *   sel & 0xC0 == 0x80 -> 0x00
 *   otherwise           -> concat{a,b}[sel & 0x1F] */
#if defined(__SSE4_1__)
#include <smmintrin.h>
/* pshufb version: one of the hottest SPU ops (~11% of GH3's FMOD mixer task
 * as the byte loop). SPU byte P lives at host byte SPU_W(P), i.e. the bytes
 * of each 32-bit word reversed. No byte swaps are needed: the control byte for
 * result SPU byte t sits at host byte t^3, which is where that result byte
 * goes, so C is used as it is; the source SPU byte s is host byte s^3 of A or
 * B, so the pshufb index is (sel & 0x0F) ^ 3.
 * pshufb reads only bits 0-3 of its index (bit 7 zeroes the byte, which the
 * special blend below overwrites), and blendv selects on bit 7: so the index
 * is C ^ 3 with no mask, and bit 4 (B instead of A) is moved to bit 7 by a
 * 16-bit shift (bits crossing into the next byte land below its bit 7). The
 * special selectors (C bit 7 set) come from one lookup on the top nibble.
 * 9 vector operations against 15 for swap / select / swap back (clang -O2 -msse4.1). */
static inline u128 spu_shufb(u128 a, u128 b, u128 c) {
#if SPU_X86 && defined(PS3RECOMP_SPU_VECTOR_LOOKUP) && defined(__AVX512BW__) && defined(__AVX512VBMI__) && defined(__AVX512VL__)
    const __m128i A=spu__xl(a),B=spu__xl(b),C=spu__xl(c);
    /* SPU bytes are reversed inside each host word. The selector already
       occupies its destination byte, only the source index needs XOR 3. */
    const __m128i r=_mm_permutex2var_epi8(A,_mm_xor_si128(C,_mm_set1_epi8(3)),B);
    const __m128i top=_mm_and_si128(_mm_srli_epi16(C,5),_mm_set1_epi8(7));
    const __m128i table=_mm_setr_epi8(0,0,0,0,0,0,-1,-128,0,0,0,0,0,0,0,0);
    return spu__xs(_mm_mask_shuffle_epi8(r,_mm_movepi8_mask(C),table,top));
#else
    __m128i A, B, C; memcpy(&A, &a, 16); memcpy(&B, &b, 16); memcpy(&C, &c, 16);
    const __m128i idx = _mm_xor_si128(C, _mm_set1_epi8(0x03));
    __m128i r = _mm_blendv_epi8(_mm_shuffle_epi8(A, idx), _mm_shuffle_epi8(B, idx), _mm_slli_epi16(C, 3));
    /* Special selectors by the top three bits: 10x -> 0x00, 110 -> 0xFF, 111 -> 0x80. */
    const __m128i tab = _mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, (char)0xFF, (char)0xFF, (char)0x80, (char)0x80);
    const __m128i hi = _mm_and_si128(_mm_srli_epi16(C, 4), _mm_set1_epi8(0x0F));
    r = _mm_blendv_epi8(r, _mm_shuffle_epi8(tab, hi), C);
    u128 out; memcpy(&out, &r, 16); return out;
#endif
}
#elif defined(__ARM_NEON)
#include <arm_neon.h>
/* NEON version: tbl over the 32-byte {a,b} concatenation. SPU byte P lives at
 * host byte P^3 (each word's bytes reversed), so rev32 into SPU order,
 * select, and rev32 back. */
static inline u128 spu_shufb(u128 a, u128 b, u128 c) {
    uint8x16x2_t t;
    t.val[0] = vrev32q_u8(vld1q_u8(a._u8));
    t.val[1] = vrev32q_u8(vld1q_u8(b._u8));
    const uint8x16_t C = vrev32q_u8(vld1q_u8(c._u8));
    uint8x16_t r = vqtbl2q_u8(t, vandq_u8(C, vdupq_n_u8(0x1F)));
    /* Special selectors: 10x -> 0x00, 110 -> 0xFF, 111 -> 0x80. */
    const uint8x16_t m80 = vtstq_u8(C, vdupq_n_u8(0x80));
    const uint8x16_t mC0 = vceqq_u8(vandq_u8(C, vdupq_n_u8(0xC0)), vdupq_n_u8(0xC0));
    const uint8x16_t mE0 = vceqq_u8(vandq_u8(C, vdupq_n_u8(0xE0)), vdupq_n_u8(0xE0));
    const uint8x16_t special = vbslq_u8(mE0, vdupq_n_u8(0x80), mC0);
    r = vrev32q_u8(vbslq_u8(m80, special, r));
    u128 out; vst1q_u8(out._u8, r); return out;
}
#endif
#if defined(__SSE4_1__) || defined(__ARM_NEON)
/* The byte loop stays as the reference (tests/test_spu_shufb.c checks both). */
static inline u128 spu_shufb_ref(u128 a, u128 b, u128 c) {
    /* shufb is defined on SPU byte positions. Our u128 is host-native LE, so SPU
     * byte P lives at _u8[SPU_W(P)]; map every access (the concat source, the
     * control, and the result) through SPU_W so a control supplied as an immediate
     * (ila/il) or an LS-loaded constant -- already in true SPU byte order -- is
     * interpreted correctly. The cbd/chd/cwd/cdd generators below produce true
     * SPU-byte-order selectors to match. */
    uint8_t cat[32];
    for (int j=0;j<16;j++) cat[j]    = a._u8[SPU_W(j)];   /* concat SPU byte j  = a SPU byte j */
    for (int j=0;j<16;j++) cat[16+j] = b._u8[SPU_W(j)];   /* concat SPU byte 16+j = b SPU byte j */
    u128 r;
    for (int t=0;t<16;t++) {                              /* result SPU byte t */
        uint8_t s = c._u8[SPU_W(t)];                      /* control SPU byte t */
        uint8_t v;
        if      ((s & 0xE0)==0xE0) v=0x80;
        else if ((s & 0xC0)==0xC0) v=0xFF;
        else if ((s & 0xC0)==0x80) v=0x00;
        else                       v=cat[s & 0x1F];       /* concat SPU byte (s & 0x1F) */
        r._u8[SPU_W(t)] = v;
    }
    return r;
}
#else
static inline u128 spu_shufb(u128 a, u128 b, u128 c) {
    /* shufb is defined on SPU byte positions. Our u128 is host-native LE, so SPU
     * byte P lives at _u8[SPU_W(P)]; map every access (the concat source, the
     * control, and the result) through SPU_W so a control supplied as an immediate
     * (ila/il) or an LS-loaded constant -- already in true SPU byte order -- is
     * interpreted correctly. The cbd/chd/cwd/cdd generators below produce true
     * SPU-byte-order selectors to match. */
    uint8_t cat[32];
    for (int j=0;j<16;j++) cat[j]    = a._u8[SPU_W(j)];   /* concat SPU byte j  = a SPU byte j */
    for (int j=0;j<16;j++) cat[16+j] = b._u8[SPU_W(j)];   /* concat SPU byte 16+j = b SPU byte j */
    u128 r;
    for (int t=0;t<16;t++) {                              /* result SPU byte t */
        uint8_t s = c._u8[SPU_W(t)];                      /* control SPU byte t */
        uint8_t v;
        if      ((s & 0xE0)==0xE0) v=0x80;
        else if ((s & 0xC0)==0xC0) v=0xFF;
        else if ((s & 0xC0)==0x80) v=0x00;
        else                       v=cat[s & 0x1F];       /* concat SPU byte (s & 0x1F) */
        r._u8[SPU_W(t)] = v;
    }
    return r;
}
#define spu_shufb_ref spu_shufb
#endif

/* ---- shift / rotate immediate (word lanes) ---- */
static inline u128 spu_shli(u128 a, int sh)  { u128 r; sh&=0x3F; for(int i=0;i<4;i++) r._u32[i]=(sh>31)?0:(a._u32[i]<<sh); return r; }
static inline u128 spu_shlhi(u128 a, int sh) { u128 r; sh&=0x1F; for(int i=0;i<8;i++) r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]<<sh); return r; }
static inline u128 spu_roti_ref(u128 a, int sh)  { u128 r; sh&=31; for(int i=0;i<4;i++) r._u32[i]= sh ? ((a._u32[i]<<sh)|(a._u32[i]>>(32-sh))) : a._u32[i]; return r; }
static inline u128 spu_rothi_ref(u128 a, int sh) { u128 r; sh&=15; for(int i=0;i<8;i++) r._u16[i]=(uint16_t)((a._u16[i]<<sh)|(a._u16[i]>>(16-sh))); return r; }
static inline u128 spu_rotmi(u128 a, int i7)  { u128 r; int sh=(0-i7)&0x3F; for(int i=0;i<4;i++) r._u32[i]=(sh>31)?0:(a._u32[i]>>sh); return r; }
static inline u128 spu_rotmai_ref(u128 a, int i7) { u128 r; int sh=(0-i7)&0x3F; for(int i=0;i<4;i++) r._s32[i]=(sh>31)?(a._s32[i]>>31):(a._s32[i]>>sh); return r; }
static inline u128 spu_rotmhi(u128 a, int i7) { u128 r; int sh=(0-i7)&0x1F; for(int i=0;i<8;i++) r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]>>sh); return r; }
static inline u128 spu_shlqbyi_ref(u128 a, int sh) { u128 r=spu_zero(); sh&=0x1F; for(int i=0;i<16;i++){ int s=i+sh; if(s<16) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_shlqbyi(u128 a, int sh) {
    return spu__perm(a, vaddq_u8(spu__iota(), vdupq_n_u8((uint8_t)(sh & 0x1F))));
}
#elif SPU_X86
static inline u128 spu_shlqbyi(u128 a, int sh) {
    return spu__xperm(a, spu__xshl(sh & 0x1F));
}
#else
static inline u128 spu_shlqbyi(u128 a, int sh) { return spu_shlqbyi_ref(a, sh); }
#endif
static inline u128 spu_rotqbyi_ref(u128 a, int sh) { u128 r; sh&=0x0F; for(int i=0;i<16;i++) r._u8[SPU_W(i)]=a._u8[SPU_W((i+sh)&0x0F)]; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_rotqbyi(u128 a, int sh) {
    return spu__perm(a, vandq_u8(vaddq_u8(spu__iota(), vdupq_n_u8((uint8_t)sh)), vdupq_n_u8(15)));
}
#elif SPU_X86
static inline u128 spu_rotqbyi(u128 a, int sh) {
    return spu__xperm(a, spu__xrot(sh));
}
#else
static inline u128 spu_rotqbyi(u128 a, int sh) { return spu_rotqbyi_ref(a, sh); }
#endif
/* Bit-level quadword shifts/rotates operate on the WHOLE 128-bit big-endian
 * value. Our _u64[0]/_u64[1] are word-SCRAMBLED (host-LE: _u64[0] = word0 |
 * word1<<32, but SPU's MS half is word0<<32 | word1), so native shifts on them
 * corrupt any bits crossing a 32-bit boundary. Assemble the logical hi/lo halves
 * with _u32[0] as most-significant, shift, then disassemble. */
static inline u128 spu_shlqbii_ref(u128 a, int sh) { sh&=7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_rotqbii_ref(u128 a, int sh) { sh&=7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh)|(hi>>(64-sh));
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
#if SPU_X86
static inline u128 spu_shlqbii(u128 a, int sh) {
    const __m128i v = spu__xl(a);
    return spu__xs(spu__xshlqb(v, _mm_srli_si128(v, 4), sh & 7));
}
static inline u128 spu_rotqbii(u128 a, int sh) {
    const __m128i v = spu__xl(a);
    return spu__xs(spu__xshlqb(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(0, 3, 2, 1)), sh & 7));
}
#else
static inline u128 spu_shlqbii(u128 a, int sh) { return spu_shlqbii_ref(a, sh); }
static inline u128 spu_rotqbii(u128 a, int sh) { return spu_rotqbii_ref(a, sh); }
#endif

/* ---- SPU floating point --------------------------------------------------------------
 * Written from the Cell BE SPU ISA v1.2 (section 9 and the instruction pages).
 *
 * Single precision is "extended range" (section 9.1), not IEEE:
 *  - biased exponent 255 is an ordinary binade: no Inf, no NaN, and the largest magnitude is
 *    Smax = 0x7FFFFFFF = (2 - 2^-23) * 2^128;
 *  - biased exponent 0 is zero whatever the fraction (no denormals); any zero result is +0;
 *  - truncation (toward zero) is the only rounding mode;
 *  - a result above Smax saturates to +-Smax, one below Smin = 2^-126 becomes +0.
 * Each operation here takes its operands apart into sign, significand and power of two, computes
 * the exact result in integers (64/128-bit), and truncates once in spu__sf_pack. When one term is
 * so far below the other that it lies under the other's last bit, the exact sum is not formed:
 * its truncation is the dominant term's (same sign), or the dominant term less half its last bit
 * (opposite sign) -- which truncates to the same value as the exact result.
 *
 * Double precision (section 9.2) is IEEE with round-to-nearest (FPSCR rounding modes are not
 * modelled: fscrwr is ignored). Implementation choices the ISA leaves open, as the Cell makes
 * them: denormal operands are read as zero with their sign kept, and any NaN result is the
 * default QNaN 0x7FF8000000000000.
 * --------------------------------------------------------------------------------------- */

/* MSVC has no __int128 (CI builds Windows with clang-cl, which does): the
 * exact-float helpers below run the same math on an explicit hi/lo pair. */
#if defined(_MSC_VER)
#include <intrin.h>
typedef struct { uint64_t hi, lo; } spu__u128;
static inline spu__u128 spu__u128_from64(uint64_t v) { spu__u128 r; r.hi = 0; r.lo = v; return r; }
static inline spu__u128 spu__u128_shl(spu__u128 v, int n) {   /* n < 128; results here stay < 2^127 */
    if (n >= 64) { v.hi = v.lo << (n - 64); v.lo = 0; }
    else if (n > 0) { v.hi = (v.hi << n) | (v.lo >> (64 - n)); v.lo <<= n; }
    return v;
}
static inline spu__u128 spu__u128_add(spu__u128 a, spu__u128 b) {
    const uint64_t old = a.lo; a.hi += b.hi; a.lo += b.lo; if (a.lo < old) a.hi++; return a;
}
static inline spu__u128 spu__u128_sub(spu__u128 a, spu__u128 b) {   /* a >= b */
    const uint64_t old = a.lo; a.hi -= b.hi; a.lo -= b.lo; if (a.lo > old) a.hi--; return a;
}
static inline int spu__u128_eq(spu__u128 a, spu__u128 b) { return a.hi == b.hi && a.lo == b.lo; }
static inline int spu__u128_gt(spu__u128 a, spu__u128 b) { return a.hi > b.hi || (a.hi == b.hi && a.lo > b.lo); }
static inline int spu__u128_top(spu__u128 v) {                  /* floor(log2(v)), v != 0 */
    unsigned long i;
    if (v.hi) { _BitScanReverse64(&i, v.hi); return 64 + (int)i; }
    _BitScanReverse64(&i, v.lo); return (int)i;
}
/* (uint32_t)(sig >> (top - 23)) for top >= 23, else (uint32_t)(sig << (23 - top)) */
static inline uint32_t spu__u128_frac24(spu__u128 v, int top) {
    if (top >= 23) {
        const int n = top - 23;             /* 0..103; true result < 2^24 */
        if (n >= 64) return (uint32_t)(v.hi >> (n - 64));
        if (n == 0) return (uint32_t)v.lo;
        return (uint32_t)((v.hi << (64 - n)) | (v.lo >> n));
    }
    return (uint32_t)(v.lo << (23 - top));  /* top < 23 -> hi == 0 */
}
static inline uint32_t spu__sf_pack128(uint32_t sign, spu__u128 sig, int e2) {
    const int top = spu__u128_top(sig);     /* sig in [2^top, 2^(top+1)) */
    const int biased = top + e2 + 127;
    if (biased > 255) return sign | 0x7FFFFFFFu;
    if (biased < 1)   return 0;
    return sign | ((uint32_t)biased << 23) | (spu__u128_frac24(sig, top) & 0x7FFFFFu);
}
/* 64-bit-value entry point: sig < 2^64 (products and integer conversions). */
static inline uint32_t spu__sf_pack(uint32_t sign, uint64_t sig, int e2) {
    return spu__sf_pack128(sign, spu__u128_from64(sig), e2);
}
#else
/* Exact value sign * sig * 2^e2 (sig > 0) as an SPU single: keep the top 24 bits of sig
 * (truncation), then saturate above Smax / flush below Smin. */
static inline uint32_t spu__sf_pack(uint32_t sign, unsigned __int128 sig, int e2) {
    const uint64_t hi = (uint64_t)(sig >> 64), lo = (uint64_t)sig;
    const int top = hi ? 127 - __builtin_clzll(hi) : 63 - __builtin_clzll(lo);   /* sig in [2^top, 2^(top+1)) */
    const int biased = top + e2 + 127;
    if (biased > 255) return sign | 0x7FFFFFFFu;
    if (biased < 1)   return 0;
    const uint32_t m24 = top >= 23 ? (uint32_t)(sig >> (top - 23)) : (uint32_t)(sig << (23 - top));
    return sign | ((uint32_t)biased << 23) | (m24 & 0x7FFFFFu);
}
#endif
/* An SPU single as sig * 2^e2 with a 24-bit sig; returns 0 for zero (biased exponent 0). */
static inline int spu__sf_split(uint32_t x, uint32_t* sig, int* e2) {
    const uint32_t be = (x >> 23) & 0xFFu;
    if (!be) return 0;
    *sig = (x & 0x7FFFFFu) | 0x800000u;
    *e2 = (int)be - 150;                                   /* -127 bias, -23 for the integer sig */
    return 1;
}
/* Exact sum of two signed terms s1*m1*2^e1 + s2*m2*2^e2 (m1, m2 < 2^48, both nonzero), truncated. */
#if defined(_MSC_VER)
static inline uint32_t spu__sf_sum(uint32_t s1, uint64_t m1, int e1, uint32_t s2, uint64_t m2, int e2) {
    if (e1 < e2) { uint32_t ts = s1; s1 = s2; s2 = ts; uint64_t tm = m1; m1 = m2; m2 = tm; int te = e1; e1 = e2; e2 = te; }
    const int d = e1 - e2;                                 /* term 1 has the higher exponent */
    if (d > 79) {                                          /* term 2 < 2^(e1-31): below term 1's last bit */
        if (s1 == s2) return spu__sf_pack128(s1, spu__u128_from64(m1), e1);
        spu__u128 v = spu__u128_shl(spu__u128_from64(m1), 1); v.lo -= 1;   /* 2*m1 >= 2: no borrow */
        return spu__sf_pack128(s1, v, e1 - 1);
    }
    const spu__u128 a = spu__u128_shl(spu__u128_from64(m1), d), b = spu__u128_from64(m2);
    if (s1 == s2) return spu__sf_pack128(s1, spu__u128_add(a, b), e2);
    if (spu__u128_eq(a, b)) return 0;
    return spu__u128_gt(a, b) ? spu__sf_pack128(s1, spu__u128_sub(a, b), e2)
                              : spu__sf_pack128(s2, spu__u128_sub(b, a), e2);
}
#else
static inline uint32_t spu__sf_sum(uint32_t s1, uint64_t m1, int e1, uint32_t s2, uint64_t m2, int e2) {
    if (e1 < e2) { uint32_t ts = s1; s1 = s2; s2 = ts; uint64_t tm = m1; m1 = m2; m2 = tm; int te = e1; e1 = e2; e2 = te; }
    const int d = e1 - e2;                                 /* term 1 has the higher exponent */
    if (d > 79) {                                          /* term 2 < 2^(e1-31): below term 1's last bit */
        if (s1 == s2) return spu__sf_pack(s1, m1, e1);
        return spu__sf_pack(s1, ((unsigned __int128)m1 << 1) - 1, e1 - 1);
    }
    const unsigned __int128 a = (unsigned __int128)m1 << d, b = m2;   /* both at 2^e2, < 2^127 */
    if (s1 == s2) return spu__sf_pack(s1, a + b, e2);
    if (a == b) return 0;
    return a > b ? spu__sf_pack(s1, a - b, e2) : spu__sf_pack(s2, b - a, e2);
}
#endif
static inline uint32_t spu__fa_lane(uint32_t x, uint32_t y) {
    uint32_t mx, my; int ex, ey;
    const int nx = spu__sf_split(x, &mx, &ex), ny = spu__sf_split(y, &my, &ey);
    if (!nx) return ny ? y : 0;                            /* a nonzero single is already exact */
    if (!ny) return x;
    return spu__sf_sum(x & 0x80000000u, mx, ex, y & 0x80000000u, my, ey);
}
static inline uint32_t spu__fm_lane(uint32_t x, uint32_t y) {
    uint32_t mx, my; int ex, ey;
    if (!spu__sf_split(x, &mx, &ex) || !spu__sf_split(y, &my, &ey)) return 0;
    return spu__sf_pack((x ^ y) & 0x80000000u, (uint64_t)mx * my, ex + ey);
}
/* (+-a*b) + (+-c), the product exact and unbounded (fma page), one truncation. */
static inline uint32_t spu__fma_lane(uint32_t x, uint32_t y, uint32_t z, uint32_t negp, uint32_t negc) {
    uint32_t mx, my, mz; int ex, ey, ez;
    const int np = spu__sf_split(x, &mx, &ex) & spu__sf_split(y, &my, &ey);
    const int nz = spu__sf_split(z, &mz, &ez);
    const uint32_t sp = ((x ^ y) & 0x80000000u) ^ negp, sz = (z & 0x80000000u) ^ negc;
    if (!np) return nz ? (sz | (z & 0x7FFFFFFFu)) : 0;
    const uint64_t p = (uint64_t)mx * my;
    if (!nz) return spu__sf_pack(sp, p, ex + ey);
    return spu__sf_sum(sp, p, ex + ey, sz, mz, ez);
}
/* Fast path, exact by construction, for the common case where every operand is an ordinary
 * normal single (biased exponent 1..254): the value is formed in double precision and truncated
 * by masking the 29 low significand bits, which is truncation toward zero of the magnitude.
 *  - a product of two 24-bit significands is exact in double;
 *  - a sum is exact in double when the exponents differ by at most 29;
 *  - x*y + z through a double fma is rounded once at 53 bits; that rounding can only change the
 *    24-bit truncation when the double lands exactly on a 24-bit boundary (its 29 low bits all
 *    zero), so such lanes take the exact path.
 * Anything else -- zero, extended, or a result outside the normal range -- returns 0 here,
 * meaning "use the exact path". */
static inline int spu__sf_plain(uint32_t x) { const uint32_t e = (x >> 23) & 0xFFu; return e - 1u < 254u; }
static inline float spu__sf_f(uint32_t x) { float f; memcpy(&f, &x, 4); return f; }
/* d (finite, nonzero) truncated to a single; 0 if outside the normal single range or zero. */
static inline uint32_t spu__sf_from_d(double d, int boundary_check) {
    uint64_t u; memcpy(&u, &d, 8);
    const int e = (int)((u >> 52) & 0x7FFu) - 1023;
    if (e < -126 || e > 127) return 0;                     /* zero, denormal, or not a normal single */
    if (boundary_check && !(u & 0x1FFFFFFFull)) return 0;  /* possibly rounded onto the boundary */
    return (uint32_t)(u >> 32 & 0x80000000u) | ((uint32_t)(e + 127) << 23) | (uint32_t)((u >> 29) & 0x7FFFFFu);
}
static inline uint32_t spu__fa_fast(uint32_t x, uint32_t y) {
    if (!spu__sf_plain(x) || !spu__sf_plain(y)) return 0;
    const int d = (int)((x >> 23) & 0xFFu) - (int)((y >> 23) & 0xFFu);
    if (d > 29 || d < -29) return 0;
    return spu__sf_from_d((double)spu__sf_f(x) + (double)spu__sf_f(y), 0);
}
static inline uint32_t spu__fm_fast(uint32_t x, uint32_t y) {
    if (!spu__sf_plain(x) || !spu__sf_plain(y)) return 0;
    return spu__sf_from_d((double)spu__sf_f(x) * (double)spu__sf_f(y), 0);
}
static inline uint32_t spu__fma_fast(uint32_t x, uint32_t y, uint32_t z, uint32_t negp, uint32_t negc) {
    if (!spu__sf_plain(x) || !spu__sf_plain(y) || !spu__sf_plain(z)) return 0;
    const double p = (double)spu__sf_f(x ^ negp) * (double)spu__sf_f(y);      /* exact */
    return spu__sf_from_d(ps3_fma(1.0, p, (double)spu__sf_f(z ^ negc)), 1);
}
static inline uint32_t spu__fa_any(uint32_t x, uint32_t y) { const uint32_t f = spu__fa_fast(x, y); return f ? f : spu__fa_lane(x, y); }
static inline uint32_t spu__fm_any(uint32_t x, uint32_t y) { const uint32_t f = spu__fm_fast(x, y); return f ? f : spu__fm_lane(x, y); }
static inline uint32_t spu__fma_any(uint32_t x, uint32_t y, uint32_t z, uint32_t np, uint32_t nc) {
    const uint32_t f = spu__fma_fast(x, y, z, np, nc); return f ? f : spu__fma_lane(x, y, z, np, nc); }
#define SPU__SF_V2(name, expr) static inline u128 name(u128 a, u128 b) { u128 r; \
    for (int i = 0; i < 4; i++) { const uint32_t x = a._u32[i], y = b._u32[i]; r._u32[i] = (expr); } return r; }
#define SPU__SF_V3(name, expr) static inline u128 name(u128 a, u128 b, u128 c) { u128 r; \
    for (int i = 0; i < 4; i++) { const uint32_t x = a._u32[i], y = b._u32[i], z = c._u32[i]; r._u32[i] = (expr); } return r; }
/* Per-lane forms (fast path, else exact). */
SPU__SF_V2(spu__fa_s, spu__fa_any(x, y))
SPU__SF_V2(spu__fs_s, spu__fa_any(x, y ^ 0x80000000u))
SPU__SF_V2(spu__fm_s, spu__fm_any(x, y))
SPU__SF_V3(spu__fma_s,  spu__fma_any(x, y, z, 0, 0))
SPU__SF_V3(spu__fms_s,  spu__fma_any(x, y, z, 0, 0x80000000u))
SPU__SF_V3(spu__fnms_s, spu__fma_any(x, y, z, 0x80000000u, 0))
/* SPU_FLOAT_RZ on x86 (spu_float_mode_enter, runtime/spu/spu_channels.c): MXCSR at round toward
 * zero with flush-to-zero and denormals-are-zero while SPU code runs. g_spu_float_rz is set
 * before the first run that switches the mode, and with it every run does, so lifted code reads
 * the flag instead of MXCSR (see spu__xr_fa below). */
#define SPU_MXCSR_RZFZ 0xE040u   /* FTZ (bit 15), RC = 11 toward zero (bits 13-14), DAZ (bit 6) */
SPU_GATE int g_spu_float_rz = 0;
SPU_GATE SPU_ALIGN16 int32_t g_spu_rz_limit[4] = { -1, -1, -1, -1 };   /* see spu__xr_redo */
static inline void spu_float_rz_set(int on) {
    for (int i = 0; i < 4; i++) g_spu_rz_limit[i] = on ? 0x7F7FFFFE : -1;
    __atomic_store_n(&g_spu_float_rz, on, __ATOMIC_RELEASE);
}
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
/* Four lanes at a time, every lane exact, with no FPCR change. The host rounds to nearest (the
 * thread's default FPCR: RN, no flush-to-zero -- writing FPCR per op serializes, ~17 ns on an
 * M4); the SPU truncates. A result rounded to nearest is either the truncated one or one step
 * above it in magnitude, so all that is needed is whether it was rounded away from zero:
 *  - fa/fs in single precision: from Fast2Sum, one compare;
 *  - fm in single precision: an fma gives |x||y| - |s|, whose sign bit says "rounded away"
 *    (an exact zero is +0, a tiny negative error that underflows keeps its sign as -0);
 *  - fma in double precision: the product of two 24-bit significands is exact, the add rounds
 *    once at 53 bits (Fast2Sum compare again); one step toward zero at bit 53 before clearing
 *    the 29 low bits gives the truncation also when the sum was rounded onto a 24-bit boundary.
 * SPU zeros (biased exponent 0, any fraction) among the addends are made +0 before the op; a
 * zero factor is applied to the result instead, so zero times an extended-range word is a zero
 * product too. A result with biased exponent 0 is a zero (SPU results below 2^-126 flush; the
 * double is narrowed with round-to-odd, which cannot round a value below 2^-126 up to it), and
 * is +0. What remains for the per-lane path is a lane whose result is not below FLT_MAX in
 * magnitude: an extended-range operand (Inf/NaN on the host) or a result at or above the single
 * range -- extended range or saturated on the SPU.
 *
 * Inlining: the fast path is forced inline and the per-lane fix-up is kept out of line (noinline,
 * cold). Left to itself the compiler inlined the scalar fallback into spu__nv_fa/fma, found the
 * result too big, and called the whole helper out of line instead -- every fa/fm/fma became a
 * call with the operands moved through general registers (tests/bench/spu: fa 13.4 ns, fma
 * 27.8 ns per op, latency). */
#define SPU__NV_INLINE static inline __attribute__((always_inline))
#define SPU__NV_SLOW   static inline __attribute__((noinline, cold))
#define SPU__NV_SIGN   0x80000000u
/* all-ones in the lanes the SPU reads as zero (biased exponent 0): |x| < 2^-126 as one host
 * compare (facgt), which an extended-range word -- Inf or NaN here -- fails */
SPU__NV_INLINE uint32x4_t spu__nv_z(uint32x4_t x) {
    return vcaltq_f32(vreinterpretq_f32_u32(x), vdupq_n_f32(0x1p-126f));
}
/* r with every word of biased exponent 0 (zero, denormal) made +0 */
SPU__NV_INLINE uint32x4_t spu__nv_flush(uint32x4_t r) { return vbicq_u32(r, spu__nv_z(r)); }
/* the lanes a fast-path result stands for: magnitude below FLT_MAX (Inf and NaN fail) */
SPU__NV_INLINE uint32x4_t spu__nv_inrange(float32x4_t r) { return vcaltq_f32(r, vdupq_n_f32(0x1.fffffep127f)); }
SPU__NV_INLINE int spu__nv_all4(uint32x4_t m) { return vminvq_u32(m) == 0xFFFFFFFFu; }
SPU__NV_INLINE float32x4_t spu__nv_f(uint32x4_t x) { return vreinterpretq_f32_u32(x); }
SPU__NV_INLINE uint32x4_t spu__nv_u(float32x4_t x) { return vreinterpretq_u32_f32(x); }
/* The lanes of r not marked in ok, recomputed one by one (scalar fast path, else exact). They take
 * and return NEON vectors, not u128: a u128 travels in general registers, and merging that return
 * with the fast path's vector result kept every fa/fm/fma result in x-registers, with fmov round
 * trips, on the fast path too (fa 5.3 -> 9.8 ns). */
#define SPU__NV_LANES(v, m) uint32_t m[4]; vst1q_u32(m, v)
/* SPU_FLOATFIX_STATS=1: count why lanes reach the fix-ups (T-0014) and print the tally every
 * 2^24 lanes. Only the cold fix-ups count, so it costs nothing on the fast path; the counters
 * are one weak global shared by every TU that includes this header. */
enum { SPU_FF_ZX, SPU_FF_ZY, SPU_FF_EXT, SPU_FF_GAP, SPU_FF_RANGE, SPU_FF_BOUNDARY, SPU_FF_N };
__attribute__((weak)) uint64_t spu_floatfix_stats[3][SPU_FF_N];
__attribute__((weak)) uint64_t spu_floatfix_vectors[3];
__attribute__((weak)) int spu_floatfix_on = -1;
__attribute__((weak)) uint64_t spu_floatfix_lanes;
static inline __attribute__((cold, noinline)) void spu__ff_count(int op, int why) {
    static const char* const ops[3] = { "fa/fs", "fm", "fma/fms/fnms" };
    __atomic_fetch_add(&spu_floatfix_stats[op][why], 1, __ATOMIC_RELAXED);
    if ((__atomic_add_fetch(&spu_floatfix_lanes, 1, __ATOMIC_RELAXED) & 0xFFFFFF) != 0) return;
    uint64_t n = 0;
    for (int o = 0; o < 3; o++) for (int k = 0; k < SPU_FF_N; k++) n += __atomic_load_n(&spu_floatfix_stats[o][k], __ATOMIC_RELAXED);
    char buf[640]; int p = snprintf(buf, sizeof buf, "[spu-floatfix] %llu lanes:", (unsigned long long)n);
    for (int o = 0; o < 3; o++)
        p += snprintf(buf + p, sizeof buf - p, "  %s vec=%llu zero-a=%llu zero-b=%llu ext=%llu gap=%llu range=%llu boundary=%llu;",
                      ops[o], (unsigned long long)spu_floatfix_vectors[o],
                      (unsigned long long)spu_floatfix_stats[o][SPU_FF_ZX], (unsigned long long)spu_floatfix_stats[o][SPU_FF_ZY],
                      (unsigned long long)spu_floatfix_stats[o][SPU_FF_EXT], (unsigned long long)spu_floatfix_stats[o][SPU_FF_GAP],
                      (unsigned long long)spu_floatfix_stats[o][SPU_FF_RANGE], (unsigned long long)spu_floatfix_stats[o][SPU_FF_BOUNDARY]);
    fprintf(stderr, "%s\n", buf);
}
static inline int spu__ff_enabled(void) {
    int on = __atomic_load_n(&spu_floatfix_on, __ATOMIC_RELAXED);
    if (on < 0) { const char* e = getenv("SPU_FLOATFIX_STATS"); on = (e && e[0] == '1');
                  __atomic_store_n(&spu_floatfix_on, on, __ATOMIC_RELAXED); }
    return on;
}
static inline uint32_t spu__ff_be(uint32_t v) { return (v >> 23) & 0xFFu; }
static inline int spu__ff_why_fa(uint32_t x, uint32_t y);
static inline int spu__ff_why_fm(uint32_t x, uint32_t y);
static inline int spu__ff_why_fma(uint32_t x, uint32_t y, uint32_t z, uint32_t negp, uint32_t negc);
static inline __attribute__((cold, noinline)) void spu__ff_tally(int op, uint32x4_t ok, uint32x4_t a, uint32x4_t b,
                                                                  uint32x4_t c, uint32_t negp, uint32_t negc) {
    SPU__NV_LANES(ok, m); SPU__NV_LANES(a, x); SPU__NV_LANES(b, y); SPU__NV_LANES(c, z);
    __atomic_fetch_add(&spu_floatfix_vectors[op], 1, __ATOMIC_RELAXED);
    for (int i = 0; i < 4; i++) if (!m[i])
        spu__ff_count(op, op == 0 ? spu__ff_why_fa(x[i], y[i]) : op == 1 ? spu__ff_why_fm(x[i], y[i])
                                  : spu__ff_why_fma(x[i], y[i], z[i], negp, negc));
}
/* Why a fa/fs lane failed (y already sign-adjusted). zero-a/zero-b: operand 1/2 is zero;
 * ext: an operand is extended range; gap: exponents differ by more than 29; range: the
 * result is not a normal single. */
static inline int spu__ff_why_fa(uint32_t x, uint32_t y) {
    const int bx = (int)spu__ff_be(x), by = (int)spu__ff_be(y);
    if (!bx) return SPU_FF_ZX;
    if (!by) return SPU_FF_ZY;
    if (bx == 255 || by == 255) return SPU_FF_EXT;
    if (bx - by > 29 || by - bx > 29) return SPU_FF_GAP;
    return SPU_FF_RANGE;
}
static inline int spu__ff_why_fm(uint32_t x, uint32_t y) {
    const int bx = (int)spu__ff_be(x), by = (int)spu__ff_be(y);
    if (!bx) return SPU_FF_ZX;
    if (!by) return SPU_FF_ZY;
    if (bx == 255 || by == 255) return SPU_FF_EXT;
    return SPU_FF_RANGE;
}
/* fma: zero-a = the product is zero (x or y), zero-b = the addend is zero; boundary = the
 * TwoSum test (rounded onto a 24-bit boundary), told apart from range by redoing the sum. */
static inline int spu__ff_why_fma(uint32_t x, uint32_t y, uint32_t z, uint32_t negp, uint32_t negc) {
    const int bx = (int)spu__ff_be(x), by = (int)spu__ff_be(y), bz = (int)spu__ff_be(z);
    if (!bx || !by) return SPU_FF_ZX;
    if (!bz) return SPU_FF_ZY;
    if (bx == 255 || by == 255 || bz == 255) return SPU_FF_EXT;
    const double s = (double)spu__sf_f(x ^ negp) * (double)spu__sf_f(y) + (double)spu__sf_f(z ^ negc);
    uint64_t u; memcpy(&u, &s, 8);
    const int e = (int)((u >> 52) & 0x7FFu) - 1023;
    return (e < -126 || e > 127) ? SPU_FF_RANGE : SPU_FF_BOUNDARY;
}
SPU__NV_SLOW uint32x4_t spu__fa_fix(uint32x4_t r, uint32x4_t ok, uint32x4_t a, uint32x4_t b, uint32_t negb) {
    if (spu__ff_enabled()) spu__ff_tally(0, ok, a, veorq_u32(b, vdupq_n_u32(negb)), b, 0, 0);
    SPU__NV_LANES(r, o); SPU__NV_LANES(ok, m); SPU__NV_LANES(a, x); SPU__NV_LANES(b, y);
    for (int i = 0; i < 4; i++) if (!m[i]) o[i] = spu__fa_any(x[i], y[i] ^ negb);
    return vld1q_u32(o);
}
SPU__NV_SLOW uint32x4_t spu__fm_fix(uint32x4_t r, uint32x4_t ok, uint32x4_t a, uint32x4_t b) {
    if (spu__ff_enabled()) spu__ff_tally(1, ok, a, b, b, 0, 0);
    SPU__NV_LANES(r, o); SPU__NV_LANES(ok, m); SPU__NV_LANES(a, x); SPU__NV_LANES(b, y);
    for (int i = 0; i < 4; i++) if (!m[i]) o[i] = spu__fm_any(x[i], y[i]);
    return vld1q_u32(o);
}
SPU__NV_SLOW uint32x4_t spu__fma_fix(uint32x4_t r, uint32x4_t ok, uint32x4_t a, uint32x4_t b, uint32x4_t c,
                                     uint32_t negp, uint32_t negc) {
    if (spu__ff_enabled()) spu__ff_tally(2, ok, a, b, c, negp, negc);
    SPU__NV_LANES(r, o); SPU__NV_LANES(ok, m); SPU__NV_LANES(a, x); SPU__NV_LANES(b, y); SPU__NV_LANES(c, z);
    for (int i = 0; i < 4; i++) if (!m[i]) o[i] = spu__fma_any(x[i], y[i], z[i], negp, negc);
    return vld1q_u32(o);
}
SPU__NV_INLINE u128 spu__nv_u128(uint32x4_t v) { u128 r; vst1q_u32(r._u32, v); return r; }
/* s = RN(x + y), checked with Fast2Sum on the operands ordered by magnitude: t = s - big is exact
 * (also through gradual underflow, and unlike TwoSum it cannot overflow while s is finite --
 * TwoSum did, next to FLT_MAX: 1.5*2^104 - FLT_MAX), and s - (x + y) = t - small. s was rounded
 * away from zero where that has s's sign: sign(s)*t > sign(s)*small, one compare (equal, and
 * any two zeros, is not greater); those lanes take one step toward zero. */
SPU__NV_INLINE u128 spu__nv_fa(u128 a, u128 b, uint32_t negb) {
    const uint32x4_t xa = vld1q_u32(a._u32), yb = vld1q_u32(b._u32);
    const uint32x4_t yn = veorq_u32(yb, vdupq_n_u32(negb));
    const float32x4_t x = spu__nv_f(vbicq_u32(xa, spu__nv_z(xa))), y = spu__nv_f(vbicq_u32(yn, spu__nv_z(yn)));
    const uint32x4_t xbig = vcageq_f32(x, y);
    const float32x4_t big = vbslq_f32(xbig, x, y), small = vbslq_f32(xbig, y, x);
    const float32x4_t s = vaddq_f32(x, y), t = vsubq_f32(s, big);
    const uint32x4_t su = spu__nv_u(s), sg = vandq_u32(su, vdupq_n_u32(SPU__NV_SIGN));
    const uint32x4_t dec = vcgtq_f32(spu__nv_f(veorq_u32(spu__nv_u(t), sg)), spu__nv_f(veorq_u32(spu__nv_u(small), sg)));
    const uint32x4_t ok = spu__nv_inrange(s);
    uint32x4_t r = spu__nv_flush(vaddq_u32(su, dec));
    if (!spu__nv_all4(ok)) r = spu__fa_fix(r, ok, xa, yb, negb);
    return spu__nv_u128(r);
}
/* SPU_FLOAT_RZ: SPU code may run with FPCR at round toward zero with
 * flush-to-zero (spu_float_mode_enter, runtime/spu/spu_channels.c). The host's own single-precision
 * ops then truncate like the SPU and read and write a denormal as zero, so what is left of the
 * exact forms above is the range check and the +0 rule: one native op per vector, about three
 * times the throughput. The mode is read with mrs, which costs about a quarter of a nanosecond and,
 * being a plain asm with no memory effects, is hoisted and shared by the compiler; it changes only
 * in spu_run_with_halt, outside generated code. */
#define SPU_FPCR_RZFZ 0x01C00000ull   /* FZ (bit 24), RMode = 0b11 round toward zero (bits 22-23) */
SPU__NV_INLINE int spu__nv_rz(void) { uint64_t v; __asm__("mrs %0, fpcr" : "=r"(v)); return v == SPU_FPCR_RZFZ; }
SPU__NV_INLINE u128 spu__rz_fa(u128 a, u128 b, uint32_t negb) {
    const uint32x4_t x = vld1q_u32(a._u32), yb = vld1q_u32(b._u32), y = veorq_u32(yb, vdupq_n_u32(negb));
    const float32x4_t s = vaddq_f32(spu__nv_f(x), spu__nv_f(y));
    const uint32x4_t ok = spu__nv_inrange(s);
    uint32x4_t r = spu__nv_flush(spu__nv_u(s));
    if (!spu__nv_all4(ok)) r = spu__fa_fix(r, ok, x, yb, negb);
    return spu__nv_u128(r);
}
SPU__NV_INLINE u128 spu__rz_fm(u128 a, u128 b) {
    const uint32x4_t x = vld1q_u32(a._u32), y = vld1q_u32(b._u32);
    const uint32x4_t zp = vorrq_u32(spu__nv_z(x), spu__nv_z(y));         /* zero product */
    const float32x4_t s = vmulq_f32(spu__nv_f(x), spu__nv_f(y));
    const uint32x4_t ok = vorrq_u32(spu__nv_inrange(s), zp);
    uint32x4_t r = vbicq_u32(spu__nv_flush(spu__nv_u(s)), zp);
    if (!spu__nv_all4(ok)) r = spu__fm_fix(r, ok, x, y);
    return spu__nv_u128(r);
}
SPU__NV_INLINE u128 spu__rz_fma(u128 a, u128 b, u128 c, uint32_t negp, uint32_t negc) {
    const uint32x4_t xa = vld1q_u32(a._u32), y = vld1q_u32(b._u32), zc = vld1q_u32(c._u32);
    const uint32x4_t zp = vorrq_u32(spu__nv_z(xa), spu__nv_z(y));        /* zero product */
    const uint32x4_t zi = vbicq_u32(veorq_u32(zc, vdupq_n_u32(negc)), spu__nv_z(zc));   /* zero: +0 */
    const uint32x4_t x = veorq_u32(xa, vdupq_n_u32(negp));
    const float32x4_t s = vfmaq_f32(spu__nv_f(zi), spu__nv_f(x), spu__nv_f(y));
    const uint32x4_t ok = vorrq_u32(spu__nv_inrange(s), zp);
    uint32x4_t r = vbslq_u32(zp, zi, spu__nv_flush(spu__nv_u(s)));
    if (!spu__nv_all4(ok)) r = spu__fma_fix(r, ok, xa, y, zc, negp, negc);
    return spu__nv_u128(r);
}
SPU__NV_INLINE u128 spu_fa(u128 a, u128 b) { return spu__nv_rz() ? spu__rz_fa(a, b, 0) : spu__nv_fa(a, b, 0); }
SPU__NV_INLINE u128 spu_fs(u128 a, u128 b) { return spu__nv_rz() ? spu__rz_fa(a, b, 0x80000000u) : spu__nv_fa(a, b, 0x80000000u); }
/* s = RN(x * y); |x||y| - |s| by fma is exact or, if it underflows, keeps its sign, and its sign
 * bit set means s was rounded away from zero: one step toward zero (s + (em >> 31)). A zero
 * factor is applied to the result, off the multiply's path: those lanes are +0 whatever the
 * host made of the operands (a denormal pattern, or NaN from 0 * an extended-range word). */
SPU__NV_INLINE u128 spu__nv_fm(u128 a, u128 b) {
    const uint32x4_t xa = vld1q_u32(a._u32), yb = vld1q_u32(b._u32);
    const uint32x4_t zp = vorrq_u32(spu__nv_z(xa), spu__nv_z(yb));       /* zero product */
    const float32x4_t x = spu__nv_f(xa), y = spu__nv_f(yb);
    const float32x4_t s = vmulq_f32(x, y);
    const uint32x4_t su = spu__nv_u(s);
    const float32x4_t em = vfmaq_f32(spu__nv_f(vorrq_u32(su, vdupq_n_u32(SPU__NV_SIGN))), vabsq_f32(x), vabsq_f32(y));
    const uint32x4_t ok = vorrq_u32(spu__nv_inrange(s), zp);
    uint32x4_t r = vbicq_u32(spu__nv_flush(vreinterpretq_u32_s32(vsraq_n_s32(vreinterpretq_s32_u32(su),
                                                                             vreinterpretq_s32_f32(em), 31))), zp);
    if (!spu__nv_all4(ok)) r = spu__fm_fix(r, ok, xa, yb);
    return spu__nv_u128(r);
}
/* One f64x2 half of fma: p = x*y exact, s = RN(p + z), stepped one double ulp toward zero where
 * it was rounded away from zero (the Fast2Sum compare of spu__nv_fa), then the 29 low bits
 * cleared: the truncation of x*y + z, as a double that a single holds exactly when in range. */
SPU__NV_INLINE float64x2_t spu__nv_fma2(float64x2_t x, float64x2_t y, float64x2_t z) {
    const float64x2_t p = vmulq_f64(x, y);
    const uint64x2_t pbig = vcageq_f64(p, z);
    const float64x2_t big = vbslq_f64(pbig, p, z), small = vbslq_f64(pbig, z, p);
    const float64x2_t s = vaddq_f64(p, z), t = vsubq_f64(s, big);
    const uint64x2_t u = vreinterpretq_u64_f64(s), sg = vandq_u64(u, vdupq_n_u64(1ull << 63));
    const uint64x2_t dec = vcgtq_f64(vreinterpretq_f64_u64(veorq_u64(vreinterpretq_u64_f64(t), sg)),
                                     vreinterpretq_f64_u64(veorq_u64(vreinterpretq_u64_f64(small), sg)));
    return vreinterpretq_f64_u64(vbicq_u64(vaddq_u64(u, dec), vdupq_n_u64(0x1FFFFFFFull)));
}
/* (+-a*b) + (+-c). A zero product (a or b an SPU zero) gives the addend as it is -- extended
 * range too -- selected at the end, off the multiply's path; the host's value for those lanes
 * (a denormal pattern's product, NaN from 0 * an extended-range word) is not used. */
SPU__NV_INLINE u128 spu__nv_fma(u128 a, u128 b, u128 c, uint32_t negp, uint32_t negc) {
    const uint32x4_t xa = vld1q_u32(a._u32), yb = vld1q_u32(b._u32), zc = vld1q_u32(c._u32);
    const uint32x4_t zp = vorrq_u32(spu__nv_z(xa), spu__nv_z(yb));       /* zero product */
    const uint32x4_t zi = vbicq_u32(veorq_u32(zc, vdupq_n_u32(negc)), spu__nv_z(zc));   /* zero: +0 */
    const float32x4_t x = spu__nv_f(veorq_u32(xa, vdupq_n_u32(negp))), y = spu__nv_f(yb), z = spu__nv_f(zi);
    const float64x2_t lo = spu__nv_fma2(vcvt_f64_f32(vget_low_f32(x)), vcvt_f64_f32(vget_low_f32(y)),
                                        vcvt_f64_f32(vget_low_f32(z)));
    const float64x2_t hi = spu__nv_fma2(vcvt_high_f64_f32(x), vcvt_high_f64_f32(y), vcvt_high_f64_f32(z));
    const float32x4_t s = vcvtx_high_f32_f64(vcvtx_f32_f64(lo), hi);      /* round to odd: exact in range */
    const uint32x4_t ok = vorrq_u32(spu__nv_inrange(s), zp);
    uint32x4_t r = vbslq_u32(zp, zi, spu__nv_flush(spu__nv_u(s)));
    if (!spu__nv_all4(ok)) r = spu__fma_fix(r, ok, xa, yb, zc, negp, negc);
    return spu__nv_u128(r);
}
SPU__NV_INLINE u128 spu_fm(u128 a, u128 b) { return spu__nv_rz() ? spu__rz_fm(a, b) : spu__nv_fm(a, b); }
#define SPU__NV_FMA(a, b, c, np, nc) (spu__nv_rz() ? spu__rz_fma(a, b, c, np, nc) : spu__nv_fma(a, b, c, np, nc))
SPU__NV_INLINE u128 spu_fma(u128 a, u128 b, u128 c)  { return SPU__NV_FMA(a, b, c, 0, 0); }            /* a*b + c */
SPU__NV_INLINE u128 spu_fms(u128 a, u128 b, u128 c)  { return SPU__NV_FMA(a, b, c, 0, 0x80000000u); }  /* a*b - c */
SPU__NV_INLINE u128 spu_fnms(u128 a, u128 b, u128 c) { return SPU__NV_FMA(a, b, c, 0x80000000u, 0); }  /* c - a*b */
#elif defined(__AVX2__) && !defined(SPU_SCALAR_HELPERS)
/* The NEON fast path above, on x86 with AVX2: the four lanes widened to one f64x4 (exact),
 * the operation, the 29 low significand bits cleared, narrowed (exact). Same lane rules: an
 * ordinary single or a true +-0 takes the vector result, a zero result loses its sign, fa/fs
 * also needs the exponents within 29 of each other, and fma keeps a lane only if TwoSum says
 * the add did not round onto a 24-bit boundary. Every other lane is redone one by one. The
 * product of two 24-bit significands is exact in double, so a compiler contracting a multiply
 * and an add into an FMA cannot change any rounding here. */
#include <immintrin.h>
#define SPU__X8_INLINE static inline __attribute__((always_inline))
#define SPU__X8_SLOW   static __attribute__((noinline, cold, unused))
SPU__X8_INLINE __m128i spu__x8_bexp(__m128i x) { return _mm_srli_epi32(_mm_slli_epi32(x, 1), 24); }
SPU__X8_INLINE __m128i spu__x8_zero(__m128i x) { return _mm_cmpeq_epi32(_mm_slli_epi32(x, 1), _mm_setzero_si128()); }
SPU__X8_INLINE __m128i spu__x8_plain0(__m128i x) {          /* biased exponent 1..254, or +-0 */
    const __m128i e = spu__x8_bexp(x);
    return _mm_or_si128(_mm_and_si128(_mm_cmpgt_epi32(e, _mm_setzero_si128()), _mm_cmpgt_epi32(_mm_set1_epi32(255), e)),
                        spu__x8_zero(x));
}
SPU__X8_INLINE __m256d spu__x8_wide(__m128i x) { return _mm256_cvtps_pd(_mm_castsi128_ps(x)); }
/* the low 32 bits of each 64-bit lane: a 64-bit mask narrowed to 32-bit lanes */
SPU__X8_INLINE __m128i spu__x8_narrow(__m256i m) {
    return _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(m, _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6)));
}
/* d truncated to singles. *ok: lanes whose result is a normal single or an exact zero and, when
 * err is given, did not both round and land on a 24-bit boundary. *zm: the zero lanes. */
SPU__X8_INLINE __m128i spu__x8_trunc0(__m256d d, __m128i* ok, __m128i* zm, const __m256d* err) {
    const __m256i u = _mm256_castpd_si256(d);
    const __m256i az = _mm256_cmpeq_epi64(_mm256_slli_epi64(u, 1), _mm256_setzero_si256());
    const __m256i e = _mm256_sub_epi64(_mm256_and_si256(_mm256_srli_epi64(u, 52), _mm256_set1_epi64x(0x7FF)),
                                       _mm256_set1_epi64x(1023));
    __m256i good = _mm256_andnot_si256(_mm256_or_si256(_mm256_cmpgt_epi64(_mm256_set1_epi64x(-126), e),
                                                       _mm256_cmpgt_epi64(e, _mm256_set1_epi64x(127))),
                                       _mm256_set1_epi64x(-1));
    if (err) {
        const __m256i low = _mm256_and_si256(u, _mm256_set1_epi64x(0x1FFFFFFF));
        const __m256i bnd = _mm256_cmpeq_epi64(low, _mm256_setzero_si256());
        const __m256i rnd = _mm256_castpd_si256(_mm256_cmp_pd(*err, _mm256_setzero_pd(), _CMP_NEQ_UQ));
        good = _mm256_andnot_si256(_mm256_and_si256(bnd, rnd), good);
    }
    *ok = spu__x8_narrow(_mm256_or_si256(good, az));
    *zm = spu__x8_narrow(az);
    const __m256d t = _mm256_castsi256_pd(_mm256_and_si256(u, _mm256_set1_epi64x(~0x1FFFFFFFll)));
    return _mm_andnot_si128(_mm_and_si128(*zm, _mm_set1_epi32((int)0x80000000u)), _mm_castps_si128(_mm256_cvtpd_ps(t)));
}
SPU__X8_INLINE int spu__x8_all4(__m128i m) { return _mm_movemask_ps(_mm_castsi128_ps(m)) == 0xF; }
SPU__X8_INLINE __m128i spu__x8_ld(u128 a) { return _mm_loadu_si128((const __m128i*)a._u32); }
SPU__X8_INLINE u128 spu__x8_st(__m128i v) { u128 r; _mm_storeu_si128((__m128i*)r._u32, v); return r; }
SPU__X8_SLOW u128 spu__x8_fa_fix(u128 r, __m128i ok, u128 a, u128 b, uint32_t negb) {
    const int m = _mm_movemask_ps(_mm_castsi128_ps(ok));
    for (int i = 0; i < 4; i++) if (!(m >> i & 1)) r._u32[i] = spu__fa_any(a._u32[i], b._u32[i] ^ negb);
    return r;
}
#if defined(PS3RECOMP_SPU_WIDE_REPAIR) && defined(__AVX512F__) && defined(__AVX512VL__)
/* SPU singles include exponent 255. Embed the significand and sign
   directly in binary64, treating exponent zero as positive zero.
   Nonzero input magnitude is in [2^-126,2^129). Even cancellation of
   products leaves a multiple of 2^-298. The binary64 operation cannot
   overflow or underflow. Explicit RZ then dropping low bits preserves
   truncation toward zero even at a 24-bit boundary. */
SPU__X8_INLINE __m512d spu__x8_expand_rz(u128 a, unsigned flip) {
    __m128i v = _mm_xor_si128(spu__x8_ld(a), _mm_set1_epi32(flip));
    __mmask8 nz = _mm_test_epi32_mask(v, _mm_set1_epi32(0x7f800000));
    __m256i w = _mm256_cvtepu32_epi64(v);
    __m256i bits =
        _mm256_add_epi64(_mm256_slli_epi64(_mm256_and_si256(w, _mm256_set1_epi64x(0x7fffffff)), 29),
                         _mm256_set1_epi64x(896LL << 52));
    bits =
        _mm256_or_si256(bits, _mm256_slli_epi64(_mm256_and_si256(w, _mm256_set1_epi64x(0x80000000LL)), 32));
    return _mm512_castsi512_pd(_mm512_zextsi256_si512(_mm256_maskz_mov_epi64(nz, bits)));
}
SPU__X8_INLINE u128 spu__x8_pack_rz(__m512d d) {
    __m256i bits = _mm512_castsi512_si256(_mm512_castpd_si512(d));
    __m256i mag = _mm256_srli_epi64(_mm256_slli_epi64(bits, 1), 30);
    __m256i sign = _mm256_slli_epi64(_mm256_srli_epi64(bits, 63), 31);
    __mmask8 nz = _mm256_cmpge_epu64_mask(mag, _mm256_set1_epi64x(897LL << 23));
    mag = _mm256_min_epu64(_mm256_sub_epi64(mag, _mm256_set1_epi64x(896LL << 23)),
                           _mm256_set1_epi64x(0x7fffffff));
    return spu__x8_st(_mm256_maskz_cvtepi64_epi32(nz, _mm256_or_si256(mag, sign)));
}
#endif
SPU__X8_SLOW u128 spu__x8_fm_fix(u128 r, __m128i ok, u128 a, u128 b) {
#if defined(PS3RECOMP_SPU_WIDE_REPAIR) && defined(__AVX512F__) && defined(__AVX512VL__)
(void)r;
(void)ok;
return spu__x8_pack_rz(_mm512_mul_round_pd(spu__x8_expand_rz(a, 0), spu__x8_expand_rz(b, 0),
                                           _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC));
#else
    const int m = _mm_movemask_ps(_mm_castsi128_ps(ok));
    for (int i = 0; i < 4; i++) if (!(m >> i & 1)) r._u32[i] = spu__fm_any(a._u32[i], b._u32[i]);
    return r;
#endif
}
SPU__X8_SLOW u128 spu__x8_fma_fix(u128 r, __m128i ok, u128 a, u128 b, u128 c, uint32_t negp, uint32_t negc) {
#if defined(PS3RECOMP_SPU_WIDE_REPAIR) && defined(__AVX512F__) && defined(__AVX512VL__)
(void)r;
(void)ok;
return spu__x8_pack_rz(_mm512_fmadd_round_pd(spu__x8_expand_rz(a, negp), spu__x8_expand_rz(b, 0),
                                             spu__x8_expand_rz(c, negc),
                                             _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC));
#else
    const int m = _mm_movemask_ps(_mm_castsi128_ps(ok));
    for (int i = 0; i < 4; i++) if (!(m >> i & 1)) r._u32[i] = spu__fma_any(a._u32[i], b._u32[i], c._u32[i], negp, negc);
    return r;
#endif
}

/* Each op joins its fast result and the corrected one (spu__x8_*_fix, and spu__x4_/spu__xr_ below)
 * as a vector and makes the u128 of that. Joined as u128s, clang builds both in the memory the
 * correction returns through (Win64), and every op pays a store and a load. */
SPU__X8_INLINE u128 spu__x8_fa(u128 a, u128 b, uint32_t negb) {
    const __m128i x = spu__x8_ld(a), y = _mm_xor_si128(spu__x8_ld(b), _mm_set1_epi32((int)negb));
    /* the exponent-gap limit applies only between two nonzero terms */
    const __m128i gap = _mm_cmpgt_epi32(_mm_set1_epi32(30), _mm_abs_epi32(_mm_sub_epi32(spu__x8_bexp(x), spu__x8_bexp(y))));
    const __m128i pre = _mm_and_si128(_mm_and_si128(spu__x8_plain0(x), spu__x8_plain0(y)),
                                      _mm_or_si128(gap, _mm_or_si128(spu__x8_zero(x), spu__x8_zero(y))));
    __m128i ok, zm;
    const __m128i r = spu__x8_trunc0(_mm256_add_pd(spu__x8_wide(x), spu__x8_wide(y)), &ok, &zm, NULL);
    ok = _mm_and_si128(ok, pre);
    return spu__x8_st(spu__x8_all4(ok) ? r : spu__x8_ld(spu__x8_fa_fix(spu__x8_st(r), ok, a, b, negb)));
}
#if defined(PS3RECOMP_SPU_NATIVE_RZ) && defined(PS3RECOMP_SPU_WIDE_REPAIR) && defined(__AVX512F__) && defined(__AVX512VL__)
/* Use explicit round-toward-zero only when the ordinary single-precision
 * exponent range suffices. Retain original inputs for the extended repair. */
SPU__X8_INLINE __m128i spu__x8_flush_zero(__m128i x) {
    return _mm_maskz_mov_epi32(_mm_test_epi32_mask(x, _mm_set1_epi32(0x7f800000)), x);
}
SPU__X8_INLINE u128 spu__x8_binary_rz(u128 a, u128 b, uint32_t negb, int multiply) {
    __m128i x = spu__x8_flush_zero(spu__x8_ld(a)),
            y = spu__x8_flush_zero(_mm_xor_si128(spu__x8_ld(b), _mm_set1_epi32(negb)));
    const __m512 xx = _mm512_zextps128_ps512(_mm_castsi128_ps(x)),
                 yy = _mm512_zextps128_ps512(_mm_castsi128_ps(y));
    const __m512 out = multiply ? _mm512_mul_round_ps(xx, yy, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC)
                                : _mm512_add_round_ps(xx, yy, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    __m128i r = _mm_castps_si128(_mm512_castps512_ps128(out));
    __mmask8 ok = _mm_cmplt_epu32_mask(_mm_slli_epi32(r, 1), _mm_set1_epi32(0xfefffffeu)) &
                  _mm_cmplt_epu32_mask(_mm_max_epu32(_mm_slli_epi32(x, 1), _mm_slli_epi32(y, 1)),
                                       _mm_set1_epi32(0xff000000u));
    r = spu__x8_flush_zero(r);
    if (ok != 15)
        r = spu__x8_ld(multiply ? spu__x8_fm_fix(spu__x8_st(r), _mm_maskz_set1_epi32(ok, -1), a, b)
                                : spu__x8_fa_fix(spu__x8_st(r), _mm_maskz_set1_epi32(ok, -1), a, b, negb));
    return spu__x8_st(r);
}
#define SPU__X86_FA(a, b, negb) spu__x8_binary_rz(a, b, negb, 0)
#define SPU__X86_FM(a, b)       spu__x8_binary_rz(a, b, 0, 1)
SPU__X8_INLINE u128 spu__x8_fma(u128 a, u128 b, u128 c, uint32_t negp, uint32_t negc) {
    const __m128i x = spu__x8_flush_zero(_mm_xor_si128(spu__x8_ld(a), _mm_set1_epi32((int)negp)));
    const __m128i y = spu__x8_flush_zero(spu__x8_ld(b));
    const __m128i z = spu__x8_flush_zero(_mm_xor_si128(spu__x8_ld(c), _mm_set1_epi32((int)negc)));
    /* Embedded RZ is independent of the host rounding mode. IEEE overflow
       saturates to max finite under RZ. SPU exponent 255 extends the range,
       so send that entire boundary and unusual operands to the exact path. */
    const __m512 out = _mm512_fmadd_round_ps(
        _mm512_zextps128_ps512(_mm_castsi128_ps(x)), _mm512_zextps128_ps512(_mm_castsi128_ps(y)),
        _mm512_zextps128_ps512(_mm_castsi128_ps(z)), _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);
    __m128i r = _mm_castps_si128(_mm512_castps512_ps128(out));
    /* SPU treats exponent zero as zero. Check the largest biased
       exponent once. Extended operands and overflow still use original bits. */
    const __m128i top =
        _mm_max_epu32(_mm_max_epu32(_mm_slli_epi32(x, 1), _mm_slli_epi32(y, 1)), _mm_slli_epi32(z, 1));
    const __mmask8 ok = _mm_cmplt_epu32_mask(top, _mm_set1_epi32(0xff000000u)) &
                        _mm_cmplt_epu32_mask(_mm_slli_epi32(r, 1), _mm_set1_epi32(0xfefffffeu));
    r = _mm_maskz_mov_epi32(_mm_test_epi32_mask(r, _mm_set1_epi32(0x7f800000)), r);
    return spu__x8_st(ok == 15 ? r : spu__x8_ld(spu__x8_fma_fix(spu__x8_st(r), _mm_maskz_set1_epi32(ok, -1),
                                                                a, b, c, negp, negc)));
}
#else
SPU__X8_INLINE u128 spu__x8_fm(u128 a, u128 b) {
    const __m128i x = spu__x8_ld(a), y = spu__x8_ld(b);
    __m128i ok, zm;
    const __m128i r = spu__x8_trunc0(_mm256_mul_pd(spu__x8_wide(x), spu__x8_wide(y)), &ok, &zm, NULL);
    ok = _mm_and_si128(ok, _mm_and_si128(spu__x8_plain0(x), spu__x8_plain0(y)));
    return spu__x8_st(spu__x8_all4(ok) ? r : spu__x8_ld(spu__x8_fm_fix(spu__x8_st(r), ok, a, b)));
}
/* (+-a*b) + (+-c): the product is exact in double; TwoSum gives the add's exact rounding error. */
#if defined(__AVX512F__) && defined(__AVX512VL__) && defined(__AVX512DQ__)
/* Four predicates suffice for the four lanes. Only signed zeros and
 * normal binary32 operands may bypass the scalar SPU path. */
SPU__X8_INLINE __mmask8 spu__x8_plain_mask(__m128i v) {
    const __m128i a = _mm_slli_epi32(v, 1);
    /* Exponents 1..254 pass after adding one. Exponent 255 wraps. */
    return _mm_cmpeq_epi32_mask(a, _mm_setzero_si128()) |
           _mm_cmpge_epu32_mask(_mm_add_epi32(a, _mm_set1_epi32(0x01000000)), _mm_set1_epi32(0x02000000));
}
#endif
SPU__X8_INLINE u128 spu__x8_fma(u128 a, u128 b, u128 c, uint32_t negp, uint32_t negc) {
    const __m128i x = _mm_xor_si128(spu__x8_ld(a), _mm_set1_epi32((int)negp)), y = spu__x8_ld(b);
    const __m128i z = _mm_xor_si128(spu__x8_ld(c), _mm_set1_epi32((int)negc));
    const __m256d p = _mm256_mul_pd(spu__x8_wide(x), spu__x8_wide(y)), zz = spu__x8_wide(z);
    const __m256d sum = _mm256_add_pd(p, zz), bb = _mm256_sub_pd(sum, p);
    const __m256d err = _mm256_add_pd(_mm256_sub_pd(p, _mm256_sub_pd(sum, bb)), _mm256_sub_pd(zz, bb));
#if defined(__AVX512F__) && defined(__AVX512VL__) && defined(__AVX512DQ__)
    const __m256i u = _mm256_castpd_si256(sum);
    const __m256i twice = _mm256_slli_epi64(u, 1);
    const __mmask8 zero = _mm256_cmpeq_epi64_mask(twice, _mm256_setzero_si256());
    /* Binary64 exponents 897..1150 correspond to normal binary32 results. */
    const __mmask8 normal = _mm256_cmplt_epu64_mask(
        _mm256_sub_epi64(twice, _mm256_set1_epi64x(897ull << 53)), _mm256_set1_epi64x(254ull << 53));
    const __mmask8 boundary = _mm256_testn_epi64_mask(u, _mm256_set1_epi64x(0x1fffffff));
    const __mmask8 inexact = _mm256_cmp_pd_mask(err, _mm256_setzero_pd(), _CMP_NEQ_UQ);
    const __mmask8 eligible = normal & boundary & inexact;
    __mmask8 ok = (normal | zero) & spu__x8_plain_mask(x) & spu__x8_plain_mask(y) & spu__x8_plain_mask(z);
    __mmask8 decrement = 0;
    if (eligible) {
        /* At a binary32 boundary, opposite signs of the rounded sum and
         * its TwoSum residual mean the magnitude rounded up. Truncation
         * needs the preceding magnitude. Use the old fix-up outside RN. */
        if ((_mm_getcsr() & _MM_ROUND_MASK) == _MM_ROUND_NEAREST)
            decrement = eligible & _mm256_movepi64_mask(_mm256_xor_si256(u, _mm256_castpd_si256(err)));
        else
            ok &= ~eligible;
    }
    const __m256d t = _mm256_castsi256_pd(_mm256_and_si256(u, _mm256_set1_epi64x(~0x1fffffffll)));
    __m128i r = _mm_castps_si128(_mm256_cvtpd_ps(t));
    r = _mm_mask_add_epi32(r, decrement, r, _mm_set1_epi32(-1));
    /* Flush the predecessor of the minimum normal and both signed zeros. */
    r = _mm_maskz_mov_epi32(_mm_test_epi32_mask(r, _mm_set1_epi32(0x7f800000)), r);
    return spu__x8_st(ok == 15 ? r : spu__x8_ld(spu__x8_fma_fix(spu__x8_st(r), _mm_movm_epi32(ok), a, b, c, negp, negc)));
#else
    __m128i ok, zm;
    const __m128i r = spu__x8_trunc0(sum, &ok, &zm, &err);
    ok = _mm_and_si128(ok, _mm_and_si128(_mm_and_si128(spu__x8_plain0(x), spu__x8_plain0(y)), spu__x8_plain0(z)));
    return spu__x8_st(spu__x8_all4(ok) ? r : spu__x8_ld(spu__x8_fma_fix(spu__x8_st(r), ok, a, b, c, negp, negc)));
#endif
}
#define SPU__X86_FA spu__x8_fa
#define SPU__X86_FM spu__x8_fm
#endif
#define SPU__X86_FMA spu__x8_fma
#elif defined(__SSE4_1__) && !defined(SPU_SCALAR_HELPERS)
/* The AVX2 form above with SSE4.1 only (the default x86-64 build), each f64x4 step done as two
 * f64x2 halves: lanes 0-1 and lanes 2-3 widened exactly, the same operation, the 29 low
 * significand bits cleared, narrowed exactly. The lane rules are the AVX2 ones word for word, so a
 * lane takes the vector result only where that result is provably the exact truncation, and
 * every other lane is redone by the per-lane path (spu__*_any). There is no FMA instruction here,
 * so nothing can be contracted; the double product of two 24-bit significands is exact anyway.
 * 64-bit compares other than equality are SSE4.2, so exponent range checks narrow the double
 * exponents to 32-bit lanes first. */
#include <smmintrin.h>
#define SPU__X4_INLINE static inline __attribute__((always_inline))
#define SPU__X4_SLOW   static __attribute__((noinline, cold, unused))
SPU__X4_INLINE __m128i spu__x4_bexp(__m128i x) { return _mm_srli_epi32(_mm_slli_epi32(x, 1), 24); }
SPU__X4_INLINE __m128i spu__x4_zero(__m128i x) { return _mm_cmpeq_epi32(_mm_slli_epi32(x, 1), _mm_setzero_si128()); }
SPU__X4_INLINE __m128i spu__x4_plain0(__m128i x) {          /* biased exponent 1..254, or +-0 */
    const __m128i e = spu__x4_bexp(x);
    return _mm_or_si128(_mm_and_si128(_mm_cmpgt_epi32(e, _mm_setzero_si128()), _mm_cmpgt_epi32(_mm_set1_epi32(255), e)),
                        spu__x4_zero(x));
}
/* the four singles widened to doubles: lanes 0-1 in *lo, lanes 2-3 in *hi (exact) */
SPU__X4_INLINE void spu__x4_wide(__m128i x, __m128d* lo, __m128d* hi) {
    const __m128 f = _mm_castsi128_ps(x);
    *lo = _mm_cvtps_pd(f); *hi = _mm_cvtps_pd(_mm_movehl_ps(f, f));
}
/* the low 32 bits of each 64-bit lane of lo:hi, as four 32-bit lanes 0..3 */
SPU__X4_INLINE __m128i spu__x4_narrow(__m128i lo, __m128i hi) {
    return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(lo), _mm_castsi128_ps(hi), _MM_SHUFFLE(2, 0, 2, 0)));
}
/* lo:hi truncated to singles. *ok: lanes whose result is a normal single or an exact zero and,
 * when err is given, did not both round and land on a 24-bit boundary. *zm: the zero lanes. */
SPU__X4_INLINE __m128i spu__x4_trunc0(__m128d dlo, __m128d dhi, __m128i* ok, __m128i* zm,
                                      const __m128d* elo, const __m128d* ehi) {
    const __m128i ulo = _mm_castpd_si128(dlo), uhi = _mm_castpd_si128(dhi);
    const __m128i az = spu__x4_narrow(_mm_cmpeq_epi64(_mm_slli_epi64(ulo, 1), _mm_setzero_si128()),
                                      _mm_cmpeq_epi64(_mm_slli_epi64(uhi, 1), _mm_setzero_si128()));
    /* biased double exponent, 0..2047, per lane; a normal single needs it in 1023-126..1023+127 */
    const __m128i be = _mm_and_si128(spu__x4_narrow(_mm_srli_epi64(ulo, 52), _mm_srli_epi64(uhi, 52)), _mm_set1_epi32(0x7FF));
    __m128i good = _mm_andnot_si128(_mm_or_si128(_mm_cmpgt_epi32(_mm_set1_epi32(1023 - 126), be),
                                                 _mm_cmpgt_epi32(be, _mm_set1_epi32(1023 + 127))),
                                    _mm_set1_epi32(-1));
    if (elo) {
        const __m128i low = _mm_set1_epi64x(0x1FFFFFFF);
        const __m128i bnd = spu__x4_narrow(_mm_cmpeq_epi64(_mm_and_si128(ulo, low), _mm_setzero_si128()),
                                           _mm_cmpeq_epi64(_mm_and_si128(uhi, low), _mm_setzero_si128()));
        const __m128i rnd = spu__x4_narrow(_mm_castpd_si128(_mm_cmpneq_pd(*elo, _mm_setzero_pd())),
                                           _mm_castpd_si128(_mm_cmpneq_pd(*ehi, _mm_setzero_pd())));
        good = _mm_andnot_si128(_mm_and_si128(bnd, rnd), good);
    }
    *ok = _mm_or_si128(good, az);
    *zm = az;
    const __m128i keep = _mm_set1_epi64x(~0x1FFFFFFFll);
    const __m128 t = _mm_movelh_ps(_mm_cvtpd_ps(_mm_castsi128_pd(_mm_and_si128(ulo, keep))),
                                   _mm_cvtpd_ps(_mm_castsi128_pd(_mm_and_si128(uhi, keep))));
    return _mm_andnot_si128(_mm_and_si128(az, _mm_set1_epi32((int)0x80000000u)), _mm_castps_si128(t));
}
SPU__X4_INLINE int spu__x4_all4(__m128i m) { return _mm_movemask_ps(_mm_castsi128_ps(m)) == 0xF; }
SPU__X4_INLINE __m128i spu__x4_ld(u128 a) { return _mm_loadu_si128((const __m128i*)a._u32); }
SPU__X4_INLINE u128 spu__x4_st(__m128i v) { u128 r; _mm_storeu_si128((__m128i*)r._u32, v); return r; }
SPU__X4_SLOW u128 spu__x4_fa_fix(u128 r, __m128i ok, u128 a, u128 b, uint32_t negb) {
    const int m = _mm_movemask_ps(_mm_castsi128_ps(ok));
    for (int i = 0; i < 4; i++) if (!(m >> i & 1)) r._u32[i] = spu__fa_any(a._u32[i], b._u32[i] ^ negb);
    return r;
}
SPU__X4_SLOW u128 spu__x4_fm_fix(u128 r, __m128i ok, u128 a, u128 b) {
    const int m = _mm_movemask_ps(_mm_castsi128_ps(ok));
    for (int i = 0; i < 4; i++) if (!(m >> i & 1)) r._u32[i] = spu__fm_any(a._u32[i], b._u32[i]);
    return r;
}
SPU__X4_SLOW u128 spu__x4_fma_fix(u128 r, __m128i ok, u128 a, u128 b, u128 c, uint32_t negp, uint32_t negc) {
    const int m = _mm_movemask_ps(_mm_castsi128_ps(ok));
    for (int i = 0; i < 4; i++) if (!(m >> i & 1)) r._u32[i] = spu__fma_any(a._u32[i], b._u32[i], c._u32[i], negp, negc);
    return r;
}
SPU__X4_INLINE u128 spu__x4_fa(u128 a, u128 b, uint32_t negb) {
    const __m128i x = spu__x4_ld(a), y = _mm_xor_si128(spu__x4_ld(b), _mm_set1_epi32((int)negb));
    /* the exponent-gap limit applies only between two nonzero terms */
    const __m128i gap = _mm_cmpgt_epi32(_mm_set1_epi32(30), _mm_abs_epi32(_mm_sub_epi32(spu__x4_bexp(x), spu__x4_bexp(y))));
    const __m128i pre = _mm_and_si128(_mm_and_si128(spu__x4_plain0(x), spu__x4_plain0(y)),
                                      _mm_or_si128(gap, _mm_or_si128(spu__x4_zero(x), spu__x4_zero(y))));
    __m128d xl, xh, yl, yh; spu__x4_wide(x, &xl, &xh); spu__x4_wide(y, &yl, &yh);
    __m128i ok, zm;
    const __m128i r = spu__x4_trunc0(_mm_add_pd(xl, yl), _mm_add_pd(xh, yh), &ok, &zm, NULL, NULL);
    ok = _mm_and_si128(ok, pre);
    return spu__x4_st(spu__x4_all4(ok) ? r : spu__x4_ld(spu__x4_fa_fix(spu__x4_st(r), ok, a, b, negb)));
}
SPU__X4_INLINE u128 spu__x4_fm(u128 a, u128 b) {
    const __m128i x = spu__x4_ld(a), y = spu__x4_ld(b);
    __m128d xl, xh, yl, yh; spu__x4_wide(x, &xl, &xh); spu__x4_wide(y, &yl, &yh);
    __m128i ok, zm;
    const __m128i r = spu__x4_trunc0(_mm_mul_pd(xl, yl), _mm_mul_pd(xh, yh), &ok, &zm, NULL, NULL);
    ok = _mm_and_si128(ok, _mm_and_si128(spu__x4_plain0(x), spu__x4_plain0(y)));
    return spu__x4_st(spu__x4_all4(ok) ? r : spu__x4_ld(spu__x4_fm_fix(spu__x4_st(r), ok, a, b)));
}
/* (+-a*b) + (+-c): the product is exact in double; TwoSum gives the add's exact rounding error. */
SPU__X4_INLINE void spu__x4_twosum(__m128d p, __m128d zz, __m128d* sum, __m128d* err) {
    const __m128d s = _mm_add_pd(p, zz), bb = _mm_sub_pd(s, p);
    *sum = s;
    *err = _mm_add_pd(_mm_sub_pd(p, _mm_sub_pd(s, bb)), _mm_sub_pd(zz, bb));
}
SPU__X4_INLINE u128 spu__x4_fma(u128 a, u128 b, u128 c, uint32_t negp, uint32_t negc) {
    const __m128i x = _mm_xor_si128(spu__x4_ld(a), _mm_set1_epi32((int)negp)), y = spu__x4_ld(b);
    const __m128i z = _mm_xor_si128(spu__x4_ld(c), _mm_set1_epi32((int)negc));
    __m128d xl, xh, yl, yh, zl, zh; spu__x4_wide(x, &xl, &xh); spu__x4_wide(y, &yl, &yh); spu__x4_wide(z, &zl, &zh);
    __m128d sl, sh, el, eh;
    spu__x4_twosum(_mm_mul_pd(xl, yl), zl, &sl, &el);
    spu__x4_twosum(_mm_mul_pd(xh, yh), zh, &sh, &eh);
    __m128i ok, zm;
    const __m128i r = spu__x4_trunc0(sl, sh, &ok, &zm, &el, &eh);
    ok = _mm_and_si128(ok, _mm_and_si128(_mm_and_si128(spu__x4_plain0(x), spu__x4_plain0(y)), spu__x4_plain0(z)));
    return spu__x4_st(spu__x4_all4(ok) ? r : spu__x4_ld(spu__x4_fma_fix(spu__x4_st(r), ok, a, b, c, negp, negc)));
}
#define SPU__X86_FA  spu__x4_fa
#define SPU__X86_FM  spu__x4_fm
#define SPU__X86_FMA spu__x4_fma
#else
static inline u128 spu_fa(u128 a, u128 b) { return spu__fa_s(a, b); }
static inline u128 spu_fs(u128 a, u128 b) { return spu__fs_s(a, b); }
static inline u128 spu_fm(u128 a, u128 b) { return spu__fm_s(a, b); }
static inline u128 spu_fma(u128 a, u128 b, u128 c)  { return spu__fma_s(a, b, c); }
static inline u128 spu_fms(u128 a, u128 b, u128 c)  { return spu__fms_s(a, b, c); }
static inline u128 spu_fnms(u128 a, u128 b, u128 c) { return spu__fnms_s(a, b, c); }
#endif
#if defined(SPU__X86_FA)
/* SPU_FLOAT_RZ on x86: while MXCSR is at round toward zero with FTZ and DAZ, the host's own
 * single-precision op truncates like the SPU and reads and writes a denormal as zero. What is
 * left is the +0 rule and one range check (a mixed kernel on a Zen 4, ns an op: 3.9 -> 0.6 with
 * AVX2 and FMA, 4.0 -> 1.3 with SSE4.1).
 *
 * One check on the result covers the operands too: biased exponent 255, a number to the SPU, is
 * infinity or NaN to the host and comes out as one of them, and a result past the largest single
 * comes out as exactly that single. Lanes from there up are redone by the exact path.
 *
 * The ops are asm because the compiler assumes round to nearest without flushing: it would fold
 * constant operands that way, and drop the + 0.0 where it "knows" the result is not -0.0.
 *
 * The form is chosen by g_spu_float_rz: MXCSR can only be read through memory, and clang neither
 * shares that read between ops nor keeps it off the exact path.
 *
 * PS3RECOMP_SPU_RZ_FIRST, for the lifted SPU sources of a port that runs with SPU_FLOAT_RZ=1,
 * inlines only this form. With the mode off the range check sends every lane to the exact path:
 * the same results, slowly. */
#define SPU__XR_INLINE static inline __attribute__((always_inline))
#define SPU__XR_SLOW   static SPU_COLD_KEEP_REGS __attribute__((unused))
#ifdef __AVX__
#define SPU__XR_OP(name, op) SPU__XR_INLINE __m128 name(__m128 x, __m128 y) { __m128 r; \
    __asm__("v" op " %2, %1, %0" : "=x"(r) : "x"(x), "x"(y)); return r; }
#else
#define SPU__XR_OP(name, op) SPU__XR_INLINE __m128 name(__m128 x, __m128 y) { \
    __asm__(op " %1, %0" : "+x"(x) : "x"(y)); return x; }
#endif
SPU__XR_OP(spu__xr_add, "addps")
SPU__XR_OP(spu__xr_sub, "subps")
SPU__XR_OP(spu__xr_mul, "mulps")
#ifdef __FMA__
#define SPU__XR_OP3(name, op) SPU__XR_INLINE __m128 name(__m128 x, __m128 y, __m128 z) { \
    __asm__(op " %2, %1, %0" : "+x"(z) : "x"(x), "x"(y)); return z; }
SPU__XR_OP3(spu__xr_madd,  "vfmadd231ps")     /*   x*y + z  */
SPU__XR_OP3(spu__xr_msub,  "vfmsub231ps")     /*   x*y - z  */
SPU__XR_OP3(spu__xr_nmadd, "vfnmadd231ps")    /* -(x*y) + z */
#else
/* The product is exact in double, and a sum truncated to double and then to single is the sum
 * truncated to single. */
SPU__XR_INLINE __m128d spu__xr_half(__m128 x, __m128 y, __m128 z) {
    __m128d p = _mm_mul_pd(_mm_cvtps_pd(x), _mm_cvtps_pd(y));
    __asm__("addpd %1, %0" : "+x"(p) : "x"(_mm_cvtps_pd(z)));
    return p;
}
SPU__XR_INLINE __m128 spu__xr_madd(__m128 x, __m128 y, __m128 z) {
    __asm__("" : "+x"(x), "+x"(y), "+x"(z));      /* a constant denormal must meet DAZ, not the compiler */
    __m128d lo = spu__xr_half(x, y, z), hi = spu__xr_half(_mm_movehl_ps(x, x), _mm_movehl_ps(y, y), _mm_movehl_ps(z, z));
    __m128 l, h;
    __asm__("cvtpd2ps %1, %0" : "=x"(l) : "x"(lo));
    __asm__("cvtpd2ps %1, %0" : "=x"(h) : "x"(hi));
    return _mm_movelh_ps(l, h);
}
SPU__XR_INLINE __m128 spu__xr_msub(__m128 x, __m128 y, __m128 z)  { return spu__xr_madd(x, y, _mm_xor_ps(z, _mm_set1_ps(-0.0f))); }
SPU__XR_INLINE __m128 spu__xr_nmadd(__m128 x, __m128 y, __m128 z) { return spu__xr_madd(_mm_xor_ps(x, _mm_set1_ps(-0.0f)), y, z); }
#endif
SPU__XR_INLINE __m128 spu__xr_ld(u128 a) { __m128 v; memcpy(&v, &a, 16); return v; }
SPU__XR_INLINE u128 spu__xr_st(__m128 r) { u128 o; memcpy(&o, &r, 16); return o; }
SPU__XR_INLINE __m128 spu__xr_pos(__m128 r) { return _mm_add_ps(r, _mm_setzero_ps()); }     /* -0 -> +0 */
/* lanes to redo: |r| at or above the largest single; every lane with the mode off */
SPU__XR_INLINE int spu__xr_redo(__m128 r) {
#if defined(PS3RECOMP_SPU_RZ_FIRST)
    const __m128i limit = _mm_load_si128((const __m128i*)g_spu_rz_limit);
#else
    const __m128i limit = _mm_set1_epi32(0x7F7FFFFE);
#endif
    return _mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(
        _mm_castps_si128(_mm_andnot_ps(_mm_set1_ps(-0.0f), r)), limit)));
}
SPU__XR_SLOW u128 spu__xr_fa_fix(__m128 r, int m, u128 a, u128 b, uint32_t negb) {
    if (!g_spu_float_rz) return SPU__X86_FA(a, b, negb);
    u128 v = spu__xr_st(spu__xr_pos(r));
    for (int i = 0; i < 4; i++) if (m >> i & 1) v._u32[i] = spu__fa_any(a._u32[i], b._u32[i] ^ negb);
    return v;
}
SPU__XR_SLOW u128 spu__xr_fm_fix(__m128 r, int m, u128 a, u128 b) {
    if (!g_spu_float_rz) return SPU__X86_FM(a, b);
    u128 v = spu__xr_st(spu__xr_pos(r));
    for (int i = 0; i < 4; i++) if (m >> i & 1) v._u32[i] = spu__fm_any(a._u32[i], b._u32[i]);
    return v;
}
SPU__XR_SLOW u128 spu__xr_fma_fix(__m128 r, int m, u128 a, u128 b, u128 c, uint32_t negp, uint32_t negc) {
    if (!g_spu_float_rz) return SPU__X86_FMA(a, b, c, negp, negc);
    u128 v = spu__xr_st(spu__xr_pos(r));
    for (int i = 0; i < 4; i++) if (m >> i & 1) v._u32[i] = spu__fma_any(a._u32[i], b._u32[i], c._u32[i], negp, negc);
    return v;
}
#if defined(SPU_FLOAT_RZ_CHECK)
/* Check build (-DSPU_FLOAT_RZ_CHECK): every native result against the integer reference,
 * which does not depend on MXCSR; mismatches are counted and the first ones printed with the
 * operands and MXCSR. Slow; for checking a title's own data, not for play. */
SPU_GATE volatile long long g_spu_rz_ops = 0, g_spu_rz_bad = 0;
static __attribute__((noinline, cold, unused)) u128 spu__xr_check(u128 got, int op, u128 a, u128 b, u128 c,
                                                                 uint32_t negp, uint32_t negc) {
    static const char* const name[3] = { "fa/fs", "fm", "fma" };
    const long long n = __atomic_add_fetch(&g_spu_rz_ops, 1, __ATOMIC_RELAXED);
    for (int i = 0; i < 4; i++) {
        const uint32_t x = a._u32[i], y = b._u32[i], z = c._u32[i];
        const uint32_t ref = op == 0 ? spu__fa_lane(x, y ^ negc) : op == 1 ? spu__fm_lane(x, y)
                                     : spu__fma_lane(x, y, z, negp, negc);
        if (got._u32[i] == ref) continue;
        if (__atomic_add_fetch(&g_spu_rz_bad, 1, __ATOMIC_RELAXED) <= 32)
            fprintf(stderr, "[spu-rz-check] %s MISMATCH a=%08X b=%08X c=%08X neg=%X/%X got=%08X ref=%08X mxcsr=%04X\n",
                    name[op], x, y, z, negp, negc, got._u32[i], ref, _mm_getcsr());
    }
    if ((n & 0x3FFFFFF) == 0)
        fprintf(stderr, "[spu-rz-check] %lld vector ops checked, %lld lanes differ\n", n, g_spu_rz_bad);
    return got;
}
#else
#define spu__xr_check(got, op, a, b, c, negp, negc) (got)
#endif
SPU__XR_INLINE u128 spu__xr_fa(u128 a, u128 b, uint32_t negb) {
    const __m128 x = spu__xr_ld(a), y = spu__xr_ld(b), r = negb ? spu__xr_sub(x, y) : spu__xr_add(x, y);
    const int m = spu__xr_redo(r);
    return spu__xr_check(spu__xr_st(__builtin_expect(m, 0) ? spu__xr_ld(spu__xr_fa_fix(r, m, a, b, negb)) : spu__xr_pos(r)),
                         0, a, b, b, 0, negb);
}
SPU__XR_INLINE u128 spu__xr_fm(u128 a, u128 b) {
    const __m128 r = spu__xr_mul(spu__xr_ld(a), spu__xr_ld(b));
    const int m = spu__xr_redo(r);
    return spu__xr_check(spu__xr_st(__builtin_expect(m, 0) ? spu__xr_ld(spu__xr_fm_fix(r, m, a, b)) : spu__xr_pos(r)),
                         1, a, b, b, 0, 0);
}
SPU__XR_INLINE u128 spu__xr_fma(u128 a, u128 b, u128 c, uint32_t negp, uint32_t negc) {
    const __m128 x = spu__xr_ld(a), y = spu__xr_ld(b), z = spu__xr_ld(c);
    const __m128 r = negp ? spu__xr_nmadd(x, y, z) : negc ? spu__xr_msub(x, y, z) : spu__xr_madd(x, y, z);
    const int m = spu__xr_redo(r);
    return spu__xr_check(spu__xr_st(__builtin_expect(m, 0) ? spu__xr_ld(spu__xr_fma_fix(r, m, a, b, c, negp, negc))
                                                      : spu__xr_pos(r)), 2, a, b, c, negp, negc);
}
#if defined(PS3RECOMP_SPU_RZ_FIRST)
#define SPU__X86_SEL(rz, exact) (rz)
#else
#define SPU__X86_SEL(rz, exact) (g_spu_float_rz ? (rz) : (exact))
#endif
SPU__XR_INLINE u128 spu_fa(u128 a, u128 b) { return SPU__X86_SEL(spu__xr_fa(a, b, 0), SPU__X86_FA(a, b, 0)); }
SPU__XR_INLINE u128 spu_fs(u128 a, u128 b) { return SPU__X86_SEL(spu__xr_fa(a, b, 0x80000000u), SPU__X86_FA(a, b, 0x80000000u)); }
SPU__XR_INLINE u128 spu_fm(u128 a, u128 b) { return SPU__X86_SEL(spu__xr_fm(a, b), SPU__X86_FM(a, b)); }
SPU__XR_INLINE u128 spu_fma(u128 a, u128 b, u128 c)  { return SPU__X86_SEL(spu__xr_fma(a, b, c, 0, 0), SPU__X86_FMA(a, b, c, 0, 0)); }                       /* a*b + c */
SPU__XR_INLINE u128 spu_fms(u128 a, u128 b, u128 c)  { return SPU__X86_SEL(spu__xr_fma(a, b, c, 0, 0x80000000u), SPU__X86_FMA(a, b, c, 0, 0x80000000u)); }   /* a*b - c */
SPU__XR_INLINE u128 spu_fnms(u128 a, u128 b, u128 c) { return SPU__X86_SEL(spu__xr_fma(a, b, c, 0x80000000u, 0), SPU__X86_FMA(a, b, c, 0x80000000u, 0)); }  /* c - a*b */
#endif
/* The exact path alone, for tests that check the fast path against it. */
SPU__SF_V2(spu_fa_ref, spu__fa_lane(x, y))
SPU__SF_V2(spu_fs_ref, spu__fa_lane(x, y ^ 0x80000000u))
SPU__SF_V2(spu_fm_ref, spu__fm_lane(x, y))
SPU__SF_V3(spu_fma_ref,  spu__fma_lane(x, y, z, 0, 0))
SPU__SF_V3(spu_fms_ref,  spu__fma_lane(x, y, z, 0, 0x80000000u))
SPU__SF_V3(spu_fnms_ref, spu__fma_lane(x, y, z, 0x80000000u, 0))
/* Compares (always extended range): any two zeros are equal and never greater. Nonzero
 * magnitudes order like their bit patterns. */
static inline int64_t spu__sf_key(uint32_t x) {
    if (!(x & 0x7F800000u)) return 0;
    const int64_t m = x & 0x7FFFFFFFu;
    return (x & 0x80000000u) ? -m : m;
}
static inline int64_t spu__sf_mag(uint32_t x) { return (x & 0x7F800000u) ? (int64_t)(x & 0x7FFFFFFFu) : 0; }
SPU__SF_V2(spu_fceq_ref,  spu__sf_key(x) == spu__sf_key(y) ? 0xFFFFFFFFu : 0u)
SPU__SF_V2(spu_fcgt_ref,  spu__sf_key(x) >  spu__sf_key(y) ? 0xFFFFFFFFu : 0u)
SPU__SF_V2(spu_fcmeq_ref, spu__sf_mag(x) == spu__sf_mag(y) ? 0xFFFFFFFFu : 0u)
SPU__SF_V2(spu_fcmgt_ref, spu__sf_mag(x) >  spu__sf_mag(y) ? 0xFFFFFFFFu : 0u)
#if (defined(__SSE2__) || defined(_M_X64)) && !defined(SPU_SCALAR_HELPERS)
#include <emmintrin.h>
/* SSE2 forms (tests/test_spu_helpers.c and test_spu_float_exact.c check them against the _ref
 * loops, which compilers leave scalar and branchy). Two words order like sign-magnitude integers
 * unless both are zeros, and a denormal is one: then the exponents have no bit set in either. */
static inline __m128i spu__sse_zeros(__m128i x, __m128i y) {
    return _mm_cmpeq_epi32(_mm_and_si128(_mm_or_si128(x, y), _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
}
static inline __m128i spu__sse_gt(__m128i x, __m128i y) {       /* both negative: the order of the inverted words */
    const __m128i neg = _mm_srai_epi32(_mm_and_si128(x, y), 31);
    return _mm_cmpgt_epi32(_mm_xor_si128(x, neg), _mm_xor_si128(y, neg));
}
#define SPU__SSE_CMP(name, mask, r) static inline u128 name(u128 a, u128 b) { \
    __m128i x, y; memcpy(&x, &a, 16); memcpy(&y, &b, 16); \
    x = _mm_and_si128(x, _mm_set1_epi32(mask)); y = _mm_and_si128(y, _mm_set1_epi32(mask)); \
    const __m128i z = spu__sse_zeros(x, y), v = r; u128 out; memcpy(&out, &v, 16); return out; }
SPU__SSE_CMP(spu_fceq,  -1,         _mm_or_si128(z, _mm_cmpeq_epi32(x, y)))
SPU__SSE_CMP(spu_fcgt,  -1,         _mm_andnot_si128(z, spu__sse_gt(x, y)))
SPU__SSE_CMP(spu_fcmeq, 0x7FFFFFFF, _mm_or_si128(z, _mm_cmpeq_epi32(x, y)))
SPU__SSE_CMP(spu_fcmgt, 0x7FFFFFFF, _mm_andnot_si128(z, _mm_cmpgt_epi32(x, y)))
#undef SPU__SSE_CMP
#else
static inline u128 spu_fceq(u128 a, u128 b)  { return spu_fceq_ref(a, b); }
static inline u128 spu_fcgt(u128 a, u128 b)  { return spu_fcgt_ref(a, b); }
static inline u128 spu_fcmeq(u128 a, u128 b) { return spu_fcmeq_ref(a, b); }
static inline u128 spu_fcmgt(u128 a, u128 b) { return spu_fcmgt_ref(a, b); }
#endif
#undef SPU__SF_V2
#undef SPU__SF_V3

/* cflts / cfltu: value * 2^(173 - i8), truncated toward zero, saturating to the integer range.
 * csflt / cuflt: integer / 2^(155 - i8) as an extended-range single (truncated). The ISA leaves
 * scales outside 0..127 undefined; these compute the same formula for them.
 *
 * cflts/cfltu do NOT convert an exponent-0 input (zero or denormal) to zero: its significand is 0,
 * but the saturating conversion still saturates on the shift amount sh = be + 23 - i8, so sh >= 8
 * gives 0x7FFFFFFF / 0x80000000 (signed, by sign) and sh >= 9 gives 0xFFFFFFFF (unsigned, sign 0;
 * a negative input is 0 as always and sh == 8 does not saturate unsigned). Console probe, CECHC04
 * on FW 4.81: a sweep of both ops at I8 0..16 (129024 lanes) is reproduced by this rule for every
 * lane with sh < 264, the cfltu lanes at sh == 264 and every negative cfltu lane. With m = 0 for
 * be == 0 it needs no separate exponent-0 branch, and for i8 >= 15 (sh <= 263) it is the formula
 * these functions always had.
 *
 * sh >= 264 is reachable only for i8 <= 14 (be >= 241 + i8). There the console leaves the
 * saturating path and the result is NOT modelled: 2899 observed lanes (cflts at sh >= 264, cfltu
 * at sh > 264 with the sign clear, NaN-class exponents included) fit no rule, and none of them
 * equals the saturation below. Those lanes keep it for direct callers only; the interpreter and
 * the lifter ask spu_cfl_unmodelled_lane() and halt at the word instead of executing it. */
static inline uint32_t spu__cfl_lane(uint32_t x, int scale, int is_unsigned) {
    const uint32_t be = (x >> 23) & 0xFFu;
    const uint32_t m = be ? ((x & 0x7FFFFFu) | 0x800000u) : 0u;   /* exponent 0: significand 0 */
    const int sh = (int)be - 150 + scale, neg = (x >> 31) != 0;  /* = be + 23 - i8 */
    if (is_unsigned) {
        if (neg) return 0;
        if (sh >= 9) return 0xFFFFFFFFu;                   /* >= 2^32 */
        return sh >= 0 ? m << sh : (sh <= -24 ? 0 : m >> -sh);
    }
    if (sh >= 8) return neg ? 0x80000000u : 0x7FFFFFFFu;   /* magnitude >= 2^31 */
    const uint32_t v = sh >= 0 ? m << sh : (sh <= -24 ? 0 : m >> -sh);
    return neg ? 0u - v : v;
}
/* The first lane (0..3) of `a` whose cflts (is_unsigned = 0) / cfltu (1) result at scale `i8` the
 * model does not know, or -1 when every lane is modelled. A lane is unmodelled when sh >= 264,
 * except for cfltu, where a negative lane (always 0) and the sh == 264 lane (0xFFFFFFFF) were
 * measured. sh <= 263 for i8 >= 15, so those scales return -1 at once. The interpreter and the
 * lifter use this to halt (fail closed) instead of guessing. */
static inline int spu_cfl_unmodelled_lane(u128 a, int i8, int is_unsigned) {
    i8 &= 0xFF;
    if (i8 > 14) return -1;
    for (int i = 0; i < 4; i++) {
        const uint32_t x = a._u32[i];
        const int sh = (int)((x >> 23) & 0xFFu) + 23 - i8;
        if (sh < 264) continue;
        if (is_unsigned && ((x >> 31) != 0 || sh == 264)) continue;
        return i;
    }
    return -1;
}
static inline u128 spu_cflts_ref(u128 a, int i8) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = spu__cfl_lane(a._u32[i], 173 - (i8 & 0xFF), 0); return r; }
static inline u128 spu_cfltu_ref(u128 a, int i8) { u128 r; for (int i = 0; i < 4; i++) r._u32[i] = spu__cfl_lane(a._u32[i], 173 - (i8 & 0xFF), 1); return r; }
static inline u128 spu_csflt_ref(u128 a, int i8) { u128 r; for (int i = 0; i < 4; i++) { const int32_t v = a._s32[i];
    r._u32[i] = v ? spu__sf_pack(v < 0 ? 0x80000000u : 0, v < 0 ? 0u - (uint32_t)v : (uint32_t)v, -(155 - (i8 & 0xFF))) : 0; } return r; }
static inline u128 spu_cuflt_ref(u128 a, int i8) { u128 r; for (int i = 0; i < 4; i++) { const uint32_t v = a._u32[i];
    r._u32[i] = v ? spu__sf_pack(0, v, -(155 - (i8 & 0xFF))) : 0; } return r; }

#if defined(SPU__X86_FA)
/* csflt/cuflt under SPU_FLOAT_RZ on x86: the host's conversion truncates too. Scaling by
 * 2^-(155 - i8) is exact: from i8 = 29 up neither the factor nor a result is a denormal.
 * cuflt: 2^23 + the low half, plus 2^39 + the high half * 2^16 - (2^39 + 2^23). The second part is
 * exact, so the one addition is the one truncation. */
SPU__XR_INLINE u128 spu__xr_cxflt(__m128 r, int i8) {
    r = _mm_mul_ps(r, _mm_castsi128_ps(_mm_set1_epi32((i8 - 28) << 23)));
    u128 o; memcpy(&o, &r, 16); return o;
}
SPU__XR_INLINE u128 spu__xr_csflt(u128 a, int i8) {
    __m128 r;
#ifdef __AVX__
    __asm__("vcvtdq2ps %1, %0" : "=x"(r) : "x"(spu__xr_ld(a)));
#else
    __asm__("cvtdq2ps %1, %0" : "=x"(r) : "x"(spu__xr_ld(a)));
#endif
    return spu__xr_cxflt(r, i8);
}
SPU__XR_INLINE u128 spu__xr_cuflt(u128 a, int i8) {
    const __m128i v = _mm_castps_si128(spu__xr_ld(a));
    const __m128 lo = _mm_castsi128_ps(_mm_blend_epi16(v, _mm_set1_epi32(0x4B000000), 0xAA));
    const __m128 hi = _mm_castsi128_ps(_mm_blend_epi16(_mm_srli_epi32(v, 16), _mm_set1_epi32(0x53000000), 0xAA));
    return spu__xr_cxflt(spu__xr_add(_mm_sub_ps(hi, _mm_castsi128_ps(_mm_set1_epi32(0x53000080))), lo), i8);
}
#define SPU__XR_CXFLT(op, a, i8) \
    if (((i8) & 0xFF) >= 29 && ((i8) & 0xFF) <= 155 && g_spu_float_rz) return spu__xr_##op(a, (i8) & 0xFF)
#else
#define SPU__XR_CXFLT(op, a, i8) (void)0
#endif

/* fi -- Floating Interpolate (SPU ISA v1.2, p. 219; frest/frsqest output
 * format p. 215; single-precision rules section 9.1).
 *
 * rb holds an estimate as produced by frest/frsqest: sign S, biased exponent E,
 * a 13-bit BaseFraction and a 10-bit StepFraction. ra supplies Y = 0.ra[13:31]
 * (its low 19 bits, binary point above them). The result is
 *
 *     (-1)^S * (1.BaseFraction - 0.000StepFraction * Y) * 2^(E - 127)
 *
 * 1.BaseFraction is (2^13 + base) * 2^-13 and 0.000StepFraction is
 * step * 2^-13, so with Y = y * 2^-19 every term is an integer multiple of
 * 2^-32: the subtraction is exact in 64-bit fixed point. The magnitude lies in
 * (7/8, 2), so it needs at most one left shift to normalise; the fraction is
 * then truncated to 23 bits (truncation is the only SPU rounding mode). An
 * exponent-0 estimate is a zero operand, and a result whose exponent would
 * drop below 1 underflows -- both give +0, the only zero the SPU produces.
 * Exponent 255 is ordinary extended range, so 1/0 stays at the top of it. */
static inline u128 spu_fi_ref(u128 a, u128 b) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        const uint32_t est = b._u32[i];
        const uint32_t sign = est & 0x80000000u;
        int exp = (int)((est >> 23) & 0xFFu);
        const uint64_t base = (est >> 10) & 0x1FFFu;          /* BaseFraction, 13 bits */
        const uint64_t step = est & 0x3FFu;                   /* StepFraction, 10 bits */
        const uint64_t y    = a._u32[i] & 0x7FFFFu;           /* Y numerator, 19 bits */
        if (exp == 0) { r._u32[i] = 0; continue; }
        /* magnitude * 2^32: (2^13 + base) * 2^19 - step * y */
        uint64_t m = ((((uint64_t)1 << 13) | base) << 19) - step * y;
        if (m < ((uint64_t)1 << 32)) {                        /* below 1.0: normalise */
            m <<= 1;
            if (--exp == 0) { r._u32[i] = 0; continue; }      /* underflow -> +0 */
        }
        const uint32_t frac = (uint32_t)((m >> 9) & 0x7FFFFFu); /* drop the hidden 1, truncate */
        r._u32[i] = sign | ((uint32_t)exp << 23) | frac;
    }
    return r;
}

/* ---- double precision: IEEE, round to nearest (see the header of this section) ---- */
static inline uint64_t spu__dw_get(u128 r, int i) { return ((uint64_t)r._u32[2*i] << 32) | r._u32[2*i+1]; }
static inline void spu__dw_put(u128* r, int i, uint64_t u) { r->_u32[2*i] = (uint32_t)(u >> 32); r->_u32[2*i+1] = (uint32_t)u; }
static inline int spu__d_isnan(uint64_t u) { return (u & 0x7FFFFFFFFFFFFFFFull) > 0x7FF0000000000000ull; }
/* operand: a denormal reads as a zero of the same sign */
static inline double spu__d_in(uint64_t u) {
    if (!(u & 0x7FF0000000000000ull)) u &= 0x8000000000000000ull;
    double d; memcpy(&d, &u, 8); return d;
}
static inline uint64_t spu__d_out(double d) {
    uint64_t u; memcpy(&u, &d, 8);
    return spu__d_isnan(u) ? 0x7FF8000000000000ull : u;
}
#define SPU__D_V2(name, op) static inline u128 name(u128 a, u128 b) { u128 r; for (int i = 0; i < 2; i++) { \
    const uint64_t x = spu__dw_get(a, i), y = spu__dw_get(b, i); \
    spu__dw_put(&r, i, (spu__d_isnan(x) || spu__d_isnan(y)) ? 0x7FF8000000000000ull \
                       : spu__d_out(spu__d_in(x) op spu__d_in(y))); } return r; }
SPU__D_V2(spu_dfa_h_, +)
SPU__D_V2(spu_dfs_h_, -)
SPU__D_V2(spu_dfm_h_, *)
#undef SPU__D_V2
/* dfma = a*b + c, dfms = a*b - c, dfnms = -(a*b - c), dfnma = -(a*b + c); c is rt. Fused. */
static inline u128 spu__dfmx(u128 a, u128 b, u128 c, int negate, int subtract) { u128 r;
    for (int i = 0; i < 2; i++) {
        const uint64_t x = spu__dw_get(a, i), y = spu__dw_get(b, i), z = spu__dw_get(c, i);
        if (spu__d_isnan(x) || spu__d_isnan(y) || spu__d_isnan(z)) { spu__dw_put(&r, i, 0x7FF8000000000000ull); continue; }
        const double zz = subtract ? -spu__d_in(z) : spu__d_in(z);
        const double v = ps3_fma(spu__d_in(x), spu__d_in(y), zz);
        /* Negate the RESULT by its sign bit: written as -fma(..) the compiler may fold it into a
         * negated fused multiply-add, (-x*y) - z, which differs from -(x*y + z) in the sign of an
         * exact zero. */
        const uint64_t u = spu__d_out(v);
        spu__dw_put(&r, i, (negate && !spu__d_isnan(u)) ? u ^ 0x8000000000000000ull : u);
    }
    return r; }
static inline u128 spu_dfma_h_(u128 a, u128 b, u128 t)  { return spu__dfmx(a, b, t, 0, 0); }
static inline u128 spu_dfms_h_(u128 a, u128 b, u128 t)  { return spu__dfmx(a, b, t, 0, 1); }
static inline u128 spu_dfnms_h_(u128 a, u128 b, u128 t) { return spu__dfmx(a, b, t, 1, 1); }
static inline u128 spu_dfnma_h_(u128 a, u128 b, u128 t) { return spu__dfmx(a, b, t, 1, 0); }
/* fesd: the single in word 2i (IEEE format, section 9.2.1) extended to doubleword i: exact,
 * Inf stays Inf, a NaN becomes the default QNaN, a denormal becomes a zero of its own sign
 * (console probe, CECHC04 FW 4.81: 0x80000001..0x807FFFFF gives -0.0; every other input class
 * of the console's full fesd sweep matched).
 * frds: doubleword i rounded (to nearest) to an IEEE single in word 2i, word 2i+1 = 0; a NaN
 * becomes the single default QNaN 0x7FC00000. */
static inline u128 spu_fesd(u128 a) { u128 r;
    for (int i = 0; i < 2; i++) {
        const uint32_t w = a._u32[2*i], be = (w >> 23) & 0xFFu, f = w & 0x7FFFFFu;
        const uint64_t sign = (uint64_t)(w >> 31) << 63;
        uint64_t u;
        if (be == 0)        u = sign;
        else if (be == 255) u = f ? 0x7FF8000000000000ull : (sign | 0x7FF0000000000000ull);
        else                u = sign | ((uint64_t)(be - 127 + 1023) << 52) | ((uint64_t)f << 29);
        spu__dw_put(&r, i, u);
    }
    return r; }
static inline u128 spu_frds_h_(u128 a) { u128 r;
    for (int i = 0; i < 2; i++) {
        const uint64_t u = spu__dw_get(a, i);
        if (spu__d_isnan(u)) { r._u32[2*i] = 0x7FC00000u; r._u32[2*i+1] = 0; continue; }
        const float f = (float)spu__d_in(u);
        uint32_t w; memcpy(&w, &f, 4);
        r._u32[2*i] = w; r._u32[2*i+1] = 0;
    }
    return r; }


/* ---- SPU double-precision (2 doubles/reg; dword i = words 2i(high),2i+1(low)).
 * Reassemble via _u32 -- our u128 is host-LE, so a naive _f64[i] would SWAP the
 * two words. Semantics from RPCS3 SPUInterpreter (DFASM / DFMA / FESD / FRDS). ---- */
static inline double spu__dget(u128 r, int i) {
    uint64_t u = ((uint64_t)r._u32[i*2] << 32) | r._u32[i*2+1];
    double d; memcpy(&d, &u, sizeof d); return d;
}
static inline void spu__dset(u128* r, int i, double d) {
    uint64_t u; memcpy(&u, &d, sizeof u);
    r->_u32[i*2] = (uint32_t)(u >> 32); r->_u32[i*2+1] = (uint32_t)u;
}
/* double FMA family: c = rt (accumulator, 3-register). The SPU DFMA family is FUSED (single rounding). */
/* Singles occupy preferred words 0 and 2 when converting doubleword lanes. */
/* mpyhhu: high-16 x high-16 of each word, unsigned, full 32-bit product. */
static inline u128 spu_mpyhhu_ref(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)a._u16[2*i+1]*(uint32_t)b._u16[2*i+1]; return r; }
/* cgx: extended carry-generate, carry-in = low bit of old rt (RPCS3 CGX). */
static inline u128 spu_cgx_ref(u128 a, u128 b, u128 t){ u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)(((uint64_t)(t._u32[i]&1u)+a._u32[i]+b._u32[i])>>32); return r; }

/* ---- remaining SPU ISA ops (RPCS3 SPUInterpreter: EQV/ABSDB/AVGB/MPYHHA/
 * MPYHHAU/XORBI). Completes the lifter's opcode coverage. ---- */
static inline u128 spu_eqv(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++) r._u32[i]=~(a._u32[i]^b._u32[i]); return r; }
static inline u128 spu_xorbi(u128 a, int32_t imm){ u128 r; for(int i=0;i<16;i++) r._u8[i]=(uint8_t)(a._u8[i]^(uint8_t)imm); return r; }
static inline u128 spu_absdb_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<16;i++){ uint8_t x=a._u8[i],y=b._u8[i]; r._u8[i]=(uint8_t)(x>y?x-y:y-x); } return r; }
static inline u128 spu_avgb_ref(u128 a, u128 b)   { u128 r; for(int i=0;i<16;i++) r._u8[i]=(uint8_t)(((uint32_t)a._u8[i]+(uint32_t)b._u8[i]+1u)>>1); return r; }
/* mpyhha/mpyhhau: high-16 x high-16, ACCUMULATE into rt (3-register). */
static inline u128 spu_mpyhha_ref(u128 a, u128 b, u128 t)  { u128 r; for(int i=0;i<4;i++) r._s32[i]=t._s32[i]+(int32_t)a._s16[2*i+1]*(int32_t)b._s16[2*i+1]; return r; }
static inline u128 spu_mpyhhau_ref(u128 a, u128 b, u128 t) { u128 r; for(int i=0;i<4;i++) r._u32[i]=t._u32[i]+(uint32_t)a._u16[2*i+1]*(uint32_t)b._u16[2*i+1]; return r; }

/* Double precision is IEEE round to nearest with denormals, and the double -> single of frds
 * rounds to nearest too. A thread running with SPU_FLOAT_RZ's FPCR (round toward zero,
 * flush-to-zero; on x86 MXCSR's, with DAZ) computes them with the default: the operands and the
 * result pass through empty asm statements placed between the two FPCR writes, so the compiler
 * cannot move a double op outside them. Double precision is rare in SPU code; the two writes
 * (~20 ns) only happen on such a thread. */
#if defined(__aarch64__)
static inline uint64_t spu__fpcr_now(void) { uint64_t v; __asm__ volatile("mrs %0, fpcr" : "=r"(v)); return v; }
static inline void spu__fpcr_put(uint64_t v) { __asm__ volatile("msr fpcr, %0" :: "r"(v)); }
#define SPU__DP_RN1(f) static inline u128 f(u128 a) { const uint64_t m = spu__fpcr_now(); \
    if (__builtin_expect(m == 0, 1)) return f##_h_(a); \
    spu__fpcr_put(0); __asm__ volatile("" : "+m"(a)); u128 r = f##_h_(a); \
    __asm__ volatile("" : "+m"(r)); spu__fpcr_put(m); return r; }
#define SPU__DP_RN2(f) static inline u128 f(u128 a, u128 b) { const uint64_t m = spu__fpcr_now(); \
    if (__builtin_expect(m == 0, 1)) return f##_h_(a, b); \
    spu__fpcr_put(0); __asm__ volatile("" : "+m"(a), "+m"(b)); u128 r = f##_h_(a, b); \
    __asm__ volatile("" : "+m"(r)); spu__fpcr_put(m); return r; }
#define SPU__DP_RN3(f) static inline u128 f(u128 a, u128 b, u128 c) { const uint64_t m = spu__fpcr_now(); \
    if (__builtin_expect(m == 0, 1)) return f##_h_(a, b, c); \
    spu__fpcr_put(0); __asm__ volatile("" : "+m"(a), "+m"(b), "+m"(c)); u128 r = f##_h_(a, b, c); \
    __asm__ volatile("" : "+m"(r)); spu__fpcr_put(m); return r; }
#elif defined(__x86_64__) || defined(_M_X64)
/* x86: SPU_MXCSR_RZFZ (rounding control, FTZ, DAZ) cleared for the op, the exception masks and
 * flags kept; the same empty asm statements hold the op between the two writes. */
#include <xmmintrin.h>
#define SPU__DP_RN1(f) static inline u128 f(u128 a) { const unsigned m = _mm_getcsr(); \
    if (__builtin_expect(!(m & SPU_MXCSR_RZFZ), 1)) return f##_h_(a); \
    _mm_setcsr(m & ~SPU_MXCSR_RZFZ); __asm__ volatile("" : "+m"(a)); u128 r = f##_h_(a); \
    __asm__ volatile("" : "+m"(r)); _mm_setcsr(m); return r; }
#define SPU__DP_RN2(f) static inline u128 f(u128 a, u128 b) { const unsigned m = _mm_getcsr(); \
    if (__builtin_expect(!(m & SPU_MXCSR_RZFZ), 1)) return f##_h_(a, b); \
    _mm_setcsr(m & ~SPU_MXCSR_RZFZ); __asm__ volatile("" : "+m"(a), "+m"(b)); u128 r = f##_h_(a, b); \
    __asm__ volatile("" : "+m"(r)); _mm_setcsr(m); return r; }
#define SPU__DP_RN3(f) static inline u128 f(u128 a, u128 b, u128 c) { const unsigned m = _mm_getcsr(); \
    if (__builtin_expect(!(m & SPU_MXCSR_RZFZ), 1)) return f##_h_(a, b, c); \
    _mm_setcsr(m & ~SPU_MXCSR_RZFZ); __asm__ volatile("" : "+m"(a), "+m"(b), "+m"(c)); u128 r = f##_h_(a, b, c); \
    __asm__ volatile("" : "+m"(r)); _mm_setcsr(m); return r; }
#else
#define SPU__DP_RN1(f) static inline u128 f(u128 a) { return f##_h_(a); }
#define SPU__DP_RN2(f) static inline u128 f(u128 a, u128 b) { return f##_h_(a, b); }
#define SPU__DP_RN3(f) static inline u128 f(u128 a, u128 b, u128 c) { return f##_h_(a, b, c); }
#endif
SPU__DP_RN2(spu_dfa) SPU__DP_RN2(spu_dfs) SPU__DP_RN2(spu_dfm)
SPU__DP_RN3(spu_dfma) SPU__DP_RN3(spu_dfms) SPU__DP_RN3(spu_dfnms) SPU__DP_RN3(spu_dfnma)
SPU__DP_RN1(spu_frds)
/* dfceq, dfcmeq, dfcgt, dfcmgt and dftsv have no helpers: a CBE SPU raises an
 * invalid-instruction error for each (console probe, CECHC04 on FW 4.81), so the
 * interpreter decodes the words as invalid and the lifter emits that stop. */
/* Compatibility only: SPU sources lifted before #793 still call these, and a
 * port should not stop building because its lift is older than the toolkit.
 * The lifter no longer emits them; relift to get the console behaviour. */
static inline u128 spu_dfceq_h_(u128 a, u128 b)  { u128 r; for(int i=0;i<2;i++){ uint64_t m=(spu__dget(a,i)==spu__dget(b,i))?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } return r; }
static inline u128 spu_dfcmeq_h_(u128 a, u128 b) { u128 r; for(int i=0;i<2;i++){ double x=spu__dget(a,i),y=spu__dget(b,i); if(x<0)x=-x; if(y<0)y=-y; uint64_t m=(x==y)?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } return r; }
static inline u128 spu_dfcgt_h_(u128 a, u128 b)  { u128 r; for(int i=0;i<2;i++){ uint64_t m=(spu__dget(a,i)>spu__dget(b,i))?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } return r; }
static inline u128 spu_dfcmgt_h_(u128 a, u128 b) { u128 r; for(int i=0;i<2;i++){ double x=spu__dget(a,i),y=spu__dget(b,i); if(x<0)x=-x; if(y<0)y=-y; uint64_t m=(x>y)?~0ull:0ull; r._u32[i*2]=(uint32_t)(m>>32); r._u32[i*2+1]=(uint32_t)m; } return r; }
SPU__DP_RN2(spu_dfceq) SPU__DP_RN2(spu_dfcmeq) SPU__DP_RN2(spu_dfcgt) SPU__DP_RN2(spu_dfcmgt)
/* dftsv rt,ra,I7: double test special value (Cell BE SPU ISA). Each
 * doubleword becomes all ones if it is in any class I7 selects:
 * 0x40 NaN, 0x20 +inf, 0x10 -inf, 0x08 +0, 0x04 -0, 0x02 +denorm, 0x01 -denorm.
 * (RPCS3 stubs it as fatal; this is the ISA definition.) */
static inline uint64_t spu__dftsv1(uint64_t v, uint32_t i7) {
    uint64_t e = (v >> 52) & 0x7FF, f = v & 0xFFFFFFFFFFFFFull; int neg = (int)(v >> 63);
    int t = 0;
    if (e == 0x7FF && f) t |= i7 & 0x40;
    if (e == 0x7FF && !f) t |= i7 & (neg ? 0x10 : 0x20);
    if (e == 0 && !f) t |= i7 & (neg ? 0x04 : 0x08);
    if (e == 0 && f) t |= i7 & (neg ? 0x01 : 0x02);
    return t ? ~0ull : 0ull;
}
static inline u128 spu_dftsv(u128 a, int32_t imm){ u128 r;
    for (int i = 0; i < 2; i++) { uint64_t v = (uint64_t)a._u32[2*i] << 32 | a._u32[2*i+1];
        uint64_t m = spu__dftsv1(v, (uint32_t)imm & 0x7F); r._u32[2*i] = (uint32_t)(m >> 32); r._u32[2*i+1] = (uint32_t)m; }
    return r; }

/* ---- Phase 2: register-variable shifts/rotates ---- */
static inline u128 spu_shl_ref(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++){ uint32_t sh=b._u32[i]&0x3F; r._u32[i]=(sh>31)?0:(a._u32[i]<<sh); } return r; }
static inline u128 spu_shlh_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<8;i++){ uint32_t sh=b._u16[i]&0x1F; r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]<<sh); } return r; }
static inline u128 spu_rot_ref(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++){ uint32_t sh=b._u32[i]&31; r._u32[i]= sh ? ((a._u32[i]<<sh)|(a._u32[i]>>(32-sh))) : a._u32[i]; } return r; }
static inline u128 spu_roth_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<8;i++){ uint32_t sh=b._u16[i]&15; r._u16[i]= sh ? (uint16_t)((a._u16[i]<<sh)|(a._u16[i]>>(16-sh))) : a._u16[i]; } return r; }
static inline u128 spu_shlqbi_ref(u128 a, u128 b){ int sh=b._u32[0]&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
static inline u128 spu_rotqbi_ref(u128 a, u128 b){ int sh=b._u32[0]&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nhi=(hi<<sh)|(lo>>(64-sh)), nlo=(lo<<sh)|(hi>>(64-sh));
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
#if SPU_X86
static inline u128 spu_shlqbi(u128 a, u128 b) {
    const __m128i v = spu__xl(a);
    return spu__xs(spu__xshlqb(v, _mm_srli_si128(v, 4), (int)(b._u32[0] & 7)));
}
static inline u128 spu_rotqbi(u128 a, u128 b) {
    const __m128i v = spu__xl(a);
    return spu__xs(spu__xshlqb(v, _mm_shuffle_epi32(v, _MM_SHUFFLE(0, 3, 2, 1)), (int)(b._u32[0] & 7)));
}
#else
static inline u128 spu_shlqbi(u128 a, u128 b) { return spu_shlqbi_ref(a, b); }
static inline u128 spu_rotqbi(u128 a, u128 b) { return spu_rotqbi_ref(a, b); }
#endif
static inline u128 spu_shlqby_ref(u128 a, u128 b){ int sh=b._u32[0]&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i+sh; if(s<16) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_shlqby(u128 a, u128 b) {
    return spu__perm(a, vaddq_u8(spu__iota(), vdupq_n_u8((uint8_t)(b._u32[0] & 0x1F))));
}
#elif SPU_X86
static inline u128 spu_shlqby(u128 a, u128 b) {
    return spu__xperm(a, spu__xshl((int)(b._u32[0] & 0x1F)));
}
#else
static inline u128 spu_shlqby(u128 a, u128 b) { return spu_shlqby_ref(a, b); }
#endif
static inline u128 spu_rotqby_ref(u128 a, u128 b){ int sh=b._u32[0]&0x0F; u128 r; for(int i=0;i<16;i++) r._u8[SPU_W(i)]=a._u8[SPU_W((i+sh)&0x0F)]; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_rotqby(u128 a, u128 b) {
    return spu__perm(a, vandq_u8(vaddq_u8(spu__iota(), vdupq_n_u8((uint8_t)b._u32[0])), vdupq_n_u8(15)));
}
#elif SPU_X86
#if defined(PS3RECOMP_SPU_VECTOR_LOOKUP)
static inline u128 spu_rotqby(u128 a, u128 b) {
    static const unsigned char indices[16][16]={
        {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15},
        {7,0,1,2,11,4,5,6,15,8,9,10,3,12,13,14},
        {6,7,0,1,10,11,4,5,14,15,8,9,2,3,12,13},
        {5,6,7,0,9,10,11,4,13,14,15,8,1,2,3,12},
        {4,5,6,7,8,9,10,11,12,13,14,15,0,1,2,3},
        {11,4,5,6,15,8,9,10,3,12,13,14,7,0,1,2},
        {10,11,4,5,14,15,8,9,2,3,12,13,6,7,0,1},
        {9,10,11,4,13,14,15,8,1,2,3,12,5,6,7,0},
        {8,9,10,11,12,13,14,15,0,1,2,3,4,5,6,7},
        {15,8,9,10,3,12,13,14,7,0,1,2,11,4,5,6},
        {14,15,8,9,2,3,12,13,6,7,0,1,10,11,4,5},
        {13,14,15,8,1,2,3,12,5,6,7,0,9,10,11,4},
        {12,13,14,15,0,1,2,3,4,5,6,7,8,9,10,11},
        {3,12,13,14,7,0,1,2,11,4,5,6,15,8,9,10},
        {2,3,12,13,6,7,0,1,10,11,4,5,14,15,8,9},
        {1,2,3,12,5,6,7,0,9,10,11,4,13,14,15,8}};
    return spu__xs(_mm_shuffle_epi8(spu__xl(a),_mm_loadu_si128((const __m128i*)indices[b._u32[0]&15])));
}
#else
static inline u128 spu_rotqby(u128 a, u128 b) {
    return spu__xperm(a, spu__xrot((int)b._u32[0]));
}
#endif
#else
static inline u128 spu_rotqby(u128 a, u128 b) { return spu_rotqby_ref(a, b); }
#endif
static inline u128 spu_shlqbybi_ref(u128 a, u128 b){ int sh=(b._u32[0]>>3)&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i+sh; if(s<16) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_shlqbybi(u128 a, u128 b) {
    return spu__perm(a, vaddq_u8(spu__iota(), vdupq_n_u8((uint8_t)((b._u32[0] >> 3) & 0x1F))));
}
#elif SPU_X86
static inline u128 spu_shlqbybi(u128 a, u128 b) {
    return spu__xperm(a, spu__xshl((int)((b._u32[0] >> 3) & 0x1F)));
}
#else
static inline u128 spu_shlqbybi(u128 a, u128 b) { return spu_shlqbybi_ref(a, b); }
#endif
static inline u128 spu_rotqbybi_ref(u128 a, u128 b){ int sh=(b._u32[0]>>3)&0x0F; u128 r; for(int i=0;i<16;i++) r._u8[SPU_W(i)]=a._u8[SPU_W((i+sh)&0x0F)]; return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_rotqbybi(u128 a, u128 b) {
    return spu__perm(a, vandq_u8(vaddq_u8(spu__iota(), vdupq_n_u8((uint8_t)(b._u32[0] >> 3))), vdupq_n_u8(15)));
}
#elif SPU_X86
static inline u128 spu_rotqbybi(u128 a, u128 b) {
    return spu__xperm(a, spu__xrot((int)(b._u32[0] >> 3)));
}
#else
static inline u128 spu_rotqbybi(u128 a, u128 b) { return spu_rotqbybi_ref(a, b); }
#endif

/* ---- Phase 2: rotmahi ---- */
static inline u128 spu_rotmahi_ref(u128 a, int i7) { u128 r; int sh=(0-i7)&0x1F; for(int i=0;i<8;i++) r._s16[i]=(sh>15)?(a._s16[i]>>15):(a._s16[i]>>sh); return r; }

/* ---- Phase 2: byte/half immediate compares ---- */
static inline u128 spu_ceqbi_ref(u128 a, int32_t imm)  { u128 r; uint8_t v=(uint8_t)imm; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]==v)?0xFFu:0; return r; }
static inline u128 spu_ceqhi_ref(u128 a, int32_t imm)  { u128 r; int16_t v=(int16_t)imm; for(int i=0;i<8;i++) r._u16[i]=(a._s16[i]==v)?0xFFFFu:0; return r; }
static inline u128 spu_clgtbi_ref(u128 a, int32_t imm) { u128 r; uint8_t v=(uint8_t)imm; for(int i=0;i<16;i++) r._u8[i]=(a._u8[i]>v)?0xFFu:0; return r; }
static inline u128 spu_clgthi_ref(u128 a, int32_t imm) { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=(a._u16[i]>v)?0xFFFFu:0; return r; }
static inline u128 spu_cgthi_ref(u128 a, int32_t imm)  { u128 r; int16_t v=(int16_t)imm; for(int i=0;i<8;i++) r._u16[i]=(a._s16[i]>v)?0xFFFFu:0; return r; }
static inline u128 spu_cgtbi_ref(u128 a, int32_t imm)  { u128 r; int8_t v=(int8_t)imm; for(int i=0;i<16;i++) r._u8[i]=(a._s8[i]>v)?0xFFu:0; return r; }

/* ---- Phase 2: misc one-offs ---- */
static inline u128 spu_fscrrd(u128 a) { (void)a; return spu_zero(); }
static inline u128 spu_gb_ref(u128 a) {
    uint32_t v = ((a._u32[0]&1)<<3)|((a._u32[1]&1)<<2)|((a._u32[2]&1)<<1)|(a._u32[3]&1);
    u128 r = spu_zero(); r._u32[0]=v; return r;
}
static inline u128 spu_gbh_ref(u128 a) {
    /* gather LSB of each SPU halfword H into bit (7-H). SPU halfword H maps to
     * our _u16[H^1] (the within-word halfword swap of the value layout). */
    uint32_t v=0; for(int i=0;i<8;i++) v |= ((uint32_t)(a._u16[i^1]&1) << (7-i));
    u128 r = spu_zero(); r._u32[0]=v; return r;
}
/* gather LSB of each SPU byte i into bit (15-i); exact inverse of spu_fsmb.
 * SPU byte i lives at our _u8[SPU_W(i)] (byte-reversed within each word). */
static inline u128 spu_gbb_ref(u128 a) {
    uint32_t v=0; for(int i=0;i<16;i++) v |= ((uint32_t)(a._u8[SPU_W(i)]&1) << (15-i));
    u128 r = spu_zero(); r._u32[0]=v; return r;
}
static inline u128 spu_cg_ref(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)(((uint64_t)a._u32[i]+(uint64_t)b._u32[i])>>32); return r; }
/* sumb: sum the 4 bytes of each word. Per CBEA, RT halfword 2i (the HIGH half of
 * word i) = sum of RB's 4 bytes of word i; halfword 2i+1 (LOW half) = sum of RA's
 * 4 bytes of word i. Computed on word VALUES so byte order is irrelevant. */
static inline u128 spu_sumb_ref(u128 a, u128 b) {
    u128 r;
    for(int i=0;i<4;i++) {
        uint32_t wa=a._u32[i], wb=b._u32[i];
        uint32_t sa=((wa>>24)&0xFF)+((wa>>16)&0xFF)+((wa>>8)&0xFF)+(wa&0xFF);
        uint32_t sb=((wb>>24)&0xFF)+((wb>>16)&0xFF)+((wb>>8)&0xFF)+(wb&0xFF);
        r._u32[i]=(sb<<16)|sa;
    }
    return r;
}
/* Borrow generate: carry-out of (b + ~a + 1) == (b >= a unsigned ? 1 : 0).
 * The subtract-side sibling of cg; pairs with sf/sfx for extended subtraction. */
static inline u128 spu_bg_ref(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)(((uint64_t)b._u32[i]+(uint64_t)(~a._u32[i])+1u)>>32); return r; }
static inline u128 spu_addx_ref(u128 a, u128 b, u128 t) { u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]+b._u32[i]+(t._u32[i]&1); return r; }
/* LE host: high half of word i = _s16[2i+1], low half = _s16[2i]. */
static inline u128 spu_mpyh_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++) r._s32[i]=((int32_t)a._s16[2*i+1] * (int32_t)b._s16[2*i]) << 16; return r; }
static inline u128 spu_mpyhh_ref(u128 a, u128 b){ u128 r; for(int i=0;i<4;i++) r._s32[i]=(int32_t)a._s16[2*i+1] * (int32_t)b._s16[2*i+1]; return r; }
static inline u128 spu_mpys_ref(u128 a, u128 b) { u128 r; for(int i=0;i<4;i++){ int32_t p=(int32_t)a._s16[2*i]*(int32_t)b._s16[2*i]; r._s32[i]=(int16_t)(p>>16); } return r; }
static inline u128 spu_mpyui_ref(u128 a, int32_t imm) { u128 r; for(int i=0;i<4;i++) r._u32[i]=(uint32_t)a._u16[2*i]*(uint32_t)(uint16_t)imm; return r; }
static const uint32_t spu_frest_fraction_lut[32] = {
    0x7FFBE0, 0x7F87A6, 0x70EF72, 0x708B40, 0x638B12, 0x633AEA, 0x5792C4, 0x574AA0,
    0x4CCA7E, 0x4C9262, 0x430A44, 0x42D62A, 0x3A2E12, 0x39FDFA, 0x3215E4, 0x31F1D2,
    0x2AA9BE, 0x2A85AC, 0x23D59A, 0x23BD8E, 0x1D8576, 0x1D8576, 0x17AD5A, 0x17AD5A,
    0x124543, 0x124543, 0x0D392D, 0x0D392D, 0x08851A, 0x08851A, 0x041D07, 0x041D07
};

static const uint32_t spu_frsqest_fraction_lut[64] = {
    0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D,
    0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
    0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1,
    0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
    0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C,
    0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
    0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4,
    0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA
};

static inline u128 spu_frsqest_ref(u128 a) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        uint32_t bits = a._u32[i];
        uint32_t exp  = (bits >> 23) & 0xFFu;
        uint32_t frac_idx = (bits >> 18) & 0x3Fu;
        uint32_t rexp = (exp == 0u) ? 0xFFu : (190u - (exp + 1u) / 2u);
        uint32_t fraction = spu_frsqest_fraction_lut[frac_idx];
        uint32_t out = (rexp << 23) | (fraction & 0x7FFFFFu);
        memcpy(&r._f32[i], &out, sizeof out);
    }
    return r;
}
/* frest: reciprocal estimate (refined by the following spu_fi Newton step).
 * Full-precision 1/x is exact after fi and >= HW-estimate accuracy. */
static inline u128 spu_frest_ref(u128 a) {
    u128 r;
    for (int i = 0; i < 4; i++) {
        uint32_t bits = a._u32[i];
        uint32_t sign = bits & 0x80000000u;
        uint32_t exp  = (bits >> 23) & 0xFFu;
        uint32_t frac_idx = (bits >> 18) & 0x1Fu;
        /* result biased exponent = 253 - exp (0 for exp >= 253); exp 0 (zero/denormal) gives 255. Fraction from the
         * hardware table. Matches RPCS3's measured spu_frest_{fraction,exponent}_lut for every input. */
        uint32_t rexp = (exp == 0u) ? 255u : (exp >= 253u) ? 0u : (253u - exp);
        uint32_t out = sign | (rexp << 23) | (spu_frest_fraction_lut[frac_idx] & 0x7FFFFFu);
        memcpy(&r._f32[i], &out, sizeof out);
    }
    return r;
}

#if defined(__AVX2__) && !defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
/* The estimate, interpolate and conversion instructions four lanes at a time. Every lane rule
 * above is integer work on the bit fields, so these are exact by construction: no lane falls
 * back. cuflt/csflt read the integer's top bit and next 23 bits from its (exact) double. test_spu_float_est.c
 * checks each one against the scalar reference. */
#include <immintrin.h>
#define SPU__XE_INLINE static inline __attribute__((always_inline))
SPU__XE_INLINE __m128i spu__xe_ld(u128 a) { return _mm_loadu_si128((const __m128i*)a._u32); }
SPU__XE_INLINE u128 spu__xe_st(__m128i v) { u128 r; _mm_storeu_si128((__m128i*)r._u32, v); return r; }
/* the low 32 bits of each 64-bit lane */
SPU__XE_INLINE __m128i spu__xe_narrow(__m256i v) {
    return _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(v, _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6)));
}
/* (2^13 | base) * 2^19 - step * y is 2^32 + d with d = base * 2^19 - step * y (base < 2^13,
 * step * y < 2^29): the magnitude is >= 2^32 exactly when base * 2^19 >= step * y, and its low
 * 32 bits are d mod 2^32 either way, so 32-bit lanes suffice. */
SPU__XE_INLINE u128 spu_fi(u128 a, u128 b) {
    const __m128i est = spu__xe_ld(b), y = _mm_and_si128(spu__xe_ld(a), _mm_set1_epi32(0x7FFFF));
    const __m128i exp = _mm_and_si128(_mm_srli_epi32(est, 23), _mm_set1_epi32(0xFF));
    const __m128i b19 = _mm_slli_epi32(_mm_and_si128(_mm_srli_epi32(est, 10), _mm_set1_epi32(0x1FFF)), 19);
    const __m128i sy = _mm_mullo_epi32(_mm_and_si128(est, _mm_set1_epi32(0x3FF)), y);
    const __m128i big = _mm_cmpeq_epi32(_mm_max_epu32(b19, sy), b19);           /* magnitude >= 1.0 */
    const __m128i d = _mm_sub_epi32(b19, sy);
    const __m128i frac = _mm_and_si128(_mm_blendv_epi8(_mm_srli_epi32(d, 8), _mm_srli_epi32(d, 9), big),
                                       _mm_set1_epi32(0x7FFFFF));
    const __m128i e2 = _mm_sub_epi32(exp, _mm_andnot_si128(big, _mm_set1_epi32(1)));   /* normalised: exp - 1 */
    const __m128i r = _mm_or_si128(_mm_or_si128(_mm_and_si128(est, _mm_set1_epi32((int)0x80000000u)),
                                                _mm_slli_epi32(e2, 23)), frac);
    /* an exponent-0 estimate, or a result normalised down to exponent 0, is +0 */
    const __m128i zero = _mm_or_si128(_mm_cmpeq_epi32(exp, _mm_setzero_si128()), _mm_cmpeq_epi32(e2, _mm_setzero_si128()));
    return spu__xe_st(_mm_andnot_si128(zero, r));
}
/* tbl[idx] for idx < 8 * n, n eight-entry rows: one cross-lane permute per row, then a select
 * on the row number (a gather is slow on several x86 cores for four lanes). */
SPU__XE_INLINE __m128i spu__xe_lut(const uint32_t* tbl, int n, __m128i idx) {
#if defined(PS3RECOMP_SPU_VECTOR_LOOKUP) && defined(__AVX512F__) && defined(__AVX512VL__)
    if(n==4 || n==8){
        __m512i ix=_mm512_castsi128_si512(idx);
        __m512i low=_mm512_permutex2var_epi32(_mm512_loadu_si512(tbl),ix,_mm512_loadu_si512(tbl+16));
        if(n==4)return _mm512_castsi512_si128(low);
        __m512i high=_mm512_permutex2var_epi32(_mm512_loadu_si512(tbl+32),ix,_mm512_loadu_si512(tbl+48));
        return _mm_mask_blend_epi32(_mm_test_epi32_mask(idx,_mm_set1_epi32(32)),_mm512_castsi512_si128(low),_mm512_castsi512_si128(high));
    }
#endif

    const __m256i i8 = _mm256_castsi128_si256(idx);
    const __m128i row = _mm_srli_epi32(idx, 3);
    __m128i r = _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i*)tbl), i8));
    for (int k = 1; k < n; k++) {
        const __m128i v = _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i*)(tbl + 8 * k)), i8));
        r = _mm_blendv_epi8(r, v, _mm_cmpeq_epi32(row, _mm_set1_epi32(k)));
    }
    return r;
}
SPU__XE_INLINE u128 spu_frest(u128 a) {
    const __m128i x = spu__xe_ld(a);
    const __m128i exp = _mm_and_si128(_mm_srli_epi32(x, 23), _mm_set1_epi32(0xFF));
    const __m128i idx = _mm_and_si128(_mm_srli_epi32(x, 18), _mm_set1_epi32(0x1F));
    const __m128i frac = _mm_and_si128(spu__xe_lut(spu_frest_fraction_lut, 4, idx), _mm_set1_epi32(0x7FFFFF));
    __m128i rexp = _mm_sub_epi32(_mm_set1_epi32(253), exp);
    rexp = _mm_andnot_si128(_mm_cmpgt_epi32(exp, _mm_set1_epi32(252)), rexp);          /* exp >= 253: 0 */
    rexp = _mm_blendv_epi8(rexp, _mm_set1_epi32(255), _mm_cmpeq_epi32(exp, _mm_setzero_si128()));
    return spu__xe_st(_mm_or_si128(_mm_or_si128(_mm_and_si128(x, _mm_set1_epi32((int)0x80000000u)),
                                                _mm_slli_epi32(rexp, 23)), frac));
}
SPU__XE_INLINE u128 spu_frsqest(u128 a) {
    const __m128i x = spu__xe_ld(a);
    const __m128i exp = _mm_and_si128(_mm_srli_epi32(x, 23), _mm_set1_epi32(0xFF));
    const __m128i idx = _mm_and_si128(_mm_srli_epi32(x, 18), _mm_set1_epi32(0x3F));
    const __m128i frac = _mm_and_si128(spu__xe_lut(spu_frsqest_fraction_lut, 8, idx), _mm_set1_epi32(0x7FFFFF));
    __m128i rexp = _mm_sub_epi32(_mm_set1_epi32(190), _mm_srli_epi32(_mm_add_epi32(exp, _mm_set1_epi32(1)), 1));
    rexp = _mm_blendv_epi8(rexp, _mm_set1_epi32(255), _mm_cmpeq_epi32(exp, _mm_setzero_si128()));
    return spu__xe_st(_mm_or_si128(_mm_slli_epi32(rexp, 23), frac));
}
/* cflts/cfltu: the 24-bit significand shifted by be - 150 + (173 - i8), saturated. An exponent-0
 * lane (zero/denormal) has significand 0 but still saturates on the shift amount (sh >= 8 signed,
 * sh >= 9 unsigned; console probe, see spu__cfl_lane), which m = 0 below models without masking
 * the result afterwards. A lane at sh >= 264 (I8 <= 14) keeps this saturation but is unmodelled
 * unless spu_cfl_unmodelled_lane() says otherwise: the interpreter and the lifter stop on it. */
SPU__XE_INLINE __m128i spu__xe_cfl(u128 a, int i8, int is_unsigned) {
    const __m128i x = spu__xe_ld(a);
    const __m128i be = _mm_and_si128(_mm_srli_epi32(x, 23), _mm_set1_epi32(0xFF));
    const __m128i isz = _mm_cmpeq_epi32(be, _mm_setzero_si128());
    const __m128i m = _mm_andnot_si128(isz, _mm_or_si128(_mm_and_si128(x, _mm_set1_epi32(0x7FFFFF)), _mm_set1_epi32(0x800000)));
    const __m128i sh = _mm_add_epi32(be, _mm_set1_epi32(23 - (i8 & 0xFF)));     /* be - 150 + 173 - i8 */
    const __m128i lsh = _mm_max_epi32(sh, _mm_setzero_si128());
    const __m128i rsh = _mm_max_epi32(_mm_sub_epi32(_mm_setzero_si128(), sh), _mm_setzero_si128());
    __m128i v = _mm_blendv_epi8(_mm_srlv_epi32(m, rsh), _mm_sllv_epi32(m, lsh),
                                _mm_cmpgt_epi32(sh, _mm_set1_epi32(-1)));       /* counts >= 32 give 0 */
    const __m128i neg = _mm_srai_epi32(x, 31);
    if (is_unsigned) {
        v = _mm_or_si128(v, _mm_cmpgt_epi32(sh, _mm_set1_epi32(8)));              /* >= 2^32: all ones */
        return _mm_andnot_si128(neg, v);                                           /* negative: 0 */
    }
    v = _mm_sub_epi32(_mm_xor_si128(v, neg), neg);                                /* negate the negative lanes */
    const __m128i sat = _mm_xor_si128(_mm_set1_epi32(0x7FFFFFFF), neg);           /* 0x7FFFFFFF / 0x80000000 */
    return _mm_blendv_epi8(v, sat, _mm_cmpgt_epi32(sh, _mm_set1_epi32(7)));
}
SPU__XE_INLINE u128 spu_cflts(u128 a, int i8) { return spu__xe_st(spu__xe_cfl(a, i8, 0)); }
SPU__XE_INLINE u128 spu_cfltu(u128 a, int i8) { return spu__xe_st(spu__xe_cfl(a, i8, 1)); }
/* csflt/cuflt: |v| as an exact double gives top = its exponent and the next 23 bits truncated;
 * the result exponent is top + i8 - 28 (= top + 127 - (155 - i8)), saturated / flushed. */
SPU__XE_INLINE __m128i spu__xe_cxflt(__m256d d, __m128i sign, __m128i nz, int i8) {
    const __m256i u = _mm256_castpd_si256(d);
    const __m128i top = _mm_sub_epi32(spu__xe_narrow(_mm256_and_si256(_mm256_srli_epi64(u, 52), _mm256_set1_epi64x(0x7FF))),
                                      _mm_set1_epi32(1023));
    const __m128i frac = _mm_and_si128(spu__xe_narrow(_mm256_srli_epi64(u, 29)), _mm_set1_epi32(0x7FFFFF));
    const __m128i biased = _mm_add_epi32(top, _mm_set1_epi32((i8 & 0xFF) - 28));
    __m128i r = _mm_or_si128(sign, _mm_or_si128(_mm_slli_epi32(biased, 23), frac));
    r = _mm_blendv_epi8(r, _mm_or_si128(sign, _mm_set1_epi32(0x7FFFFFFF)), _mm_cmpgt_epi32(biased, _mm_set1_epi32(255)));
    const __m128i flush = _mm_cmpgt_epi32(_mm_set1_epi32(1), biased);
    return _mm_and_si128(_mm_andnot_si128(flush, r), nz);
}
#if defined(PS3RECOMP_SPU_RZ_FIRST)
#define SPU__XE_CXFLT SPU__XR_SLOW
#else
#define SPU__XE_CXFLT SPU__XE_INLINE
#endif
SPU__XE_CXFLT u128 spu__xe_csflt(u128 a, int i8) {
    const __m128i v = spu__xe_ld(a);
    const __m256d d = _mm256_andnot_pd(_mm256_set1_pd(-0.0), _mm256_cvtepi32_pd(v));          /* |v|, exact */
    const __m128i sign = _mm_and_si128(v, _mm_set1_epi32((int)0x80000000u));
    const __m128i nz = _mm_xor_si128(_mm_cmpeq_epi32(v, _mm_setzero_si128()), _mm_set1_epi32(-1));
    return spu__xe_st(spu__xe_cxflt(d, sign, nz, i8));
}
SPU__XE_CXFLT u128 spu__xe_cuflt(u128 a, int i8) {
    const __m128i v = spu__xe_ld(a);
    /* unsigned -> double: flip the top bit, convert as signed, add 2^31 back (all exact) */
    const __m256d d = _mm256_add_pd(_mm256_cvtepi32_pd(_mm_xor_si128(v, _mm_set1_epi32((int)0x80000000u))),
                                    _mm256_set1_pd(2147483648.0));
    const __m128i nz = _mm_xor_si128(_mm_cmpeq_epi32(v, _mm_setzero_si128()), _mm_set1_epi32(-1));
    return spu__xe_st(spu__xe_cxflt(d, _mm_setzero_si128(), nz, i8));
}
SPU__XE_INLINE u128 spu_csflt(u128 a, int i8) { SPU__XR_CXFLT(csflt, a, i8); return spu__xe_csflt(a, i8); }
SPU__XE_INLINE u128 spu_cuflt(u128 a, int i8) { SPU__XR_CXFLT(cuflt, a, i8); return spu__xe_cuflt(a, i8); }
#elif defined(__aarch64__) && defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS)
#include <arm_neon.h>
/* fi and cflts four lanes at a time on ARM64 (the others keep their references).
 * test_spu_float_est.c checks both against the scalar references.
 *
 * fi: the reference's arithmetic in 32-bit lanes. (2^13 + base) * 2^19 is 2^32 plus
 * u0 = base << 19, so with t = step * y (< 2^29) the magnitude is 2^32 + d, d = u0 - t.
 * Without a borrow (d >= 0) the fraction is d >> 9; with one, u = d mod 2^32 lies in
 * [2^32 - 2^29, 2^32), the value is normalised by one shift and the fraction is
 * (u >> 8) & 0x7FFFFF, one exponent lower. */
static inline u128 spu_fi(u128 a, u128 b) {
    uint32x4_t est, av; memcpy(&est, &b, 16); memcpy(&av, &a, 16);
    const uint32x4_t exp  = vandq_u32(vshrq_n_u32(est, 23), vdupq_n_u32(0xFFu));
    const uint32x4_t u0   = vshlq_n_u32(vandq_u32(vshrq_n_u32(est, 10), vdupq_n_u32(0x1FFFu)), 19);
    const uint32x4_t t    = vmulq_u32(vandq_u32(est, vdupq_n_u32(0x3FFu)), vandq_u32(av, vdupq_n_u32(0x7FFFFu)));
    const uint32x4_t u    = vsubq_u32(u0, t);
    const uint32x4_t brw  = vcltq_u32(u0, t);
    const uint32x4_t frac = vbslq_u32(brw, vandq_u32(vshrq_n_u32(u, 8), vdupq_n_u32(0x7FFFFFu)), vshrq_n_u32(u, 9));
    const uint32x4_t e2   = vaddq_u32(exp, brw);                 /* a borrow lowers it by one */
    uint32x4_t r = vorrq_u32(vorrq_u32(vandq_u32(est, vdupq_n_u32(0x80000000u)), vshlq_n_u32(e2, 23)), frac);
    r = vbicq_u32(r, vorrq_u32(vceqzq_u32(exp), vceqzq_u32(e2))); /* zero operand, underflow: +0 */
    u128 out; memcpy(&out, &r, 16); return out;
}
static inline u128 spu_frest(u128 a)           { return spu_frest_ref(a); }
static inline u128 spu_frsqest(u128 a)         { return spu_frsqest_ref(a); }
/* cflts, scales 0..127: scaling by 2^scale is exact or overflows (an infinity, or
 * FLT_MAX under round-toward-zero, both of which FCVTZS saturates like the SPU), and an
 * underflow truncates to 0 either way. FCVTZS truncates toward zero and saturates
 * exactly as cflts does. Exponent 0 is an SPU zero and exponent 255 an ordinary huge
 * value, so those lanes are patched to 0 and to the saturated bound of their sign.
 * Other scales use the reference. */
static inline u128 spu_cflts(u128 a, int i8) {
    const int scale = 173 - (i8 & 0xFF);
    if (scale < 0 || scale > 127) return spu_cflts_ref(a, i8);
    uint32x4_t x; memcpy(&x, &a, 16);
    const float32x4_t f = vmulq_f32(vreinterpretq_f32_u32(x),
                                    vreinterpretq_f32_u32(vdupq_n_u32((uint32_t)(scale + 127) << 23)));
    uint32x4_t r = vreinterpretq_u32_s32(vcvtq_s32_f32(f));
    const uint32x4_t e = vandq_u32(vshrq_n_u32(x, 23), vdupq_n_u32(0xFFu));
    const uint32x4_t sat = vaddq_u32(vshrq_n_u32(x, 31), vdupq_n_u32(0x7FFFFFFFu));
    r = vbslq_u32(vceqq_u32(e, vdupq_n_u32(0xFFu)), sat, r);
    r = vbicq_u32(r, vceqzq_u32(e));
    u128 out; memcpy(&out, &r, 16); return out;
}
static inline u128 spu_cfltu(u128 a, int i8)   { return spu_cfltu_ref(a, i8); }
static inline u128 spu_csflt(u128 a, int i8)   { return spu_csflt_ref(a, i8); }
static inline u128 spu_cuflt(u128 a, int i8)   { return spu_cuflt_ref(a, i8); }
#else
static inline u128 spu_fi(u128 a, u128 b)      { return spu_fi_ref(a, b); }
static inline u128 spu_frest(u128 a)           { return spu_frest_ref(a); }
static inline u128 spu_frsqest(u128 a)         { return spu_frsqest_ref(a); }
static inline u128 spu_cflts(u128 a, int i8)   { return spu_cflts_ref(a, i8); }
static inline u128 spu_cfltu(u128 a, int i8)   { return spu_cfltu_ref(a, i8); }
static inline u128 spu_csflt(u128 a, int i8)   { SPU__XR_CXFLT(csflt, a, i8); return spu_csflt_ref(a, i8); }
static inline u128 spu_cuflt(u128 a, int i8)   { SPU__XR_CXFLT(cuflt, a, i8); return spu_cuflt_ref(a, i8); }
#endif

/* ---- Phase 3: sign extension ----
 * LE host: low sub-lane = _u8[2i] / _s16[2i] / _s32[2i] (the byte/half/word
 * at the *lower* storage address). Same caveat as the mpy family. */
static inline u128 spu_xsbh_ref(u128 a) { u128 r; for(int i=0;i<8;i++) r._s16[i] = (int8_t)a._u8[2*i]; return r; }
static inline u128 spu_xshw_ref(u128 a) { u128 r; for(int i=0;i<4;i++) r._s32[i] = (int16_t)a._s16[2*i]; return r; }
/* xswd: rt.doubleword[d] = sign_extend_64(ra.word[2d+1]) -- the ODD word of
 * each doubleword, because that is the low half in big-endian order.
 *
 * This read the EVEN words (2d) and wrote the result through _s64, which is a
 * host little-endian lane: writing it puts the value in _u32[2d] (SPU word 2d,
 * the HIGH half) and the sign fill in _u32[2d+1]. Both halves were therefore
 * wrong, and the common case -- a small positive value -- came out as ZERO.
 *
 * You Don't Know Jack's FMOD mixer hit exactly that: a compiler-generated
 * 64-bit multiply helper received `1 * 0` instead of `1 * 16`, so the mixer's
 * block count was zero and it stopped on its own assert. Unlike its siblings
 * xsbh/xshw, whose source and destination swaps cancel, nothing cancels here.
 * Write the two words explicitly. */
static inline u128 spu_xswd_ref(u128 a) {
    u128 r;
    for (int d = 0; d < 2; d++) {
        int32_t v = (int32_t)a._u32[2*d + 1];
        r._u32[2*d]     = (uint32_t)(v >> 31);   /* sign fill (high word) */
        r._u32[2*d + 1] = (uint32_t)v;           /* value      (low word) */
    }
    return r;
}

/* ---- Phase 3: OR across ---- */
static inline u128 spu_orx_ref(u128 a) {
    u128 r = spu_zero();
    r._u32[0] = a._u32[0] | a._u32[1] | a._u32[2] | a._u32[3];
    return r;
}

/* ---- Phase 3: form-select mask from bits ---- */
static inline u128 spu_fsm_ref(u128 a) {
    u128 r; uint32_t v = a._u32[0] & 0xF;
    for(int i=0;i<4;i++) r._u32[i] = ((v>>(3-i))&1) ? 0xFFFFFFFFu : 0;
    return r;
}
/* fsmh: per-halfword mask from 8 bits. SPU halfword H <- bit (7-H); store at
 * our _u16[H^1] (within-word halfword swap of the value layout). Per-halfword
 * both bytes are identical so byte order within a halfword is irrelevant, but
 * the halfword ORDER within each word must be swapped. */
static inline u128 spu_fsmh_ref(u128 a) {
    u128 r; uint32_t v = a._u32[0] & 0xFF;
    for(int i=0;i<8;i++) r._u16[i^1] = ((v>>(7-i))&1) ? 0xFFFFu : 0;
    return r;
}
/* fsmb/fsmbi: per-byte mask from 16 bits. SPU byte position P <- bit (15-P);
 * store at our _u8[SPU_W(P)] (byte-reversed within each word). A bit set at SPU
 * byte P must land at our _u8[SPU_W(P)] so that downstream word arithmetic (e.g.
 * andbi(fsmbi(0x101),-128) building a +0x80 EA offset in the low byte of words
 * 1,3) places the value in the correct byte lane. Raw _u8[P] would put 0x80 in
 * the high byte (bit 31) instead -> wrong DMA EA. */
static inline u128 spu_fsmb_ref(u128 a) {
    u128 r; uint32_t v = a._u32[0] & 0xFFFF;
    for(int i=0;i<16;i++) r._u8[SPU_W(i)] = ((v>>(15-i))&1) ? 0xFFu : 0;
    return r;
}
static inline u128 spu_fsmbi(int32_t imm) {
    u128 r; uint32_t v = imm & 0xFFFF;
    for(int i=0;i<16;i++) r._u8[SPU_W(i)] = ((v>>(15-i))&1) ? 0xFFu : 0;
    return r;
}

/* ---- Phase 3: constant generators (insertion shuffle patterns) ---- */
/* Generate-controls (cbd/chd/cwd/cdd) — insertion selectors for the (now
 * SPU-byte-correct) shufb. Each builds a control in TRUE SPU byte order: the
 * base selects b's SPU byte t at result SPU byte t (selector 0x10+t), and the
 * insert positions select a's preferred scalar bytes -- SPU byte 3 for a byte
 * (selector 0x03), SPU bytes 2,3 for a halfword (0x02,0x03), SPU bytes 0..3 for
 * a word, 0..7 for a doubleword. Every store is mapped through SPU_W to land at
 * the right host index. Verified to compose correctly with the fixed shufb for
 * both cbd-generated and immediate/LS-constant controls. */
/* The base pattern (selector 0x10+t at SPU byte t) is these four host words; the loops that
 * built it byte by byte were a visible cost (cbd/chd is how the SPU stores a byte/halfword). */
static inline u128 spu__ctl_base(void) {
    u128 r; r._u32[0] = 0x10111213u; r._u32[1] = 0x14151617u; r._u32[2] = 0x18191A1Bu; r._u32[3] = 0x1C1D1E1Fu;
    return r;
}
static inline u128 spu_cbd_pos(int pos) {
    u128 r = spu__ctl_base();
    r._u8[SPU_W(pos & 0xF)] = 0x03;                 /* a's preferred byte = SPU byte 3 */
    return r;
}
static inline u128 spu_chd_pos(int pos) {
    u128 r = spu__ctl_base();
    /* SPU bytes p, p+1 (p even) are one host halfword: 0x02 at SPU p, 0x03 at p+1. */
    r._u16[(((pos & 0xF) & ~1) >> 1) ^ 1] = 0x0203u;
    return r;
}
static inline u128 spu_cwd_pos(int pos) {
    u128 r = spu__ctl_base();
    r._u32[((pos & 0xF) & ~3) >> 2] = 0x00010203u;   /* a SPU bytes 0..3 (preferred word) */
    return r;
}
static inline u128 spu_cdd_pos(int pos) {
    u128 r = spu__ctl_base();
    const int w = ((pos & 0xF) & ~7) >> 2;            /* a SPU bytes 0..7 (preferred dword) */
    r._u32[w] = 0x00010203u; r._u32[w + 1] = 0x04050607u;
    return r;
}
static inline u128 spu_cbd(u128 a, int i7){ return spu_cbd_pos((int)a._u32[0]+i7); }
static inline u128 spu_chd(u128 a, int i7){ return spu_chd_pos((int)a._u32[0]+i7); }
static inline u128 spu_cwd_ref(u128 a, int i7){ return spu_cwd_pos((int)a._u32[0]+i7); }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_cwd(u128 a, int i7) {
    static const uint32_t base[4] = {0x10111213u, 0x14151617u, 0x18191A1Bu, 0x1C1D1E1Fu}, lane[4] = {0, 1, 2, 3};
    uint32x4_t m = vceqq_u32(vld1q_u32(lane), vdupq_n_u32((((uint32_t)a._u32[0] + (uint32_t)i7) >> 2) & 3));
    return spu__st(vbslq_u32(m, vdupq_n_u32(0x00010203u), vld1q_u32(base)));
}
#elif SPU_X86
static inline u128 spu_cwd(u128 a, int i7) {
    const __m128i m = _mm_cmpeq_epi32(_mm_setr_epi32(0, 1, 2, 3), _mm_set1_epi32((int)((((uint32_t)a._u32[0] + (uint32_t)i7) >> 2) & 3)));
    return spu__xs(_mm_blendv_epi8(_mm_setr_epi32(0x10111213, 0x14151617, 0x18191A1B, 0x1C1D1E1F), _mm_set1_epi32(0x00010203), m));
}
#else
static inline u128 spu_cwd(u128 a, int i7) { return spu_cwd_ref(a, i7); }
#endif
static inline u128 spu_cdd(u128 a, int i7){ return spu_cdd_pos((int)a._u32[0]+i7); }
static inline u128 spu_cbx(u128 a, u128 b){ return spu_cbd_pos((int)(a._u32[0]+b._u32[0])); }
static inline u128 spu_chx(u128 a, u128 b){ return spu_chd_pos((int)(a._u32[0]+b._u32[0])); }
static inline u128 spu_cwx(u128 a, u128 b){ return spu_cwd_pos((int)(a._u32[0]+b._u32[0])); }
static inline u128 spu_cdx(u128 a, u128 b){ return spu_cdd_pos((int)(a._u32[0]+b._u32[0])); }

/* ---- Phase 3: rotate-and-mask family ---- */
static inline u128 spu_rotm_ref(u128 a, u128 b)   { u128 r; for(int i=0;i<4;i++){ uint32_t sh=(0-b._u32[i])&0x3F; r._u32[i]=(sh>31)?0:(a._u32[i]>>sh); } return r; }
static inline u128 spu_rotma_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<4;i++){ uint32_t sh=(0-b._u32[i])&0x3F; r._s32[i]=(sh>31)?(a._s32[i]>>31):(a._s32[i]>>sh); } return r; }
static inline u128 spu_rothm_ref(u128 a, u128 b)  { u128 r; for(int i=0;i<8;i++){ uint32_t sh=(0-b._u16[i])&0x1F; r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]>>sh); } return r; }
static inline u128 spu_rothma_ref(u128 a, u128 b) { u128 r; for(int i=0;i<8;i++){ uint32_t sh=(0-b._u16[i])&0x1F; r._s16[i]=(sh>15)?(a._s16[i]>>15):(a._s16[i]>>sh); } return r; }
static inline u128 spu_rothmi(u128 a, int i7) { u128 r; int sh=(0-i7)&0x1F; for(int i=0;i<8;i++) r._u16[i]=(sh>15)?0:(uint16_t)(a._u16[i]>>sh); return r; }
static inline u128 spu_rotqmbi_ref(u128 a, u128 b)   { int sh=(0-(int)b._u32[0])&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nlo=(lo>>sh)|(hi<<(64-sh)), nhi=(hi>>sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
#if SPU_X86
static inline u128 spu_rotqmbi(u128 a, u128 b) { return spu__xs(spu__xshrqb(spu__xl(a), (0 - (int)b._u32[0]) & 7)); }
#else
static inline u128 spu_rotqmbi(u128 a, u128 b) { return spu_rotqmbi_ref(a, b); }
#endif
static inline u128 spu_rotqmby_ref(u128 a, u128 b)   { int sh=(0-(int)b._u32[0])&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i-sh; if(s>=0) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_rotqmby(u128 a, u128 b) {
    return spu__perm(a, vsubq_u8(spu__iota(), vdupq_n_u8((uint8_t)((0 - (int)b._u32[0]) & 0x1F))));
}
#elif SPU_X86
static inline u128 spu_rotqmby(u128 a, u128 b) {
    return spu__xperm(a, spu__xshr((0 - (int)b._u32[0]) & 0x1F));
}
#else
static inline u128 spu_rotqmby(u128 a, u128 b) { return spu_rotqmby_ref(a, b); }
#endif
static inline u128 spu_rotqmbybi_ref(u128 a, u128 b) { int sh=(0-((int)b._u32[0]>>3))&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i-sh; if(s>=0) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_rotqmbybi(u128 a, u128 b) {
    return spu__perm(a, vsubq_u8(spu__iota(), vdupq_n_u8((uint8_t)((0 - ((int)b._u32[0] >> 3)) & 0x1F))));
}
#elif SPU_X86
static inline u128 spu_rotqmbybi(u128 a, u128 b) {
    return spu__xperm(a, spu__xshr((0 - ((int)b._u32[0] >> 3)) & 0x1F));
}
#else
static inline u128 spu_rotqmbybi(u128 a, u128 b) { return spu_rotqmbybi_ref(a, b); }
#endif
static inline u128 spu_rotqmbii_ref(u128 a, int i7)  { int sh=(0-i7)&7; if(!sh) return a;
    uint64_t hi=((uint64_t)a._u32[0]<<32)|a._u32[1], lo=((uint64_t)a._u32[2]<<32)|a._u32[3];
    uint64_t nlo=(lo>>sh)|(hi<<(64-sh)), nhi=(hi>>sh);
    u128 r; r._u32[0]=(uint32_t)(nhi>>32); r._u32[1]=(uint32_t)nhi; r._u32[2]=(uint32_t)(nlo>>32); r._u32[3]=(uint32_t)nlo; return r; }
#if SPU_X86
static inline u128 spu_rotqmbii(u128 a, int i7) { return spu__xs(spu__xshrqb(spu__xl(a), (0 - i7) & 7)); }
#else
static inline u128 spu_rotqmbii(u128 a, int i7) { return spu_rotqmbii_ref(a, i7); }
#endif
static inline u128 spu_rotqmbyi_ref(u128 a, int i7)  { int sh=(0-i7)&0x1F; u128 r=spu_zero(); if(sh>=16) return r; for(int i=0;i<16;i++){ int s=i-sh; if(s>=0) r._u8[SPU_W(i)]=a._u8[SPU_W(s)]; } return r; }
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline u128 spu_rotqmbyi(u128 a, int i7) {
    return spu__perm(a, vsubq_u8(spu__iota(), vdupq_n_u8((uint8_t)((0 - i7) & 0x1F))));
}
#elif SPU_X86
static inline u128 spu_rotqmbyi(u128 a, int i7) {
    return spu__xperm(a, spu__xshr((0 - i7) & 0x1F));
}
#else
static inline u128 spu_rotqmbyi(u128 a, int i7) { return spu_rotqmbyi_ref(a, i7); }
#endif

/* ---- Phase 3: halfword/byte immediate logic ---- */
static inline u128 spu_andhi(u128 a, int32_t imm) { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]&v; return r; }
static inline u128 spu_andbi(u128 a, int32_t imm) { u128 r; uint8_t  v=(uint8_t)imm;  for(int i=0;i<16;i++) r._u8[i]=a._u8[i]&v;   return r; }
static inline u128 spu_orhi(u128 a, int32_t imm)  { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]|v; return r; }
static inline u128 spu_orbi(u128 a, int32_t imm)  { u128 r; uint8_t  v=(uint8_t)imm;  for(int i=0;i<16;i++) r._u8[i]=a._u8[i]|v;   return r; }
static inline u128 spu_xorhi(u128 a, int32_t imm) { u128 r; uint16_t v=(uint16_t)imm; for(int i=0;i<8;i++) r._u16[i]=a._u16[i]^v; return r; }

/* ---- Phase 3: borrow-generate extended ---- */
static inline u128 spu_bgx_ref(u128 a, u128 b, u128 t) {
    u128 r;
    for(int i=0;i<4;i++) {
        uint64_t s = (uint64_t)b._u32[i] + (uint64_t)(~a._u32[i]) + (uint64_t)(t._u32[i]&1);
        r._u32[i] = (uint32_t)(s >> 32);
    }
    return r;
}

/* ---- Phase 3: mfspr stub ---- */
static inline u128 spu_mfspr(u128 a) { (void)a; return spu_zero(); }

/* ---- immediate loaders ---- */
static inline u128 spu_il(int32_t imm)   { return spu_splat_u32((uint32_t)imm); }
static inline u128 spu_ila(uint32_t i18) { return spu_splat_u32(i18 & 0x3FFFF); }
static inline u128 spu_ilh(uint16_t imm) { return spu_splat_u16(imm); }
static inline u128 spu_ilhu(uint16_t imm){ return spu_splat_u32((uint32_t)imm << 16); }
static inline u128 spu_iohl(u128 a, uint16_t imm){ u128 r; for(int i=0;i<4;i++) r._u32[i]=a._u32[i]|(uint32_t)imm; return r; }

#ifdef __cplusplus
}
#endif

/* ---- NEON forms of the per-lane integer ops ------------------------------------------
 * Each was a scalar loop over 4/8/16 lanes (tests/bench/spu: 3-20 ns per op lifted); here it
 * is one to five vector instructions. Bit-identical to spu_X_ref (tests/test_spu_int_neon.c). */
#if defined(__ARM_NEON) && !defined(SPU_SCALAR_HELPERS) && !defined(SPU_SCALAR_INT)
static inline uint16x8_t vnegq_u16_compat(uint16x8_t x) { return vsubq_u16(vdupq_n_u16(0), x); }
static inline u128 spu_absdb(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u8(vabdq_u8(vreinterpretq_u8_u32(spu__ld(a)), vreinterpretq_u8_u32(spu__ld(b)))));
}
static inline u128 spu_avgb(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u8(vrhaddq_u8(vreinterpretq_u8_u32(spu__ld(a)), vreinterpretq_u8_u32(spu__ld(b)))));
}
static inline u128 spu_ceqb(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u8(vceqq_u8(vreinterpretq_u8_u32(spu__ld(a)), vreinterpretq_u8_u32(spu__ld(b)))));
}
static inline u128 spu_cgtb(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u8(vcgtq_s8(vreinterpretq_s8_u32(spu__ld(a)), vreinterpretq_s8_u32(spu__ld(b)))));
}
static inline u128 spu_clgtb(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u8(vcgtq_u8(vreinterpretq_u8_u32(spu__ld(a)), vreinterpretq_u8_u32(spu__ld(b)))));
}
static inline u128 spu_ceqh(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u16(vceqq_u16(vreinterpretq_u16_u32(spu__ld(a)), vreinterpretq_u16_u32(spu__ld(b)))));
}
static inline u128 spu_cgth(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u16(vcgtq_s16(vreinterpretq_s16_u32(spu__ld(a)), vreinterpretq_s16_u32(spu__ld(b)))));
}
static inline u128 spu_clgth(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u16(vcgtq_u16(vreinterpretq_u16_u32(spu__ld(a)), vreinterpretq_u16_u32(spu__ld(b)))));
}
static inline u128 spu_ah(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u16(vaddq_u16(vreinterpretq_u16_u32(spu__ld(a)), vreinterpretq_u16_u32(spu__ld(b)))));
}
static inline u128 spu_sfh(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u16(vsubq_u16(vreinterpretq_u16_u32(spu__ld(b)), vreinterpretq_u16_u32(spu__ld(a)))));
}
static inline u128 spu_shlh(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_u16(vshlq_u16(vreinterpretq_u16_u32(spu__ld(a)), vreinterpretq_s16_u32(vandq_u32(spu__ld(b), vdupq_n_u32(0x001F001Fu))))));
}
static inline u128 spu_roth(u128 a, u128 b) {
    const uint16x8_t x = vreinterpretq_u16_u32(spu__ld(a)); const int16x8_t n = vreinterpretq_s16_u32(vandq_u32(spu__ld(b), vdupq_n_u32(0x000F000Fu)));
    return spu__st(vreinterpretq_u32_u16(vorrq_u16(vshlq_u16(x, n), vshlq_u16(x, vsubq_s16(n, vdupq_n_s16(16))))));
}
static inline u128 spu_rothm(u128 a, u128 b) {
    const int16x8_t m = vnegq_s16(vreinterpretq_s16_u16(vandq_u16(vnegq_u16_compat(vreinterpretq_u16_u32(spu__ld(b))), vdupq_n_u16(0x1F))));
    return spu__st(vreinterpretq_u32_u16(vshlq_u16(vreinterpretq_u16_u32(spu__ld(a)), m)));
}
static inline u128 spu_rothma(u128 a, u128 b) {
    const int16x8_t m = vnegq_s16(vreinterpretq_s16_u16(vandq_u16(vnegq_u16_compat(vreinterpretq_u16_u32(spu__ld(b))), vdupq_n_u16(0x1F))));
    return spu__st(vreinterpretq_u32_s16(vshlq_s16(vreinterpretq_s16_u32(spu__ld(a)), m)));
}
static inline u128 spu_shl(u128 a, u128 b) {
    return spu__st(vshlq_u32(spu__ld(a), vreinterpretq_s32_u32(vandq_u32(spu__ld(b), vdupq_n_u32(0x3F)))));
}
static inline u128 spu_rot(u128 a, u128 b) {
    const uint32x4_t x = spu__ld(a); const int32x4_t n = vreinterpretq_s32_u32(vandq_u32(spu__ld(b), vdupq_n_u32(31)));
    return spu__st(vorrq_u32(vshlq_u32(x, n), vshlq_u32(x, vsubq_s32(n, vdupq_n_s32(32)))));
}
static inline u128 spu_rotm(u128 a, u128 b) {
    const int32x4_t m = vnegq_s32(vreinterpretq_s32_u32(vandq_u32(vsubq_u32(vdupq_n_u32(0), spu__ld(b)), vdupq_n_u32(0x3F))));
    return spu__st(vshlq_u32(spu__ld(a), m));
}
static inline u128 spu_rotma(u128 a, u128 b) {
    const int32x4_t m = vnegq_s32(vreinterpretq_s32_u32(vandq_u32(vsubq_u32(vdupq_n_u32(0), spu__ld(b)), vdupq_n_u32(0x3F))));
    return spu__st(vreinterpretq_u32_s32(vshlq_s32(vreinterpretq_s32_u32(spu__ld(a)), m)));
}
static inline u128 spu_cg(u128 a, u128 b) {
    const uint32x4_t x = spu__ld(a);
    return spu__st(vshrq_n_u32(vcltq_u32(vaddq_u32(x, spu__ld(b)), x), 31));
}
static inline u128 spu_bg(u128 a, u128 b) {
    return spu__st(vshrq_n_u32(vcgeq_u32(spu__ld(b), spu__ld(a)), 31));
}
static inline u128 spu_mpy(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_s32(vmulq_s32(vshrq_n_s32(vshlq_n_s32(vreinterpretq_s32_u32(spu__ld(a)), 16), 16), vshrq_n_s32(vshlq_n_s32(vreinterpretq_s32_u32(spu__ld(b)), 16), 16))));
}
static inline u128 spu_mpyu(u128 a, u128 b) {
    const uint32x4_t m = vdupq_n_u32(0xFFFFu);
    return spu__st(vmulq_u32(vandq_u32(spu__ld(a), m), vandq_u32(spu__ld(b), m)));
}
static inline u128 spu_mpyh(u128 a, u128 b) {
    return spu__st(vshlq_n_u32(vmulq_u32(vshrq_n_u32(spu__ld(a), 16), spu__ld(b)), 16));
}
static inline u128 spu_mpyhh(u128 a, u128 b) {
    return spu__st(vreinterpretq_u32_s32(vmulq_s32(vshrq_n_s32(vreinterpretq_s32_u32(spu__ld(a)), 16), vshrq_n_s32(vreinterpretq_s32_u32(spu__ld(b)), 16))));
}
static inline u128 spu_mpyhhu(u128 a, u128 b) {
    return spu__st(vmulq_u32(vshrq_n_u32(spu__ld(a), 16), vshrq_n_u32(spu__ld(b), 16)));
}
static inline u128 spu_mpys(u128 a, u128 b) {
    const int32x4_t p = vmulq_s32(vshrq_n_s32(vshlq_n_s32(vreinterpretq_s32_u32(spu__ld(a)), 16), 16), vshrq_n_s32(vshlq_n_s32(vreinterpretq_s32_u32(spu__ld(b)), 16), 16));
    return spu__st(vreinterpretq_u32_s32(vshrq_n_s32(p, 16)));
}
static inline u128 spu_sumb(u128 a, u128 b) {
    const uint32x4_t sa = vpaddlq_u16(vpaddlq_u8(vreinterpretq_u8_u32(spu__ld(a)))), sb = vpaddlq_u16(vpaddlq_u8(vreinterpretq_u8_u32(spu__ld(b))));
    return spu__st(vorrq_u32(vshlq_n_u32(sb, 16), sa));
}
static inline u128 spu_ceqbi(u128 a, int32_t imm) {
    return spu__st(vreinterpretq_u32_u8(vceqq_u8(vreinterpretq_u8_u32(spu__ld(a)), vdupq_n_u8((uint8_t)imm))));
}
static inline u128 spu_cgtbi(u128 a, int32_t imm) {
    return spu__st(vreinterpretq_u32_u8(vcgtq_s8(vreinterpretq_s8_u32(spu__ld(a)), vdupq_n_s8((int8_t)imm))));
}
static inline u128 spu_clgtbi(u128 a, int32_t imm) {
    return spu__st(vreinterpretq_u32_u8(vcgtq_u8(vreinterpretq_u8_u32(spu__ld(a)), vdupq_n_u8((uint8_t)imm))));
}
static inline u128 spu_ceqhi(u128 a, int32_t imm) {
    return spu__st(vreinterpretq_u32_u16(vceqq_s16(vreinterpretq_s16_u32(spu__ld(a)), vdupq_n_s16((int16_t)imm))));
}
static inline u128 spu_cgthi(u128 a, int32_t imm) {
    return spu__st(vreinterpretq_u32_u16(vcgtq_s16(vreinterpretq_s16_u32(spu__ld(a)), vdupq_n_s16((int16_t)imm))));
}
static inline u128 spu_clgthi(u128 a, int32_t imm) {
    return spu__st(vreinterpretq_u32_u16(vcgtq_u16(vreinterpretq_u16_u32(spu__ld(a)), vdupq_n_u16((uint16_t)imm))));
}
static inline u128 spu_ahi(u128 a, int32_t imm) {
    return spu__st(vreinterpretq_u32_u16(vaddq_u16(vreinterpretq_u16_u32(spu__ld(a)), vdupq_n_u16((uint16_t)imm))));
}
static inline u128 spu_sfhi(u128 a, int32_t imm) {
    return spu__st(vreinterpretq_u32_u16(vsubq_u16(vdupq_n_u16((uint16_t)imm), vreinterpretq_u16_u32(spu__ld(a)))));
}
static inline u128 spu_mpyi(u128 a, int32_t imm) {
    return spu__st(vreinterpretq_u32_s32(vmulq_s32(vshrq_n_s32(vshlq_n_s32(vreinterpretq_s32_u32(spu__ld(a)), 16), 16), vdupq_n_s32((int16_t)imm))));
}
static inline u128 spu_mpyui(u128 a, int32_t imm) {
    return spu__st(vmulq_u32(vandq_u32(spu__ld(a), vdupq_n_u32(0xFFFFu)), vdupq_n_u32((uint16_t)imm)));
}
static inline u128 spu_rothi(u128 a, int sh) {
    const uint16x8_t x = vreinterpretq_u16_u32(spu__ld(a)); sh &= 15;
    return spu__st(vreinterpretq_u32_u16(vorrq_u16(vshlq_u16(x, vdupq_n_s16((int16_t)sh)), vshlq_u16(x, vdupq_n_s16((int16_t)(sh - 16))))));
}
static inline u128 spu_roti(u128 a, int sh) {
    const uint32x4_t x = spu__ld(a); sh &= 31;
    return spu__st(vorrq_u32(vshlq_u32(x, vdupq_n_s32(sh)), vshlq_u32(x, vdupq_n_s32(sh - 32))));
}
static inline u128 spu_rotmahi(u128 a, int i7) {
    return spu__st(vreinterpretq_u32_s16(vshlq_s16(vreinterpretq_s16_u32(spu__ld(a)), vdupq_n_s16((int16_t)-((0 - i7) & 0x1F)))));
}
static inline u128 spu_rotmai(u128 a, int i7) {
    return spu__st(vreinterpretq_u32_s32(vshlq_s32(vreinterpretq_s32_u32(spu__ld(a)), vdupq_n_s32(-((0 - i7) & 0x3F)))));
}
static inline u128 spu_mpya(u128 a, u128 b, u128 c) {
    return spu__st(vaddq_u32(vreinterpretq_u32_s32(vmulq_s32(vshrq_n_s32(vshlq_n_s32(vreinterpretq_s32_u32(spu__ld(a)), 16), 16), vshrq_n_s32(vshlq_n_s32(vreinterpretq_s32_u32(spu__ld(b)), 16), 16))), spu__ld(c)));
}
static inline u128 spu_mpyhha(u128 a, u128 b, u128 t) {
    return spu__st(vaddq_u32(vreinterpretq_u32_s32(vmulq_s32(vshrq_n_s32(vreinterpretq_s32_u32(spu__ld(a)), 16), vshrq_n_s32(vreinterpretq_s32_u32(spu__ld(b)), 16))), spu__ld(t)));
}
static inline u128 spu_mpyhhau(u128 a, u128 b, u128 t) {
    return spu__st(vmlaq_u32(spu__ld(t), vshrq_n_u32(spu__ld(a), 16), vshrq_n_u32(spu__ld(b), 16)));
}
static inline u128 spu_addx(u128 a, u128 b, u128 t) {
    return spu__st(vaddq_u32(vaddq_u32(spu__ld(a), spu__ld(b)), vandq_u32(spu__ld(t), vdupq_n_u32(1))));
}
static inline u128 spu_sfx(u128 a, u128 b, u128 t) {
    return spu__st(vaddq_u32(vaddq_u32(spu__ld(b), vmvnq_u32(spu__ld(a))), vandq_u32(spu__ld(t), vdupq_n_u32(1))));
}
static inline u128 spu_cgx(u128 a, u128 b, u128 t) {
    const uint32x4_t x = spu__ld(a), s = vaddq_u32(x, spu__ld(b)), s2 = vaddq_u32(s, vandq_u32(spu__ld(t), vdupq_n_u32(1)));
    return spu__st(vshrq_n_u32(vorrq_u32(vcltq_u32(s, x), vcltq_u32(s2, s)), 31));
}
static inline u128 spu_bgx(u128 a, u128 b, u128 t) {
    const uint32x4_t y = spu__ld(b), s = vaddq_u32(y, vmvnq_u32(spu__ld(a))), s2 = vaddq_u32(s, vandq_u32(spu__ld(t), vdupq_n_u32(1)));
    return spu__st(vshrq_n_u32(vorrq_u32(vcltq_u32(s, y), vcltq_u32(s2, s)), 31));
}
static inline u128 spu_cntb(u128 a) {
    return spu__st(vreinterpretq_u32_u8(vcntq_u8(vreinterpretq_u8_u32(spu__ld(a)))));
}
static inline u128 spu_xsbh(u128 a) {
    return spu__st(vreinterpretq_u32_s16(vshrq_n_s16(vshlq_n_s16(vreinterpretq_s16_u32(spu__ld(a)), 8), 8)));
}
static inline u128 spu_xshw(u128 a) {
    return spu__st(vreinterpretq_u32_s32(vshrq_n_s32(vshlq_n_s32(vreinterpretq_s32_u32(spu__ld(a)), 16), 16)));
}
static inline u128 spu_clz(u128 a) {
    return spu__st(vclzq_u32(spu__ld(a)));
}
static inline u128 spu_xswd(u128 a) {
    const uint32x4_t x = spu__ld(a);
    return spu__st(vtrn2q_u32(vreinterpretq_u32_s32(vshrq_n_s32(vreinterpretq_s32_u32(x), 31)), x));
}
static inline u128 spu_orx(u128 a) {
    /* fold the four words onto word 0 without leaving the vector registers */
    uint32x4_t x = spu__ld(a);
    x = vorrq_u32(x, vextq_u32(x, x, 2));
    x = vorrq_u32(x, vextq_u32(x, x, 1));
    return spu__st(vandq_u32(x, vreinterpretq_u32_u64(vsetq_lane_u64(0xFFFFFFFFull, vdupq_n_u64(0), 0))));
}
static inline u128 spu_gb(u128 a) {
    static const uint32_t w[4] = {8, 4, 2, 1};
    return spu_pref_u32(vaddvq_u32(vmulq_u32(vandq_u32(spu__ld(a), vdupq_n_u32(1)), vld1q_u32(w))));
}
static inline u128 spu_gbh(u128 a) {
    static const uint16_t w[8] = {64, 128, 16, 32, 4, 8, 1, 2};
    return spu_pref_u32(vaddvq_u16(vmulq_u16(vandq_u16(vreinterpretq_u16_u32(spu__ld(a)), vdupq_n_u16(1)), vld1q_u16(w))));
}
static inline u128 spu_gbb(u128 a) {
    /* host bytes 0-7 are SPU bytes 0-7 (result bits 15-8), bytes 8-15 bits 7-0: after three
     * pairwise adds byte 0 holds the high result byte and byte 1 the low one */
    static const uint8_t w[16] = {16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8};
    uint8x16_t m = vandq_u8(vtstq_u8(vreinterpretq_u8_u32(spu__ld(a)), vdupq_n_u8(1)), vld1q_u8(w));
    m = vpaddq_u8(m, m); m = vpaddq_u8(m, m); m = vpaddq_u8(m, m);
    return spu__st(vandq_u32(vreinterpretq_u32_u8(vrev16q_u8(m)), vdupq_n_u32(0xFFFFu) & vreinterpretq_u32_u64(vsetq_lane_u64(0xFFFFFFFFull, vdupq_n_u64(0), 0))));
}
static inline u128 spu_fsm(u128 a) {
    static const uint32_t w[4] = {8, 4, 2, 1};
    return spu__st(vtstq_u32(vdupq_n_u32(a._u32[0]), vld1q_u32(w)));
}
static inline u128 spu_fsmh(u128 a) {
    static const uint16_t w[8] = {64, 128, 16, 32, 4, 8, 1, 2};
    return spu__st(vreinterpretq_u32_u16(vtstq_u16(vdupq_n_u16((uint16_t)a._u32[0]), vld1q_u16(w))));
}
static inline u128 spu_fsmb(u128 a) {
    static const uint8_t w[16] = {16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8};
    const uint8x16_t v = vcombine_u8(vdup_n_u8((uint8_t)(a._u32[0] >> 8)), vdup_n_u8((uint8_t)a._u32[0]));
    return spu__st(vreinterpretq_u32_u8(vtstq_u8(v, vld1q_u8(w))));
}
#elif SPU_X86
static inline u128 spu_absdb(u128 a, u128 b) {
    const __m128i x = spu__xl(a), y = spu__xl(b); return spu__xs(_mm_sub_epi8(_mm_max_epu8(x, y), _mm_min_epu8(x, y)));
}
static inline u128 spu_avgb(u128 a, u128 b) {
    return spu__xs(_mm_avg_epu8(spu__xl(a), spu__xl(b)));
}
static inline u128 spu_ceqb(u128 a, u128 b) {
    return spu__xs(_mm_cmpeq_epi8(spu__xl(a), spu__xl(b)));
}
static inline u128 spu_cgtb(u128 a, u128 b) {
    return spu__xs(_mm_cmpgt_epi8(spu__xl(a), spu__xl(b)));
}
static inline u128 spu_clgtb(u128 a, u128 b) {
    const __m128i f = _mm_set1_epi8((char)0x80); return spu__xs(_mm_cmpgt_epi8(_mm_xor_si128(spu__xl(a), f), _mm_xor_si128(spu__xl(b), f)));
}
static inline u128 spu_ceqh(u128 a, u128 b) {
    return spu__xs(_mm_cmpeq_epi16(spu__xl(a), spu__xl(b)));
}
static inline u128 spu_cgth(u128 a, u128 b) {
    return spu__xs(_mm_cmpgt_epi16(spu__xl(a), spu__xl(b)));
}
static inline u128 spu_clgth(u128 a, u128 b) {
    const __m128i f = _mm_set1_epi16((short)0x8000); return spu__xs(_mm_cmpgt_epi16(_mm_xor_si128(spu__xl(a), f), _mm_xor_si128(spu__xl(b), f)));
}
static inline u128 spu_ah(u128 a, u128 b) {
    return spu__xs(_mm_add_epi16(spu__xl(a), spu__xl(b)));
}
static inline u128 spu_sfh(u128 a, u128 b) {
    return spu__xs(_mm_sub_epi16(spu__xl(b), spu__xl(a)));
}
static inline u128 spu_shlh(u128 a, u128 b) { return spu_shlh_ref(a, b); }
static inline u128 spu_roth(u128 a, u128 b) { return spu_roth_ref(a, b); }
static inline u128 spu_rothm(u128 a, u128 b) { return spu_rothm_ref(a, b); }
static inline u128 spu_rothma(u128 a, u128 b) { return spu_rothma_ref(a, b); }
#if defined(__AVX2__)
static inline u128 spu_shl(u128 a, u128 b) {
    return spu__xs(_mm_sllv_epi32(spu__xl(a), _mm_and_si128(spu__xl(b), _mm_set1_epi32(0x3F))));
}
static inline u128 spu_rot(u128 a, u128 b) {
    const __m128i x = spu__xl(a), n = _mm_and_si128(spu__xl(b), _mm_set1_epi32(31));
    return spu__xs(_mm_or_si128(_mm_sllv_epi32(x, n), _mm_srlv_epi32(x, _mm_sub_epi32(_mm_set1_epi32(32), n))));
}
static inline u128 spu_rotm(u128 a, u128 b) {
    return spu__xs(_mm_srlv_epi32(spu__xl(a), _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), spu__xl(b)), _mm_set1_epi32(0x3F))));
}
static inline u128 spu_rotma(u128 a, u128 b) {
    return spu__xs(_mm_srav_epi32(spu__xl(a), _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), spu__xl(b)), _mm_set1_epi32(0x3F))));
}
#else
static inline u128 spu_shl(u128 a, u128 b) { return spu_shl_ref(a, b); }
static inline u128 spu_rot(u128 a, u128 b) { return spu_rot_ref(a, b); }
static inline u128 spu_rotm(u128 a, u128 b) { return spu_rotm_ref(a, b); }
static inline u128 spu_rotma(u128 a, u128 b) { return spu_rotma_ref(a, b); }
#endif
static inline u128 spu_cg(u128 a, u128 b) {
    const __m128i x = spu__xl(a); return spu__xs(_mm_srli_epi32(_mm_cmpgt_epi32(spu__xflip(x), spu__xflip(_mm_add_epi32(x, spu__xl(b)))), 31));
}
static inline u128 spu_bg(u128 a, u128 b) {
    return spu__xs(_mm_srli_epi32(_mm_xor_si128(_mm_cmpgt_epi32(spu__xflip(spu__xl(a)), spu__xflip(spu__xl(b))), _mm_set1_epi32(-1)), 31));
}
static inline u128 spu_mpy(u128 a, u128 b) {
    return spu__xs(_mm_madd_epi16(spu__xl(a), _mm_and_si128(spu__xl(b), _mm_set1_epi32(0xFFFF))));
}
static inline u128 spu_mpyu(u128 a, u128 b) {
    const __m128i m = _mm_set1_epi32(0xFFFF); return spu__xs(_mm_mullo_epi32(_mm_and_si128(spu__xl(a), m), _mm_and_si128(spu__xl(b), m)));
}
static inline u128 spu_mpyh(u128 a, u128 b) {
    return spu__xs(_mm_slli_epi32(_mm_mullo_epi32(_mm_srli_epi32(spu__xl(a), 16), spu__xl(b)), 16));
}
static inline u128 spu_mpyhh(u128 a, u128 b) {
    return spu__xs(_mm_mullo_epi32(_mm_srai_epi32(spu__xl(a), 16), _mm_srai_epi32(spu__xl(b), 16)));
}
static inline u128 spu_mpyhhu(u128 a, u128 b) {
    return spu__xs(_mm_mullo_epi32(_mm_srli_epi32(spu__xl(a), 16), _mm_srli_epi32(spu__xl(b), 16)));
}
static inline u128 spu_mpys(u128 a, u128 b) {
    return spu__xs(_mm_srai_epi32(_mm_madd_epi16(spu__xl(a), _mm_and_si128(spu__xl(b), _mm_set1_epi32(0xFFFF))), 16));
}
static inline u128 spu_sumb(u128 a, u128 b) { return spu_sumb_ref(a, b); }
static inline u128 spu_ceqbi(u128 a, int32_t imm) {
    return spu__xs(_mm_cmpeq_epi8(spu__xl(a), _mm_set1_epi8((char)imm)));
}
static inline u128 spu_cgtbi(u128 a, int32_t imm) {
    return spu__xs(_mm_cmpgt_epi8(spu__xl(a), _mm_set1_epi8((char)imm)));
}
static inline u128 spu_clgtbi(u128 a, int32_t imm) {
    const __m128i f = _mm_set1_epi8((char)0x80); return spu__xs(_mm_cmpgt_epi8(_mm_xor_si128(spu__xl(a), f), _mm_xor_si128(_mm_set1_epi8((char)imm), f)));
}
static inline u128 spu_ceqhi(u128 a, int32_t imm) {
    return spu__xs(_mm_cmpeq_epi16(spu__xl(a), _mm_set1_epi16((short)imm)));
}
static inline u128 spu_cgthi(u128 a, int32_t imm) {
    return spu__xs(_mm_cmpgt_epi16(spu__xl(a), _mm_set1_epi16((short)imm)));
}
static inline u128 spu_clgthi(u128 a, int32_t imm) {
    const __m128i f = _mm_set1_epi16((short)0x8000); return spu__xs(_mm_cmpgt_epi16(_mm_xor_si128(spu__xl(a), f), _mm_xor_si128(_mm_set1_epi16((short)imm), f)));
}
static inline u128 spu_ahi(u128 a, int32_t imm) {
    return spu__xs(_mm_add_epi16(spu__xl(a), _mm_set1_epi16((short)imm)));
}
static inline u128 spu_sfhi(u128 a, int32_t imm) {
    return spu__xs(_mm_sub_epi16(_mm_set1_epi16((short)imm), spu__xl(a)));
}
static inline u128 spu_mpyi(u128 a, int32_t imm) {
    return spu__xs(_mm_madd_epi16(spu__xl(a), _mm_set1_epi32((uint16_t)imm)));
}
static inline u128 spu_mpyui(u128 a, int32_t imm) {
    return spu__xs(_mm_mullo_epi32(_mm_and_si128(spu__xl(a), _mm_set1_epi32(0xFFFF)), _mm_set1_epi32((uint16_t)imm)));
}
static inline u128 spu_rothi(u128 a, int sh) {
    const __m128i x = spu__xl(a); sh &= 15;
    return spu__xs(_mm_or_si128(_mm_sll_epi16(x, _mm_cvtsi32_si128(sh)), _mm_srl_epi16(x, _mm_cvtsi32_si128(16 - sh))));
}
static inline u128 spu_roti(u128 a, int sh) {
    const __m128i x = spu__xl(a); sh &= 31;
    return spu__xs(_mm_or_si128(_mm_sll_epi32(x, _mm_cvtsi32_si128(sh)), _mm_srl_epi32(x, _mm_cvtsi32_si128(32 - sh))));
}
static inline u128 spu_rotmahi(u128 a, int i7) {
    return spu__xs(_mm_sra_epi16(spu__xl(a), _mm_cvtsi32_si128((0 - i7) & 0x1F)));
}
static inline u128 spu_rotmai(u128 a, int i7) {
    return spu__xs(_mm_sra_epi32(spu__xl(a), _mm_cvtsi32_si128((0 - i7) & 0x3F)));
}
static inline u128 spu_mpya(u128 a, u128 b, u128 c) {
    return spu__xs(_mm_add_epi32(_mm_madd_epi16(spu__xl(a), _mm_and_si128(spu__xl(b), _mm_set1_epi32(0xFFFF))), spu__xl(c)));
}
static inline u128 spu_mpyhha(u128 a, u128 b, u128 t) {
    return spu__xs(_mm_add_epi32(_mm_mullo_epi32(_mm_srai_epi32(spu__xl(a), 16), _mm_srai_epi32(spu__xl(b), 16)), spu__xl(t)));
}
static inline u128 spu_mpyhhau(u128 a, u128 b, u128 t) {
    return spu__xs(_mm_add_epi32(_mm_mullo_epi32(_mm_srli_epi32(spu__xl(a), 16), _mm_srli_epi32(spu__xl(b), 16)), spu__xl(t)));
}
static inline u128 spu_addx(u128 a, u128 b, u128 t) {
    return spu__xs(_mm_add_epi32(_mm_add_epi32(spu__xl(a), spu__xl(b)), _mm_and_si128(spu__xl(t), _mm_set1_epi32(1))));
}
static inline u128 spu_sfx(u128 a, u128 b, u128 t) {
    return spu__xs(_mm_add_epi32(_mm_add_epi32(spu__xl(b), _mm_xor_si128(spu__xl(a), _mm_set1_epi32(-1))), _mm_and_si128(spu__xl(t), _mm_set1_epi32(1))));
}
static inline u128 spu_cgx(u128 a, u128 b, u128 t) { return spu_cgx_ref(a, b, t); }
static inline u128 spu_bgx(u128 a, u128 b, u128 t) { return spu_bgx_ref(a, b, t); }
static inline u128 spu_cntb(u128 a) {
    const __m128i lut = _mm_setr_epi8(0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4), m = _mm_set1_epi8(15), x = spu__xl(a);
    return spu__xs(_mm_add_epi8(_mm_shuffle_epi8(lut, _mm_and_si128(x, m)), _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(x, 4), m))));
}
static inline u128 spu_xsbh(u128 a) {
    return spu__xs(_mm_srai_epi16(_mm_slli_epi16(spu__xl(a), 8), 8));
}
static inline u128 spu_xshw(u128 a) {
    return spu__xs(_mm_srai_epi32(_mm_slli_epi32(spu__xl(a), 16), 16));
}
static inline u128 spu_clz(u128 a) { return spu_clz_ref(a); }
static inline u128 spu_xswd(u128 a) { return spu_xswd_ref(a); }
static inline u128 spu_orx(u128 a) { return spu_orx_ref(a); }
static inline u128 spu_gb(u128 a) { return spu_gb_ref(a); }
static inline u128 spu_gbh(u128 a) { return spu_gbh_ref(a); }
static inline u128 spu_gbb(u128 a) { return spu_gbb_ref(a); }
static inline u128 spu_fsm(u128 a) { return spu_fsm_ref(a); }
static inline u128 spu_fsmh(u128 a) { return spu_fsmh_ref(a); }
static inline u128 spu_fsmb(u128 a) { return spu_fsmb_ref(a); }
#else
static inline u128 spu_absdb(u128 a, u128 b) { return spu_absdb_ref(a, b); }
static inline u128 spu_avgb(u128 a, u128 b) { return spu_avgb_ref(a, b); }
static inline u128 spu_ceqb(u128 a, u128 b) { return spu_ceqb_ref(a, b); }
static inline u128 spu_cgtb(u128 a, u128 b) { return spu_cgtb_ref(a, b); }
static inline u128 spu_clgtb(u128 a, u128 b) { return spu_clgtb_ref(a, b); }
static inline u128 spu_ceqh(u128 a, u128 b) { return spu_ceqh_ref(a, b); }
static inline u128 spu_cgth(u128 a, u128 b) { return spu_cgth_ref(a, b); }
static inline u128 spu_clgth(u128 a, u128 b) { return spu_clgth_ref(a, b); }
static inline u128 spu_ah(u128 a, u128 b) { return spu_ah_ref(a, b); }
static inline u128 spu_sfh(u128 a, u128 b) { return spu_sfh_ref(a, b); }
static inline u128 spu_shlh(u128 a, u128 b) { return spu_shlh_ref(a, b); }
static inline u128 spu_roth(u128 a, u128 b) { return spu_roth_ref(a, b); }
static inline u128 spu_rothm(u128 a, u128 b) { return spu_rothm_ref(a, b); }
static inline u128 spu_rothma(u128 a, u128 b) { return spu_rothma_ref(a, b); }
static inline u128 spu_shl(u128 a, u128 b) { return spu_shl_ref(a, b); }
static inline u128 spu_rot(u128 a, u128 b) { return spu_rot_ref(a, b); }
static inline u128 spu_rotm(u128 a, u128 b) { return spu_rotm_ref(a, b); }
static inline u128 spu_rotma(u128 a, u128 b) { return spu_rotma_ref(a, b); }
static inline u128 spu_cg(u128 a, u128 b) { return spu_cg_ref(a, b); }
static inline u128 spu_bg(u128 a, u128 b) { return spu_bg_ref(a, b); }
static inline u128 spu_mpy(u128 a, u128 b) { return spu_mpy_ref(a, b); }
static inline u128 spu_mpyu(u128 a, u128 b) { return spu_mpyu_ref(a, b); }
static inline u128 spu_mpyh(u128 a, u128 b) { return spu_mpyh_ref(a, b); }
static inline u128 spu_mpyhh(u128 a, u128 b) { return spu_mpyhh_ref(a, b); }
static inline u128 spu_mpyhhu(u128 a, u128 b) { return spu_mpyhhu_ref(a, b); }
static inline u128 spu_mpys(u128 a, u128 b) { return spu_mpys_ref(a, b); }
static inline u128 spu_sumb(u128 a, u128 b) { return spu_sumb_ref(a, b); }
static inline u128 spu_ceqbi(u128 a, int32_t imm) { return spu_ceqbi_ref(a, imm); }
static inline u128 spu_cgtbi(u128 a, int32_t imm) { return spu_cgtbi_ref(a, imm); }
static inline u128 spu_clgtbi(u128 a, int32_t imm) { return spu_clgtbi_ref(a, imm); }
static inline u128 spu_ceqhi(u128 a, int32_t imm) { return spu_ceqhi_ref(a, imm); }
static inline u128 spu_cgthi(u128 a, int32_t imm) { return spu_cgthi_ref(a, imm); }
static inline u128 spu_clgthi(u128 a, int32_t imm) { return spu_clgthi_ref(a, imm); }
static inline u128 spu_ahi(u128 a, int32_t imm) { return spu_ahi_ref(a, imm); }
static inline u128 spu_sfhi(u128 a, int32_t imm) { return spu_sfhi_ref(a, imm); }
static inline u128 spu_mpyi(u128 a, int32_t imm) { return spu_mpyi_ref(a, imm); }
static inline u128 spu_mpyui(u128 a, int32_t imm) { return spu_mpyui_ref(a, imm); }
static inline u128 spu_rothi(u128 a, int sh) { return spu_rothi_ref(a, sh); }
static inline u128 spu_roti(u128 a, int sh) { return spu_roti_ref(a, sh); }
static inline u128 spu_rotmahi(u128 a, int i7) { return spu_rotmahi_ref(a, i7); }
static inline u128 spu_rotmai(u128 a, int i7) { return spu_rotmai_ref(a, i7); }
static inline u128 spu_mpya(u128 a, u128 b, u128 c) { return spu_mpya_ref(a, b, c); }
static inline u128 spu_mpyhha(u128 a, u128 b, u128 t) { return spu_mpyhha_ref(a, b, t); }
static inline u128 spu_mpyhhau(u128 a, u128 b, u128 t) { return spu_mpyhhau_ref(a, b, t); }
static inline u128 spu_addx(u128 a, u128 b, u128 t) { return spu_addx_ref(a, b, t); }
static inline u128 spu_sfx(u128 a, u128 b, u128 t) { return spu_sfx_ref(a, b, t); }
static inline u128 spu_cgx(u128 a, u128 b, u128 t) { return spu_cgx_ref(a, b, t); }
static inline u128 spu_bgx(u128 a, u128 b, u128 t) { return spu_bgx_ref(a, b, t); }
static inline u128 spu_cntb(u128 a) { return spu_cntb_ref(a); }
static inline u128 spu_xsbh(u128 a) { return spu_xsbh_ref(a); }
static inline u128 spu_xshw(u128 a) { return spu_xshw_ref(a); }
static inline u128 spu_clz(u128 a) { return spu_clz_ref(a); }
static inline u128 spu_xswd(u128 a) { return spu_xswd_ref(a); }
static inline u128 spu_orx(u128 a) { return spu_orx_ref(a); }
static inline u128 spu_gb(u128 a) { return spu_gb_ref(a); }
static inline u128 spu_gbh(u128 a) { return spu_gbh_ref(a); }
static inline u128 spu_gbb(u128 a) { return spu_gbb_ref(a); }
static inline u128 spu_fsm(u128 a) { return spu_fsm_ref(a); }
static inline u128 spu_fsmh(u128 a) { return spu_fsmh_ref(a); }
static inline u128 spu_fsmb(u128 a) { return spu_fsmb_ref(a); }
#endif

#endif /* SPU_HELPERS_H */
