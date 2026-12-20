#pragma once
#include <stdint.h>
#include <string.h>
#define SPURS_PLAN_CAP 26u
#define SPURS_PLAN_BYTES 32768u
typedef struct {
    uint32_t base, len, offset;
} spurs_plan_span;
typedef struct {
    uint32_t count, total, cache, out, capacity;
    uint32_t records, step, width, ea[128];
    spurs_plan_span v[SPURS_PLAN_CAP + 4];
} spurs_transfer_plan;
#include "spurs_dma_ranges.h"
#define spurs_plan_be spurs_dma_word
/* Decode a caller-validated snapshot. A counted output layout is a
 * program contract, never inferred from user data alone. Recheck the
 * snapshot before committing. An unsuccessful plan must be discarded. */
static inline int spurs_plan_overlap(uint32_t a, uint32_t n, uint32_t b, uint32_t m) {
    return (uint64_t)a + n > b && (uint64_t)b + m > a;
}
static inline int spurs_valid_desc_size(unsigned n) {
    return n == 64 || n == 128 || n == 256 || n == 512 || n == 1024;
}
static inline unsigned spurs_layout_key(const unsigned char *d, unsigned ds) {
    return (spurs_plan_be(d + 24) ? 0x80000000u : 0u) | ds << 16 |
           (spurs_plan_be(d + 8) & 0xffffu) << 6 | spurs_plan_be(d + 36);
}
static inline unsigned spurs_ls_align(unsigned n) { return (n + 1023) & ~1023u; }
static inline int spurs_plan_parse(spurs_transfer_plan *p, const unsigned char *d, uint32_t ds,
                                   uint64_t limit, int counted_layout) {
    if (!p)
        return 0;
    p->records = 0;
    p->count = p->cache = p->total = p->out = p->capacity = 0;
    if (!d || !spurs_valid_desc_size(ds) || spurs_plan_be(d) || limit > 0x100000000ull)
        return 0;
    unsigned list = spurs_plan_be(d + 8) & 65535u, cache = spurs_plan_be(d + 36);
    unsigned capacity = spurs_plan_be(d + 24);
    if (!(list | cache) || ((cache | list) & 7) || cache > 32 || list > SPURS_PLAN_CAP * 8 ||
        list + cache > ds - 48 || spurs_plan_be(d + 12) ||
        spurs_plan_be(d + 16) != (capacity ? 0u : 1u) || (cache && spurs_plan_be(d + 32)))
        return 0;
    /* Candidate counted records: one direct list, no cache.
       Count is the second user word. Strides must be exact; accept
       only after the observed ordered writes corroborate the layout. */
    if (capacity) {
        if (!counted_layout || list != 8 || cache || ds < 64 || capacity > 16384 || (capacity & 15))
            return 0;
        unsigned cnt = spurs_plan_be(d + 60), bytes = spurs_plan_be(d + 20);
        if (cnt < 2 || cnt > 128 || !bytes || bytes % cnt || capacity % cnt ||
            ((bytes / cnt | capacity / cnt) & 15))
            return 0;
        p->records = cnt;
        p->step = bytes / cnt;
        p->width = capacity / cnt;
        p->capacity = capacity;
    }
    unsigned sum = 0, io = 0, ss = spurs_plan_be(d + 28), stk = (ss >> 16) * 16;
    unsigned ls = spurs_ls_align((spurs_plan_be(d + 8) >> 16) * 16) +
                  spurs_ls_align((ss & 65535) * 16 + (stk ? stk : 8192));
    for (unsigned i = 0; i < (list + cache) / 8; i++) {
        unsigned n = spurs_plan_be(d + 48 + 8 * i), ea = spurs_plan_be(d + 52 + 8 * i);

        if (!n || n > 16384u || ((n | ea) & 15) || ea < 65536 || (uint64_t)ea + n > limit ||
            n > SPURS_PLAN_BYTES - sum)
            return 0;

        for (unsigned k = 0; k < i && k < list / 8; k++)
            if (spurs_plan_overlap(ea, n, p->v[k].base, p->v[k].len))
                return 0;
        p->v[i] = (spurs_plan_span){ea, n, sum};
        sum += n;
        if (i < list / 8)
            io += n;
        else
            ls += spurs_ls_align(n);
    }
    if (!list || !sum || io != spurs_plan_be(d + 20) ||
        ls + spurs_ls_align(io) + spurs_ls_align(capacity) > 0x3fbc0)
        return 0;
    p->count = list / 8;
    p->cache = cache / 8;
    p->total = io;
    return 1;
}
/* Record output candidates. Never infer that destinations are packed.
   Reserve even the holes, reject overlapping records and unsafe aliases. */
