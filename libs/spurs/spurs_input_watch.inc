#ifndef PS3RECOMP_PPU_STORE_OBSERVER
#error "Ordered SPURS execution requires PS3RECOMP_PPU_STORE_OBSERVER in the runtime and loader"
#endif
/* Optional protection for a single producer appending to an END-terminated
 * stream. The shadow cursor is read-only. It never executes a job, changes a
 * guard, or signals the guest. Other producers and indirect DMA are outside
 * this mode. A single thread owns each range table, including the write hook.
 * Never hold the reservation lock while waiting on a worker that may need it. */
typedef struct {
    u32 lo, hi, index;
    u64 tag;
} jc_input_range;
typedef struct {
    u32 next, count, waits, serial, released, early;
    u64 published[4096], copied[4096];
    long owner;
    int disabled;
    jc_input_range ranges[16384];
    unsigned char pages[65536]; /* aliasing only adds exact range checks */
} jc_input_watch;

#include "../../runtime/ppu/ppu_store_observer.h"
static jc_input_watch *jc_watches[MAX_JOBCHAINS];
static __declspec(thread) u32 jc_active_mask;
/* 0 = inactive, 1 = multiple chains, otherwise the only active page table.
   Points to permanent watch storage. Never cache it across guest calls. */
static __declspec(thread) uintptr_t jc_store_filter;
static void jc_before_store(u32 addr, u32 len);
static void jc_refresh_filter(void) {
    u32 mask = jc_active_mask;
    jc_store_filter = !mask                 ? 0
                      : (mask & (mask - 1)) ? 1
                                            : (uintptr_t)jc_watches[__builtin_ctz(mask)]->pages;
    static const uint8_t inactive[65536] = {0};
    ppu_store_filter_pages(jc_before_store, !mask ? inactive
                                            : jc_store_filter == 1
                                                ? NULL
                                                : (const uint8_t *)jc_store_filter);
}
extern u32 ppu_vm_size;

static int jc_input_idle(int i) {
    return !__atomic_load_n(&s_jobchains[i].running, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&s_jobchains[i].kicked, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&s_jobchains[i].running, __ATOMIC_ACQUIRE);
}

static void jc_drop_inputs(jc_input_watch *w, int i) {
    if (jc_active_mask & (1u << i))
        memset(w->pages, 0, sizeof(w->pages));
    w->count = 0;
    jc_active_mask &= ~(1u << i);
    jc_refresh_filter();
}

/* Copied is a generation tag, never a reusable event bit. Wakeups are
   hints only. Re-test both tag and chain state in the outer loop. */
#pragma comment(lib, "Synchronization.lib")
static long jc_waiters[128];
static long *jc_wait_bucket(const void *p) {
    return &jc_waiters[((uintptr_t)p >> 3) & 127u];
}
static void jc_publish_copy(u64 *p, u64 tag) {
    __atomic_exchange_n(p, tag, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(jc_wait_bucket(p), __ATOMIC_SEQ_CST))
        WakeByAddressAll(p);
}
static int jc_park_writer(u64 *p, u64 tag) {
    long *b = jc_wait_bucket(p);
    __atomic_fetch_add(b, 1, __ATOMIC_SEQ_CST);
    u64 old = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    int result = 0;
    if (old != tag) {
        BOOL ok = WaitOnAddress(p, &old, sizeof(old), 1);
        result = ok ? 1 : (GetLastError() == ERROR_TIMEOUT ? 2 : 3);
    }
    __atomic_fetch_sub(b, 1, __ATOMIC_SEQ_CST);
    return result;
}

/* Windows QPC units. One renderer. The DMA writer samples cumulative
   render time around existing waits. Hints never grant access to memory. */
static long long jc_render_ticks;
static long long jc_wait_ticks, jc_overlap_ticks;
static long jc_placement_mode;
static long long jc_render_time(long long t) {
    long long v = __atomic_load_n(&jc_render_ticks, __ATOMIC_ACQUIRE);
    return v < 0 ? v + t : v;
}
static void jc_account_wait(long long begin, long long end, long long before) {
    long long d = end - begin;
    if (d <= 0)
        return;
    long long x = jc_render_time(end) - before;
    if (x < 0)
        x = 0;
    if (x > d)
        x = d;
    __atomic_fetch_add(&jc_overlap_ticks, x, __ATOMIC_RELAXED);
    __atomic_fetch_add(&jc_wait_ticks, d, __ATOMIC_RELAXED);
}
static long long jc_now(void) {
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    return q.QuadPart;
}
/* Opt-in for a single group of six homogeneous SMT pairs.
   Keep all other topologies and user-restricted threads unchanged. */
