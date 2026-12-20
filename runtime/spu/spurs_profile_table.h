#pragma once
/* Zero initialize. Clang/GCC atomics. A match is advisory; verify current image bytes before use.
 */
#include "spurs_put_trace.h"
/* Entries never move or get recycled. Published keys are immutable. */
#define spurs_MAX_PROFILES 32u
enum { spurs_OBSERVING = 1, spurs_QUALIFIED = 2, spurs_DISABLED = 3 };
typedef struct {
    unsigned addr, bytes, shape;
    int image;
    uintptr_t entry;
    long state;
    unsigned samples, commits, rejected;
    spurs_image_samples trained;
} spurs_profile;
typedef struct {
    long lock;
    unsigned used;
    spurs_profile v[spurs_MAX_PROFILES];
} spurs_profile_table;

static inline long spurs_profile_state(spurs_profile *p) {
    return __atomic_load_n(&p->state, __ATOMIC_ACQUIRE);
}
static inline spurs_profile *spurs_profile_find(spurs_profile_table *r, unsigned addr,
                                                unsigned shape, unsigned bytes) {
    unsigned n = __atomic_load_n(&r->used, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < n; i++)
        if (r->v[i].addr == addr && r->v[i].shape == shape && r->v[i].bytes == bytes)
            return r->v + i;
    return NULL;
}
static inline spurs_profile *spurs_profile_bind(spurs_profile_table *r, unsigned addr,
                                                unsigned shape, unsigned bytes, int image,
                                                uintptr_t entry) {
    if (!addr || !bytes || bytes > spurs_IMAGE_LIMIT || !entry)
        return NULL;
    spurs_profile *p = spurs_profile_find(r, addr, shape, bytes);
    if (!p) {
        if (__atomic_exchange_n(&r->lock, 1, __ATOMIC_ACQUIRE))
            return NULL;
        p = spurs_profile_find(r, addr, shape, bytes);
        unsigned i = __atomic_load_n(&r->used, __ATOMIC_RELAXED);
        if (!p && i < spurs_MAX_PROFILES) {
            p = r->v + i;
            p->addr = addr;
            p->shape = shape;
            p->bytes = bytes;
            p->image = image;
            p->entry = entry;
            p->state = spurs_OBSERVING;
            __atomic_store_n(&r->used, i + 1, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&r->lock, 0, __ATOMIC_RELEASE);
    }
    if (p && (p->image != image || p->entry != entry)) {
        __atomic_exchange_n(&p->state, spurs_DISABLED, __ATOMIC_ACQ_REL);
        return NULL;
    }
    return p;
}
static inline int spurs_profile_sample(spurs_profile_table *r, spurs_profile *p, spurs_put_trace *e,
                                       const unsigned char *code) {
    if (!p || spurs_profile_state(p) != spurs_OBSERVING)
        return 0;
    while (__atomic_exchange_n(&r->lock, 1,
                               __ATOMIC_ACQUIRE)) { /* hold only while collecting samples */
    }
    int result = 0;
    if (spurs_profile_state(p) == spurs_OBSERVING) {
        ++p->samples;
        if (spurs_sample_image(&p->trained, e, p->image, p->addr, p->bytes, code)) {
            long old = spurs_OBSERVING;
            result = __atomic_compare_exchange_n(&p->state, &old, spurs_QUALIFIED, 0,
                                                 __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        } else if (!p->trained.count && ++p->rejected == 32) {
            __atomic_store_n(&p->state, spurs_DISABLED, __ATOMIC_RELEASE);
            result = -1;
        }
    }
    __atomic_store_n(&r->lock, 0, __ATOMIC_RELEASE);
    return result;
}
