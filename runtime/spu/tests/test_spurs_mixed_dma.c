#include "../spurs_transfer_plan.h"
#include <assert.h>
#include <stdio.h>
static void word(unsigned char *p, unsigned v) {
    for (int j = 3; j >= 0; --j) {
        p[j] = v;
        v >>= 8;
    }
}
static spurs_transfer_plan job(unsigned code, unsigned ea, unsigned cache) {
    unsigned char d[128] = {0};
    word(d + 4, code);
    word(d + 8, 0x10008);
    word(d + 16, 1);
    word(d + 20, 32);
    word(d + 36, 8);
    word(d + 48, 32);
    word(d + 52, ea);
    word(d + 56, 16);
    word(d + 60, cache);
    spurs_transfer_plan plan = {0};
    assert(spurs_plan_parse(&plan, d, 128, 1ull << 32, 0));
    return plan;
}
int main(void) {
    spurs_transfer_plan a = job(0x11000, 0x20000, 0x50000);
    spurs_transfer_plan b = job(0x13000, 0x40000, 0x50000);
    assert(spurs_plan_disjoint(&a, &b) && spurs_plan_disjoint(&b, &a));
    assert(!spurs_excludes_metadata(&a, 0x30000, 128, 0x50000, 0x1fff0, 32));
    b = job(0x13000, 0x40000, 0x20010);
    assert(!spurs_plan_disjoint(&a, &b) && !spurs_plan_disjoint(&b, &a));
    b = job(0x13000, 0x50000, 0x40000);
    assert(!spurs_plan_disjoint(&a, &b) && !spurs_plan_disjoint(&b, &a));
    b = job(0x13000, 0x20010, 0x50000);
    assert(!spurs_plan_disjoint(&a, &b) && !spurs_plan_disjoint(&b, &a));
    puts("PASS mixed images: shared cache, RAW, WAR, WAW, code alias");
}
