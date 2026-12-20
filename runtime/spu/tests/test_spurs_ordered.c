#include "../spurs_profile_table.h"
#include "../spurs_ordered_win.h"
#include <assert.h>
#include <stdio.h>
static spurs_profile_table registry;
static void put(unsigned char *p, unsigned v) {
    for (int i = 3; i >= 0; --i) {
        p[i] = v;
        v >>= 8;
    }
}
static void plans(void) {
    unsigned char d[1024] = {0}, data[32] = {0};
    spurs_transfer_plan a = {0}, b = {0};
    put(d + 4, 0x10000);
    put(d + 8, 0x10008);
    put(d + 20, 32);
    put(d + 24, 32);
    put(d + 48, 32);
    put(d + 52, 0x20000);
    put(d + 60, 2);
    put(data, 0x30000);
    put(data + 16, 0x30040);
    for (unsigned n = 64; n <= 1024; n *= 2) {
        assert(!spurs_plan_parse(&a, d, n, 1ull << 32, 0));
        assert(spurs_plan_parse(&a, d, n, 1ull << 32, 1));
        assert(!spurs_plan_disjoint(&a, &a));
        assert(spurs_resolve_records(&a, data, 1ull << 32));
        assert(!spurs_plan_put(&a, 32, 0, 0x30010, 16));
        assert(!spurs_plan_put(&a, 32, 1, 0x30000, 16));
        assert(spurs_plan_put(&a, 32, 0, 0x30040, 16));
        assert(!spurs_excludes_metadata(&a, 0x30010, 64, 0x40000, 0x10000, 16));
    }
    put(data + 16, 0x30000);
    assert(!spurs_resolve_records(&a, data, 1ull << 32));
    put(data + 16, 0x30040);
    assert(spurs_resolve_records(&a, data, 1ull << 32));
    put(d + 24, 0);
    put(d + 16, 1);
    for (unsigned off = 0x1ff00; off < 0x30100; off += 16) {
        put(d + 52, off);
        assert(spurs_plan_parse(&b, d, 64, 1ull << 32, 0));
        int ok = !(off + 32 > 0x20000 && off < 0x20020) && !(off + 32 > 0x30000 && off < 0x30050);
        assert(spurs_plan_disjoint(&a, &b) == ok && spurs_plan_disjoint(&b, &a) == ok);
    }
    put(d + 52, 0xfffffff0);
    assert(!spurs_plan_parse(&b, d, 64, 1ull << 32, 0));
    spurs_put_trace e = {.plan = a, .channels = 1};
    spurs_observe_put(&e, 32, 0, 0x30040, 16);
    assert(!spurs_trace_complete(&e));
    e.bad = e.mask = 0;
    spurs_observe_put(&e, 32, 0, 0x30000, 16);
    spurs_observe_put(&e, 32, 0, 0x30040, 16);
    assert(spurs_trace_complete(&e));
    spurs_profile *p = spurs_profile_bind(&registry, 0x10000, 1, 16, 4, 123);
    assert(p);
    for (int i = 0; i < 31; i++)
        assert(!spurs_profile_sample(&registry, p, &e, d));
    d[15] = 1;
    for (int i = 0; i < 31; i++)
        assert(!spurs_profile_sample(&registry, p, &e, d));
    assert(spurs_profile_sample(&registry, p, &e, d) == 1);
    assert(!spurs_profile_bind(&registry, 0x10000, 1, 16, 4, 124));
    assert(spurs_profile_state(p) == spurs_DISABLED);
}
typedef struct {
    volatile long permit;
    int index, fail;
} task;
static int published;
static int work(void *ptr) {
    task *t = ptr;
    if (t->fail)
        return 0;
    long permit;
    while (!(permit = __atomic_load_n(&t->permit, __ATOMIC_ACQUIRE)))
        YieldProcessor();
    if (permit == 1) {
        assert(published == t->index);
        published++;
    }
    return 1;
}
int main(void) {
    plans();
    spurs_ordered_lane lanes[4] = {0};
    task tasks[4] = {0};
    for (int k = 0; k < 10000; k++) {
        int fail = k % 5;
        published = 0;
        for (int j = 0; j < 4; j++) {
            tasks[j].index = j;
            tasks[j].fail = fail == j;
            assert(spurs_ordered_submit(lanes + j, work, tasks + j, &tasks[j].permit));
            assert(!spurs_ordered_close(lanes + j));
        }
        assert(spurs_ordered_finish(lanes, 4) == (unsigned)fail && published == fail);
    }
    for (int j = 0; j < 4; j++)
        assert(spurs_ordered_close(lanes + j));
    puts("PASS plans, PUT order, mismatched image and 10000 four-worker batches");
}
