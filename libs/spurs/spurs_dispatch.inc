#ifndef PS3RECOMP_SPURS_MIN_JOB_TENTHS_US
#define PS3RECOMP_SPURS_MIN_JOB_TENTHS_US 120u
#endif
__declspec(align(64)) static spurs_candidate lanes[4];
#include "../../runtime/spu/spurs_ordered_win.h"

static spurs_ordered_lane workers[4];
static long lane_lock;
extern void spurs_job_set_spu_num(uint32_t n);
static int run_lane(void *arg) {
    jc_place_thread(3 + (unsigned)((spurs_candidate *)arg - lanes));
    extern __declspec(thread) unsigned spurs_bank_start;
    spurs_bank_start = 2u + 2u * (unsigned)(((spurs_candidate *)arg) - lanes);
    spurs_candidate *a = (spurs_candidate *)arg;
    /* For a shared immutable registry key the leader already compared
       the image once. Repeat on the worker before dispatch, retaining
       exact dispatch fingerprinting and all commit-time checks. */
    if (a->profile == a->prior[0] &&
        (spurs_profile_state(a->profile) != spurs_QUALIFIED ||
         memcmp(a->profile->trained.program, vm_base + a->code, a->profile->bytes)))
        return 0;
    spurs_ahead = a;
    spurs_job_set_spu_num(a->spu);
    jc_run_one_job(a->d, a->idx, a->ds, a->owner);
    spurs_ahead = NULL;
    if (a->finished && !a->invalid) {
        jc_publish_copy(a->target, a->tag);
        jc_signal_done(a->chain, a->idx);
    } else
        a->invalid = 1;
    return !a->invalid;
}
static int qualify(spurs_candidate *a, u32 d, u32 pc, jc_input_watch *w, spurs_profile *verified) {
    const unsigned char *desc = a->desc;
    if (!d || (d & 63) || spurs_plan_be(desc) ||
        !spurs_plan_parse(&a->plan, desc, a->ds, ppu_vm_size ? (u64)ppu_vm_size : 0x100000000ull,
                          SPURS_ALLOW_RECORDS))
        return 0;
    if (a->plan.records &&
        (!jc_readable(a->plan.v[0].base, a->plan.total) ||
         !spurs_resolve_records(&a->plan, vm_base + a->plan.v[0].base,
                                ppu_vm_size ? (u64)ppu_vm_size : 0x100000000ull)))
        return 0;
    a->code = spurs_plan_be(desc + 4) & ~1u;
    a->profile =
        spurs_profile_find(&spurs_profiles, a->code,
                           spurs_layout_key(desc, a->ds) | (a->plan.records ? 0x40000000u : 0),
                           (spurs_plan_be(desc + 8) >> 16) * 16);
    if (!a->profile || spurs_profile_state(a->profile) != spurs_QUALIFIED ||
        !spurs_excludes_metadata(&a->plan, d, a->ds, pc, a->code, a->profile->bytes))
        return 0;
    if (a->code != a->profile->addr || !jc_readable(a->code, a->profile->bytes) ||
        (a->profile != verified &&
         memcmp(a->profile->trained.program, vm_base + a->code, a->profile->bytes)))
        return 0;
    a->d = d;
    a->pc = pc;
    unsigned index = (pc >> 3) & 4095;
    a->tag = __atomic_load_n(&w->published[index], __ATOMIC_ACQUIRE);
    a->target = &w->copied[index];
    if ((a->tag >> 32) != pc || __atomic_load_n(a->target, __ATOMIC_ACQUIRE) == a->tag)
        return 0;
    return 1;
}
static int independent(const spurs_candidate *a, const spurs_candidate *b) {
    return !spurs_plan_overlap(a->d, a->ds, b->d, b->ds) &&
           spurs_excludes_metadata(&a->plan, b->d, b->ds, b->pc, b->code, b->profile->bytes) &&
           spurs_excludes_metadata(&b->plan, a->d, a->ds, a->pc, a->code, a->profile->bytes) &&
           spurs_plan_disjoint(&a->plan, &b->plan);
}
static unsigned mixed_jobs, conflicting_jobs, cached_jobs;
/* Leading job execution only, excludes dispatch and tail. Profiles
   are stable until process exit. Thread local history, never a permit. */
typedef struct {
    unsigned sum, n, cost;
} jc_timing;
static __declspec(thread) jc_timing timing_history[spurs_MAX_PROFILES];
static __declspec(thread) jc_timing *current_timing;
static __declspec(thread) long long timing_frequency;
static void jc_record_cost(jc_timing *p, long long t) {
    if (!timing_frequency) {
        LARGE_INTEGER hz;
        QueryPerformanceFrequency(&hz);
        timing_frequency = hz.QuadPart;
    }
    if (t <= 0 || timing_frequency <= 0)
        return;
    unsigned cost =
        t >= timing_frequency / 10000 ? 1000 : (unsigned)(t * 10000000 / timing_frequency);
    p->sum += cost;
    if (++p->n == 32) {
        p->cost = (p->sum + 16) / 32;
        p->n = p->sum = 0;
    }
}
/* Negative scheduling hint only. An immutable profile key may select
   the original serial path, never grant a lane or authorize DMA.
   Continue timing serial jobs to recover after workload changes. */
