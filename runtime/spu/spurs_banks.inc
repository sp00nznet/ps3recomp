uint32_t g_spurs_job_ls_handle;

#include <windows.h>
#include <immintrin.h>
#include <stddef.h>

static int ls_fast_supported(void) {
    static int state;
    int v = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    if (!v) {

        v = IsProcessorFeaturePresent(PF_AVX512F_INSTRUCTIONS_AVAILABLE)
                ? 3
                : (IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE) ? 2 : 1);
        __atomic_store_n(&state, v, __ATOMIC_RELEASE);
    }
    return v;
}
__attribute__((target("avx2"), noinline)) static void ls_zero_nonempty(unsigned char *p, size_t n) {
    for (; n >= 256; n -= 256, p += 256) {
        __m256i a = _mm256_loadu_si256((const __m256i *)(p + 0));
        __m256i b = _mm256_loadu_si256((const __m256i *)(p + 32));
        __m256i c = _mm256_loadu_si256((const __m256i *)(p + 64));
        __m256i d = _mm256_loadu_si256((const __m256i *)(p + 96));
        a |= _mm256_loadu_si256((const __m256i *)(p + 128));
        b |= _mm256_loadu_si256((const __m256i *)(p + 160));
        c |= _mm256_loadu_si256((const __m256i *)(p + 192));
        d |= _mm256_loadu_si256((const __m256i *)(p + 224));
        __m256i v = (a | b) | (c | d);
        if (!_mm256_testz_si256(v, v))
            memset(p, 0, 256);
    }
    if (n)
        memset(p, 0, n);
}
__attribute__((target("avx512f"), noinline)) static void ls_zero_avx512(unsigned char *p,
                                                                        size_t n) {
    /* One short prefix keeps all wide reads within a cache line.
       Do not round backwards into the binary, or past the LS tail. */
    size_t prefix = (0 - (uintptr_t)p) & 63;
    if (prefix > n)
        prefix = n;
    if (prefix) {
        memset(p, 0, prefix);
        p += prefix;
        n -= prefix;
    }
    p = __builtin_assume_aligned(p, 64);
    for (; n >= 512; n -= 512, p += 512) {
        __m512i a = _mm512_or_si512(_mm512_loadu_si512(p), _mm512_loadu_si512(p + 64));
        __m512i b = _mm512_or_si512(_mm512_loadu_si512(p + 128), _mm512_loadu_si512(p + 192));
        __m512i c = _mm512_or_si512(_mm512_loadu_si512(p + 256), _mm512_loadu_si512(p + 320));
        __m512i d = _mm512_or_si512(_mm512_loadu_si512(p + 384), _mm512_loadu_si512(p + 448));
        __m512i v = _mm512_or_si512(_mm512_or_si512(a, b), _mm512_or_si512(c, d));
        if (_mm512_test_epi64_mask(v, v))
            memset(p, 0, 512);
    }
    if (n)
        memset(p, 0, n);
}
static void init_banked_job(spu_context *job, size_t binary) {
    int mode = ls_fast_supported();
    if (mode == 1) {
        spu_context_init(job, 0);
        return;
    }
    const size_t begin = offsetof(spu_context, ls_store);
    const size_t end = begin + SPU_LS_SIZE;
    memset(job, 0, begin);
    /* The entire binary prefix is immediately overwritten by memcpy. */
    if (mode == 3)
        ls_zero_avx512(job->ls_store + binary, SPU_LS_SIZE - binary);
    else
        ls_zero_nonempty(job->ls_store + binary, SPU_LS_SIZE - binary);
    memset((unsigned char *)job + end, 0, sizeof(*job) - end);
    job->ls = job->ls_store;
    job->status = SPU_STATUS_STOPPED;
}

enum { SPURS_BANK_COUNT = 10 };
__declspec(thread) unsigned spurs_bank_start;
static spu_context bank[SPURS_BANK_COUNT];
static unsigned inuse;
static uint64_t bank_dirty_pages[SPURS_BANK_COUNT];
/* Opt in only with LS stores and channel hooks instrumented across all
   linked images. Unknown channel or non-PUT already poisons spurs_dirty_pages. */
