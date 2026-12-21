#include "../spurs_dma_ranges.h"
#include <assert.h>
int main(void)
{
    unsigned char d[1024] = {0};
    spurs_dma_set a = {0}, b = {0};
    const uint64_t limit = UINT64_C(1) << 32;
    d[6] = 1; d[9] = 1; d[11] = 8; d[19] = 1; d[23] = 16;
    d[39] = 8; d[51] = 16; d[54] = 16; d[59] = 16; d[62] = 32;
    for (unsigned n = 64; n <= 1024; n *= 2) {
        assert(spurs_dma_decode(&a, d, n, 0x3000, limit));
        assert(!spurs_dma_disjoint(&a, &a));
        d[54] = 17;
        assert(spurs_dma_decode(&b, d, n, 0x4000, limit));
        assert(spurs_dma_disjoint(&a, &b) && spurs_dma_disjoint(&b, &a));
        d[54] = 16;
        assert(spurs_dma_add(&b, 0x2000, 16, 1, limit));
        assert(!spurs_dma_disjoint(&a, &b));
    }
    assert(!spurs_dma_add(&b, UINT32_MAX, 2, 1, limit));
    assert(spurs_dma_add(&b, UINT32_MAX, 1, 1, limit));
    d[27] = 1;
    assert(!spurs_dma_decode(&a, d, 64, 0x3000, limit) && !a.count);
    d[27] = 0; d[11] = 16;
    assert(!spurs_dma_decode(&a, d, 64, 0x3000, limit));
    assert(!spurs_dma_decode(&a, d, 32, 0x3000, limit));
    return 0;
}