static jc_timing *jc_serial_hint(spurs_profile_table *r, const unsigned char *d, unsigned ds) {
    if (!spurs_valid_desc_size(ds) || spurs_plan_be(d + 24) || spurs_plan_be(d))
        return NULL;
    spurs_profile *p = spurs_profile_find(r, spurs_plan_be(d + 4) & ~1u, spurs_layout_key(d, ds),
                                          (spurs_plan_be(d + 8) >> 16) * 16);
    if (!p || spurs_profile_state(p) != spurs_QUALIFIED)
        return NULL;
    jc_timing *t = timing_history + (p - r->v);
    return t->cost && t->cost < PS3RECOMP_SPURS_MIN_JOB_TENTHS_US ? t : NULL;
}
static int start_ahead(int slot, u32 pc, u32 d, u32 idx, u32 ds, jc_input_watch *w) {
    if (pc > 0xffffffdfU || !spurs_valid_desc_size(ds) || !w ||
        __atomic_load_n(&w->disabled, __ATOMIC_ACQUIRE) || !jc_readable(d, ds))
        return 0;
    if (jc_placed && d && !(d & 63) &&
        (current_timing = jc_serial_hint(&spurs_profiles, vm_base + d, ds)))
        return 0;
    if (_InterlockedCompareExchange(&lane_lock, 1, 0))
        return 0;
    static spurs_candidate first;
    int count = 0;
    first.ds = ds;
    memcpy(first.desc, vm_base + d, ds);
    if (!qualify(&first, d, pc, w, NULL) || memcmp(first.desc, vm_base + d, ds))
        goto end;
    const int lane_count = 4;
    int limit_lanes = jc_placed ? 3 : lane_count;
    if (first.plan.records && limit_lanes > 3)
        limit_lanes = 3;
    if (jc_placed && !first.plan.records) {
        jc_timing *t = timing_history + (first.profile - spurs_profiles.v);
        current_timing = t;
        /* Only execution time guides batching. Serial fallback keeps
           the normal copy notification and completion event. */
        if (t->cost && t->cost < PS3RECOMP_SPURS_MIN_JOB_TENTHS_US)
            goto end;
    }
    for (int k = 0; k < limit_lanes; k++) {
        u32 p = pc + 8 * (k + 1);
        if (!jc_readable(p, 8))
            break;
        u64 word = vm_read64(p);
        spurs_candidate *a = &lanes[k];
        if (!word || word > 0xffffffffull || (word & 63) || !jc_readable((u32)word, ds))
            break;
        a->ds = ds;
        memcpy(a->desc, vm_base + word, ds);
        if (!qualify(a, (u32)word, p, w, first.profile))
            break;
        if (!!a->plan.records != !!first.plan.records)
            break;
        int ok = independent(a, &first);
        a->prior[0] = first.profile;
        for (int q = 0; q < 3; q++) {
            a->prior[q + 1] = q < k ? lanes[q].profile : NULL;
            if (q < k && !independent(a, &lanes[q]))
                ok = 0;
        }
        if (!ok) {
            conflicting_jobs++;
            break;
        }
        a->idx = idx + 1 + k;
        a->chain = s_jobchains[slot].jc_ea;
        a->owner = s_jobchains[slot].spurs_ea;
        a->spu = jc_spu_for(slot);
        a->early = a->done = a->turn = a->checked = a->invalid = a->finished = 0;
        if (memcmp(a->desc, vm_base + a->d, ds))
            break;
        for (unsigned r = 0; r < a->plan.count + a->plan.cache; r++) {
            const spurs_plan_span *v = a->plan.v + r;
            memcpy(a->bytes + v->offset, vm_base + v->base, v->len);
        }
        if (a->plan.records) {
            int same = 1;
            for (unsigned i = 0; i < a->plan.records; i++)
                if (spurs_plan_be(a->bytes + i * a->plan.step) != a->plan.ea[i]) {
                    same = 0;
                    break;
                }
            if (!same)
                break;
        }
        if (!spurs_ordered_submit(workers + k, run_lane, a, &a->turn))
            break;
        count++;
    }
end:
    if (count) {
        spurs_leader_profile = first.profile;
        spurs_plan_leader = &first.plan;
    } else
        _InterlockedExchange(&lane_lock, 0);
    return count;
}
static int finish_ahead(int count) {
    static unsigned early;
    int committed = (int)spurs_ordered_finish(workers, count);
    for (int k = 0; k < committed; k++)
        early += lanes[k].early;
    for (int k = 0; k < committed; k++) {
        spurs_candidate *a = &lanes[k];
        spurs_profile *pr = a->profile;
        if (pr->image != a->prior[0]->image) {
            if (++mixed_jobs <= 4 || !(mixed_jobs % 20000))
                fprintf(stderr, "[spurs-cross] mixed=%u leader=%d worker=%d\n", mixed_jobs,
                        a->prior[0]->image, pr->image);
        }
        if (a->plan.cache)
            cached_jobs++;
        if (++pr->commits == 1 || !(pr->commits % (a->plan.records ? 4000 : 20000)))
            fprintf(stderr,
                    "[spurs-profile] image=%d addr=%x committed=%u ds=%u io=%u cache=%u mixed=%u "
                    "cached=%u conflicts=%u\n",
                    pr->image, pr->addr, pr->commits, a->ds, a->plan.count, a->plan.cache,
                    mixed_jobs, cached_jobs, conflicting_jobs);
    }
    static unsigned total, retry;
    retry += count - committed;
    if (!total || total / 20000 != (total + committed) / 20000 || count != committed)
        fprintf(stderr, "[spurs_ahead] committed=%u retries=%u early=%u hot=%u cold=%u\n",
                total + committed, retry, early,
                workers[0].hot + workers[1].hot + workers[2].hot + workers[3].hot,
                workers[0].cold + workers[1].cold + workers[2].cold + workers[3].cold);
    total += committed;
    _InterlockedExchange(&lane_lock, 0);
    return committed;
}