static INIT_ONCE jc_topology_once = INIT_ONCE_STATIC_INIT;
static DWORD_PTR jc_core_masks[6], jc_allowed_cpus;
static BOOL CALLBACK jc_init_topology(PINIT_ONCE x, PVOID y, PVOID *z) {
    unsigned char buf[4096];
    DWORD len = sizeof(buf);
    DWORD_PTR allowed, system, seen = 0;
    if (GetActiveProcessorGroupCount() != 1 ||
        !GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system) || allowed != system ||
        !GetLogicalProcessorInformationEx(RelationProcessorCore,
                                          (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len))
        return TRUE;
    unsigned count = 0, level = 0;
    for (DWORD off = 0; off < len;) {
        PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX e =
            (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf + off);
        if (!e->Size || e->Size > len - off || e->Relationship != RelationProcessorCore ||
            e->Processor.GroupCount != 1 || count >= 6)
            return TRUE;
        DWORD_PTR bits = e->Processor.GroupMask[0].Mask;
        if (__builtin_popcountll(bits) != 2 || (seen & bits) ||
            (count && level != e->Processor.EfficiencyClass))
            return TRUE;
        level = e->Processor.EfficiencyClass;
        seen |= bits;
        jc_core_masks[count++] = bits;
        off += e->Size;
    }
    if (count == 6 && seen == allowed) {
        jc_allowed_cpus = allowed;
        fprintf(stderr, "[jc_place_thread] six SMT pairs mask=%llx\n", (unsigned long long)allowed);
    }
    return TRUE;
}
static __declspec(thread) int jc_placed;
static int jc_place_thread(unsigned role) {
    static __declspec(thread) DWORD_PTR saved, applied;
    static __declspec(thread) int unavailable;
    int on = __atomic_load_n(&jc_placement_mode, __ATOMIC_RELAXED) == 2;
    if (unavailable || jc_placed == on)
        return jc_placed;
    if (!on) {
        GROUP_AFFINITY now;
        if (GetThreadGroupAffinity(GetCurrentThread(), &now) && now.Mask == applied &&
            !SetThreadAffinityMask(GetCurrentThread(), saved))
            fprintf(stderr, "[jc_place_thread] restore error %lu\n", GetLastError());
        jc_placed = 0;
        return 0;
    }
    InitOnceExecuteOnce(&jc_topology_once, jc_init_topology, NULL, NULL);
    GROUP_AFFINITY ga;
    if (!jc_allowed_cpus || !GetThreadGroupAffinity(GetCurrentThread(), &ga) || ga.Group != 0 ||
        ga.Mask != jc_allowed_cpus) {
        unavailable = 1;
        return 0;
    }
    DWORD_PTR choice = role == 0   ? jc_core_masks[5]
                       : role == 1 ? jc_core_masks[4]
                                   : jc_allowed_cpus & ~(jc_core_masks[5] | jc_core_masks[4]);
    saved = SetThreadAffinityMask(GetCurrentThread(), choice);
    if (!saved) {
        unavailable = 1;
        fprintf(stderr, "[jc_place_thread] set error %lu\n", GetLastError());
        return 0;
    }
    applied = choice;
    jc_placed = 1;
    return 1;
}

void spurs_frame_begin(void) {
    jc_place_thread(1);
    static unsigned frames, positive, negative;
    if (++frames % 16 == 0) {
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        long long w = __atomic_exchange_n(&jc_wait_ticks, 0, __ATOMIC_RELAXED);
        long long x = __atomic_exchange_n(&jc_overlap_ticks, 0, __ATOMIC_RELAXED);
        long enabled = __atomic_load_n(&jc_placement_mode, __ATOMIC_RELAXED);
        /* Clear immediately on low demand. Require two consecutive
           low-overlap windows to exit under sustained contention. */
        if (w < freq.QuadPart / 50) {
            positive = negative = 0;
            enabled = 0;
        } else if (5 * x < w) {
            positive = 0;
            if (negative < 2)
                negative++;
            /* 2 selects a partial prefilter under sustained low overlap.
               This is only a hint. All matching stores retain the DMA guard. */
            if (negative >= 2)
                enabled = 2;
        } else {
            negative = 0;
            if (7 * x > 2 * w) {
                if (positive < 2)
                    positive++;
                if (positive >= 2)
                    enabled = 1;
            } else
                positive = 0;
        }
        __atomic_store_n(&jc_placement_mode, enabled, __ATOMIC_RELEASE);
        fprintf(stderr, "[spurs-overlap] %u %lld %lld %ld\n", frames, w, x, enabled);
    }
    __atomic_fetch_sub(&jc_render_ticks, jc_now(), __ATOMIC_RELEASE);
}
void spurs_frame_end(void) {
    __atomic_fetch_add(&jc_render_ticks, jc_now(), __ATOMIC_RELEASE);
}

