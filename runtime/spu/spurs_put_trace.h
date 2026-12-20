#pragma once
#include "spurs_transfer_plan.h"
/* Diagnostic evidence only. Repetition cannot prove future accesses. */
#define spurs_IMAGE_LIMIT 131072u
#define spurs_MIN_SAMPLES 32u
typedef struct {
    unsigned count, bytes, addr, spurs_costly_samples;
    int image;
    unsigned char program[spurs_IMAGE_LIMIT];
} spurs_image_samples;
typedef struct {
    spurs_transfer_plan plan;
    unsigned mask, bad, channels, spurs_costly;
} spurs_put_trace;
static inline void spurs_observe_put(spurs_put_trace *e, unsigned cmd, unsigned hi, unsigned ea,
                                     unsigned n) {
    if (!spurs_plan_put(&e->plan, cmd, hi, ea, n)) {
        e->bad = 1;
        return;
    }
    if (e->plan.records) {
        if (e->mask >= e->plan.records || e->plan.ea[e->mask] != ea)
            e->bad = 1;
        else
            ++e->mask;
        return;
    }
    if (e->plan.capacity) {
        if (e->mask)
            e->bad = 1;
        e->mask = 1;
        return;
    }
    for (unsigned i = 0; i < e->plan.count; i++) {
        spurs_plan_span v = e->plan.v[i];
        if (v.base == ea && v.len == n && !(e->mask & (1u << i))) {
            e->mask |= 1u << i;
            return;
        }
    }
    e->bad = 1;
}
static inline int spurs_trace_complete(const spurs_put_trace *e) {
    if (e->plan.records)
        return e->channels && !e->bad && e->mask == e->plan.records;
    if (e->plan.capacity)
        return e->channels && !e->bad && e->mask == 1;
    return e->channels && !e->bad && e->plan.count && e->plan.count <= SPURS_PLAN_CAP &&
           e->mask == ((1u << e->plan.count) - 1);
}
static inline int spurs_sample_image(spurs_image_samples *p, const spurs_put_trace *e, int image,
                                     unsigned addr, unsigned bytes, const unsigned char *program) {
    if (!spurs_trace_complete(e) || !bytes || bytes > spurs_IMAGE_LIMIT || !program || !addr) {
        p->count = 0;
        return 0;
    }
    if (!p->count || image != p->image || addr != p->addr || bytes != p->bytes ||
        memcmp(p->program, program, bytes)) {
        p->image = image;
        p->addr = addr;
        p->bytes = bytes;
        p->count = 0;
        memcpy(p->program, program, bytes);
    }
    if (!p->count)
        p->spurs_costly_samples = 0;
    if (e->plan.capacity && e->spurs_costly)
        ++p->spurs_costly_samples;
    return ++p->count == spurs_MIN_SAMPLES;
}