#if defined(PS3RECOMP_SPURS_TRACK_LS)
static int spurs_track_dirty_ls(void) {
    return 1;
}
#else
static int spurs_track_dirty_ls(void) {
    return 0;
}
#endif
static unsigned sparse_resets, full_resets;
static void spurs_reset_bank(unsigned slot, size_t binary) {
    spu_context *c = bank + slot;
    uint64_t dirty = bank_dirty_pages[slot];
    bank_dirty_pages[slot] = UINT64_MAX;
    if (!dirty || dirty == UINT64_MAX || ls_fast_supported() != 3) {
        init_banked_job(c, binary);
        __atomic_fetch_add(&full_resets, 1, __ATOMIC_RELAXED);
        return;
    }
    /* Reuse normal header and trailer initialization. All selected page
       runs are intersected with the region after the new binary. */
    init_banked_job(c, SPU_LS_SIZE);
    while (dirty) {
        unsigned low = __builtin_ctzll(dirty);
        uint64_t rest = ~(dirty >> low);
        unsigned high = rest ? low + __builtin_ctzll(rest) : 64;
        size_t begin = low * 4096ull, end = high * 4096ull;
        if (begin < binary)
            begin = binary;
        if (begin < end)
            ls_zero_avx512(c->ls_store + begin, end - begin);
        dirty = high < 64 ? dirty & (UINT64_MAX << high) : 0;
    }
#ifdef PS3RECOMP_SPURS_VERIFY_LS
    static unsigned char zero_reference[SPU_LS_SIZE];
    if (memcmp(c->ls_store + binary, zero_reference, SPU_LS_SIZE - binary)) {
        fprintf(stderr, "[spurs-reset] mismatch slot=%u\n", slot);
        abort();
    }
#endif
    unsigned n = __atomic_add_fetch(&sparse_resets, 1, __ATOMIC_RELAXED);
    if (!(n % 100000))
        fprintf(stderr, "[spurs-reset] sparse=%u fallback=%u\n", n,
                __atomic_load_n(&full_resets, __ATOMIC_RELAXED));
}
static uint8_t *published;
static unsigned guard;
static void lock_ls(void) {
    while (__atomic_exchange_n(&guard, 1, __ATOMIC_ACQUIRE))
        __builtin_ia32_pause();
}
static void unlock_ls(void) {
    __atomic_store_n(&guard, 0, __ATOMIC_RELEASE);
}
int spurs_read_job_ls(uint32_t h, uint32_t a, uint32_t n, uint64_t *v) {
    if (!v || !h || !n || n > 8 || a > SPU_LS_SIZE - n)
        return 0;
    lock_ls();
    int ok = published && h == __atomic_load_n(&g_spurs_job_ls_handle, __ATOMIC_ACQUIRE);
    if (ok) {

        *v = 0;
        for (unsigned k = 0; k < n; k++)
            *v = (*v << 8) | published[a + k];
    }
    unlock_ls();
    return ok;
}
static int take_slot(void) {
    lock_ls();
    int i = SPURS_BANK_COUNT;
    /* Prefer the same two LS banks for each worker. Ownership and publication
       remain protected by the existing lock, even across nested jobs. */
    for (unsigned k = 0; k < SPURS_BANK_COUNT; k++) {
        unsigned x = (spurs_bank_start + k) % SPURS_BANK_COUNT;
        if (!(inuse & (1u << x)) && bank[x].ls_store != published) {
            i = (int)x;
            inuse |= 1u << x;
            break;
        }
    }
    unlock_ls();
    return i;
}
static void publish_ls(int i, uint8_t *ls) {
    lock_ls();
    if (i == SPURS_BANK_COUNT || bank[i].ls_store != ls) {
        memcpy(s_job_ls, ls, SPU_LS_SIZE);
        published = s_job_ls;
    } else
        published = ls;
    unlock_ls();
}