static long wait_mode = 3;

static __declspec(thread) u64 *copy_target;
static __declspec(thread) u64 copy_tag;
static void jc_dma_copied(void) {
    if (copy_target)
        jc_publish_copy(copy_target, copy_tag);
    copy_target = NULL;
}
static int jc_copied(jc_input_watch *w, jc_input_range v) {
    return __atomic_load_n(&w->copied[v.index], __ATOMIC_ACQUIRE) == v.tag;
}
static void jc_before_store(u32 addr, u32 len) {
    uintptr_t filter = jc_store_filter;
    if (!len || !filter)
        return;
    if (filter != 1 && len <= 4096) {
        const unsigned char *pages = (const unsigned char *)filter;
        if (!pages[(addr >> 12) & 65535] && !pages[((addr + len - 1) >> 12) & 65535])
            return;
    }
    for (u32 mask = jc_active_mask; mask; mask &= mask - 1) {
        int i = __builtin_ctz(mask);
        jc_input_watch *w = jc_watches[i];
        if (!ppu_store_intersects(w->pages, addr, len))
            continue;
        if (jc_input_idle(i)) {
            jc_drop_inputs(w, i);
            continue;
        }
        for (u32 j = w->count; j; --j) {
            jc_input_range v = w->ranges[j - 1];
            if (addr > v.hi || (u64)addr + len <= v.lo)
                continue;
            if (jc_copied(w, v)) {
                w->ranges[j - 1] = w->ranges[--w->count];
                ++w->released;
                continue;
            }
            LARGE_INTEGER start, now, freq;
            QueryPerformanceFrequency(&freq);
            unsigned parks = 0, timeouts = 0;
            int use_park = __atomic_load_n(&wait_mode, __ATOMIC_RELAXED) & 1;
            QueryPerformanceCounter(&start);
            long long render_before = jc_render_time(start.QuadPart);
            while (!jc_input_idle(i) && !jc_copied(w, v)) {
                for (unsigned pause = 0; pause < 16; ++pause)
                    YieldProcessor();
                QueryPerformanceCounter(&now);
                long long elapsed_ticks = now.QuadPart - start.QuadPart;
                if (use_park && elapsed_ticks > freq.QuadPart / (jc_placed ? 200000 : 12500) &&
                    elapsed_ticks < freq.QuadPart * 9 / 100) {
                    int status = jc_park_writer(&w->copied[v.index], v.tag);
                    if (status)
                        parks++;
                    if (status == 2)
                        timeouts++;
                    if (status == 3)
                        use_park = 0;
                    QueryPerformanceCounter(&now);
                } else if (elapsed_ticks > freq.QuadPart / 50000)
                    SwitchToThread();
                /* No indefinite cycle if this store is needed by the guest. */
                if (now.QuadPart - start.QuadPart >= freq.QuadPart / 10) {
                    fprintf(stderr, "[dma-watch] timeout slot=%d, disabling\n", i);
                    __atomic_store_n(&w->disabled, 1, __ATOMIC_RELEASE);
                    break;
                }
            }
            QueryPerformanceCounter(&now);
            jc_account_wait(start.QuadPart, now.QuadPart, render_before);
            long long us = (now.QuadPart - start.QuadPart) * 1000000 / freq.QuadPart;
            if (++w->waits <= 2 || !(w->waits % 500) || us > 5000)
                fprintf(stderr, "[dma-watch] slot=%d wait=%u store=%x range=%x..%x us=%lld\n", i,
                        w->waits, addr, v.lo, v.hi, us);
            if (!__atomic_load_n(&w->disabled, __ATOMIC_ACQUIRE) && !jc_input_idle(i)) {
                w->ranges[j - 1] = w->ranges[--w->count];
                if (!(++w->early % 25000))
                    fprintf(stderr, "[copied] early=%u released=%u live=%u\n", w->early,
                            w->released, w->count);
                continue; /* older overlapping jobs must also be checked */
            }
            jc_drop_inputs(w, i);
            break;
        }
    }
}