static inline int spurs_resolve_records(spurs_transfer_plan *p, const unsigned char *input,
                                        uint64_t limit) {
    if (!p->records)
        return 1;
    if (!input || limit > 0x100000000ull)
        return 0;
    uint32_t lo = ~0u;
    uint64_t hi = 0;
    for (unsigned i = 0; i < p->records; i++) {
        unsigned ea = spurs_plan_be(input + i * p->step);
        uint64_t end = (uint64_t)ea + p->width;
        if (ea < 65536 || ea % 16 || end > limit || (i && ea < hi))
            return 0;
        if (!i)
            lo = ea;
        hi = end;
        p->ea[i] = ea;
    }
    p->out = lo;
    p->capacity = (uint32_t)(hi - lo);
    return !spurs_plan_overlap(lo, p->capacity, p->v[0].base, p->total);
}
static inline int spurs_plan_put(const spurs_transfer_plan *p, unsigned cmd, unsigned hi,
                                 unsigned ea, unsigned n) {
    if (cmd != 32 || hi || !n)
        return 0;
    if (p->records) {
        if (!p->out || n != p->width)
            return 0;
        for (unsigned i = 0; i < p->records; i++)
            if (ea == p->ea[i])
                return 1;
        return 0;
    }

    for (unsigned i = 0; i < p->count; i++)
        if (ea >= p->v[i].base && (uint64_t)ea + n <= (uint64_t)p->v[i].base + p->v[i].len)
            return 1;
    return 0;
}
static inline int spurs_plan_excludes(const spurs_transfer_plan *p, unsigned a, unsigned n) {
    if (!n)
        return 1;
    if (p->capacity)
        return !spurs_plan_overlap(p->out, p->capacity, a, n);
    for (unsigned i = 0; i < p->count; i++)
        if (spurs_plan_overlap(p->v[i].base, p->v[i].len, a, n))
            return 0;
    return 1;
}
static inline int spurs_plan_disjoint(const spurs_transfer_plan *x, const spurs_transfer_plan *y) {
    if ((x->records && !x->out) || (y->records && !y->out))
        return 0;
    if ((!x->count && !x->capacity) || (!y->count && !y->capacity))
        return 0;
    /* All reads versus peer writes; use the full possible destination
       for output/output hazards even for partial PUTs. */
    if (x->capacity && !spurs_plan_excludes(y, x->out, x->capacity))
        return 0;
    if (y->capacity && !spurs_plan_excludes(x, y->out, y->capacity))
        return 0;
    for (unsigned i = 0; i < x->count + x->cache; i++)
        if (!spurs_plan_excludes(y, x->v[i].base, x->v[i].len))
            return 0;
    for (unsigned i = y->capacity ? 0 : y->count; i < y->count + y->cache; i++)
        if (!spurs_plan_excludes(x, y->v[i].base, y->v[i].len))
            return 0;
    return 1;
}
static inline int spurs_excludes_metadata(const spurs_transfer_plan *p, unsigned d, unsigned ds,
                                          unsigned pc, unsigned code, unsigned bytes) {
    return spurs_plan_excludes(p, d, ds) && spurs_plan_excludes(p, pc, 8) &&
           spurs_plan_excludes(p, code, bytes);
}
