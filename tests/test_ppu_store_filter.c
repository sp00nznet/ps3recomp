#include <stdio.h>
#include "../runtime/ppu/ppu_store_observer.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "failed: %s\n", #expr); return 1; } } while (0)

int main(void)
{
    static uint8_t pages[65536];
    CHECK(ppu_store_intersects(NULL, 0, 4));
    CHECK(ppu_store_intersects(pages, 0, 8193));
    CHECK(!ppu_store_intersects(pages, 0, 4096));
    pages[1] = 1;
    for (uint32_t width = 1; width <= 4096; width *= 2) {
        for (uint32_t a = 0; a < 12288; ++a) {
            int hit = a < 8192 && a + width > 4096;
            CHECK(ppu_store_intersects(pages, a, width) == hit);
            CHECK(ppu_store_intersects(pages, a + 0xf0000000u, width) == hit);
        }
    }
    pages[1] = 0;
    CHECK(!ppu_store_intersects(pages, 4095, 2));
    pages[0] = 1;
    CHECK(!ppu_store_intersects(pages, UINT32_MAX, 1));
    CHECK(ppu_store_intersects(pages, UINT32_MAX, 2));
    puts("Store observer page boundaries, aliases and wraparound passed");
    return 0;
}