static void jc_watch_init(int i, u32 entry) {
    const char *mode = getenv("SPURS_DMA_WATCH");
    if (!mode || strcmp(mode, "1"))
        return;
    /* Chain registration must already be serialized with use of this slot. */
    jc_input_watch *w = jc_watches[i];
    if (!w)
        w = jc_watches[i] = calloc(1, sizeof(*w));
    if (!w)
        return;
    jc_drop_inputs(w, i);
    w->owner = 0;
    w->next = entry;
    w->waits = 0;
    __atomic_store_n(&w->disabled, 0, __ATOMIC_RELEASE);
    ppu_set_store_observer(jc_before_store);
    fprintf(stderr, "[dma-watch] enabled slot=%d entry=%x\n", i, entry);
}

static int jc_readable(u32 a, u32 len) {
    return a >= 0x10000 && (u64)a + len <= (ppu_vm_size ? (u64)ppu_vm_size : 0x100000000ull);
}

static void jc_watch_run(int i) {
    jc_input_watch *w = jc_watches[i];
    if (!w)
        return;
    long tid = (long)GetCurrentThreadId();
    long owner = __atomic_load_n(&w->owner, __ATOMIC_ACQUIRE);
    if (!owner)
        owner = _InterlockedCompareExchange(&w->owner, tid, 0);
    if ((owner && owner != tid) || __atomic_load_n(&w->disabled, __ATOMIC_ACQUIRE))
        return;
    jc_place_thread(0);
    if (jc_input_idle(i))
        jc_drop_inputs(w, i);
    u32 pc = w->next, ret = 0;
    /* Accept bounded direct lists. A replaced END is the first new word. */
    for (unsigned step = 0; step < 4096; ++step) {
        if ((pc & 7) || !jc_readable(pc, 8))
            break;
        u64 cmd = vm_read64(pc);
        if (!cmd || cmd > 0xffffffffull)
            break;
        u32 op = cmd & 7;
        if (cmd == 127 && !ret) {
            w->next = pc;
            return;
        }
        if (cmd == 119 && ret) {
            pc = ret;
            ret = 0;
            continue;
        }
        if (op == 1 || op == 3) {
            pc = (u32)cmd & ~7u;
            continue;
        }
        if (op == 4 && !ret) {
            ret = pc + 8;
            pc = (u32)cmd & ~7u;
            continue;
        }
        if (op == 2 || op == 5) {
            pc += 8;
            continue;
        }
        if (op)
            break;
        u32 d = (u32)cmd, ds = s_jobchains[i].size_desc;
        if (ds < 48 || ds > 1024 || !jc_readable(d, ds))
            break;
        u32 index = (pc >> 3) & 4095;
        if (!++w->serial)
            goto unsupported;
        u64 tag = ((u64)pc << 32) | w->serial;
        __atomic_store_n(&w->published[index], tag, __ATOMIC_RELEASE);
        u32 bytes = vm_read16(d + 10);
        if ((bytes & 7) || bytes > ds - 48)
            break;
        u32 cache_bytes = vm_read32(d + 36);
        if (cache_bytes && !(cache_bytes & 7) && cache_bytes <= 32 &&
            bytes + cache_bytes <= ds - 48 && !vm_read32(d + 32) && vm_read32(d + 16) == 1 &&
            !vm_read32(d + 24))
            bytes += cache_bytes;
        for (u32 off = 48; off < 48 + bytes; off += 8) {
            u32 size = vm_read32(d + off) & 0x7fff, ea = vm_read32(d + off + 4);
            if (!size || !ea)
                continue;
            if (!jc_readable(ea, size) || w->count == 16384)
                goto unsupported;
            u32 hi = ea + size - 1;
            w->ranges[w->count++] = (jc_input_range){ea, hi, index, tag};
            for (u32 p = ea >> 12; p <= (hi >> 12); ++p)
                w->pages[p & 65535] = 1;
            if (!(jc_active_mask & (1u << i))) {
                jc_active_mask |= 1u << i;
                jc_refresh_filter();
            }
        }
        pc += 8;
    }
unsupported:
    fprintf(stderr, "[dma-watch] unsupported slot=%d pc=%x, disabling\n", i, pc);
    jc_drop_inputs(w, i);
    __atomic_store_n(&w->disabled, 1, __ATOMIC_RELEASE);
}
