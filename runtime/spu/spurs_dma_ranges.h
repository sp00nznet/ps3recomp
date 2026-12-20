/* Conservative access sets for known SPURS job layouts. This proves
 * disjointness only for declared spans. Callers must separately establish
 * that the program cannot issue undeclared transfers or side effects. */
#pragma once
#include <stdint.h>

enum { SPURS_MAX_RANGES = 160 };
typedef struct {
    uint32_t ea, size;
    int writable;
} spurs_dma_span;
typedef struct {
    unsigned count;
    spurs_dma_span spans[SPURS_MAX_RANGES];
} spurs_dma_set;

static inline int spurs_dma_add(spurs_dma_set *set, uint32_t ea, uint32_t n,
                                int write, uint64_t limit)
{
    if (!set || set->count >= SPURS_MAX_RANGES || !n || !ea ||
        limit > (UINT64_C(1) << 32) || (uint64_t)ea + n > limit) return 0;
    spurs_dma_span *span = &set->spans[set->count++];
    span->ea = ea;
    span->size = n;
    span->writable = write;
    return 1;
}

static inline int spurs_dma_disjoint(const spurs_dma_set *a, const spurs_dma_set *b)
{
    if (!a || !b || !a->count || !b->count ||
        a->count > SPURS_MAX_RANGES || b->count > SPURS_MAX_RANGES) return 0;
    for (unsigned i = 0; i < a->count; ++i) {
        const spurs_dma_span *x = &a->spans[i];
        for (unsigned j = 0; j < b->count; ++j) {
            const spurs_dma_span *y = &b->spans[j];
            if ((x->writable || y->writable) &&
                (uint64_t)x->ea + x->size > y->ea &&
                (uint64_t)y->ea + y->size > x->ea) return 0;
        }
    }
    return 1;
}

static inline uint32_t spurs_dma_word(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

/* Decode a snapshot, never live guest memory. Reject separate output
 * buffers here: user data cannot imply an output layout generically. */
static inline int spurs_dma_decode(spurs_dma_set *set, const unsigned char *d,
                                   uint32_t size, uint32_t ea, uint64_t limit)
{
    if (!set) return 0;
    set->count = 0;
    if (!d || size < 64 || size > 1024 || (size & (size - 1))) return 0;
    unsigned input = spurs_dma_word(d + 8) & 65535;
    unsigned cache = spurs_dma_word(d + 36);
    unsigned binary = (spurs_dma_word(d + 8) >> 16) * 16;
    if (!input || (input | cache) & 7 || cache > 32 || input > 26 * 8 ||
        input + cache > size - 48 || spurs_dma_word(d) || spurs_dma_word(d + 12) ||
        spurs_dma_word(d + 16) != 1 || spurs_dma_word(d + 24) ||
        (cache && spurs_dma_word(d + 32))) return 0;
    spurs_dma_set tmp = {0};
    if (!spurs_dma_add(&tmp, ea, size, 0, limit) ||
        !spurs_dma_add(&tmp, spurs_dma_word(d + 4) & ~1u, binary, 0, limit)) return 0;
    unsigned total = 0;
    for (unsigned off = 0; off < input + cache; off += 8) {
        unsigned n = spurs_dma_word(d + 48 + off);
        unsigned addr = spurs_dma_word(d + 52 + off);
        if (n > 16384 || ((n | addr) & 15) ||
            !spurs_dma_add(&tmp, addr, n, off < input, limit)) return 0;
        if (off < input) total += n;
    }
    if (total != spurs_dma_word(d + 20)) return 0;
    *set = tmp;
    return 1;
}
