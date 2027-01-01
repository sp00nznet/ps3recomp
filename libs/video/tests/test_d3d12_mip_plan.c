#include "../rsx_d3d12_mip_plan.h"
#include <stdio.h>
#include <string.h>

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "failed: %s\n", #e); return 1; } } while (0)

int main(void)
{
    RSXMipPlan p;
    u64 bytes = 512;
    /* BC1 8x8 through 1x1, including the two sub-block dimensions. */
    CHECK(rsx_mip_plan(&p, 0x86, 8, 8, 99, 0, 0xffffffc8u, &bytes));
    CHECK(p.count == 4 && p.bytes == 56);
    CHECK(p.offsets[1] == 512 && p.offsets[2] == 1024 && p.offsets[3] == 1536);
    CHECK(bytes == 1792);
    u8 original[56] = {0}, changed[56] = {0}, row[256] = {0};
    changed[55] = 17;
    CHECK(!memcmp(original, changed, p.levels[0].tl.face_bytes));
    CHECK(memcmp(original, changed, p.bytes));
    rsx_texture_decode(row, 256, changed + p.levels[3].offset, 1, 1, &p.levels[3].tl, 0);
    CHECK(row[7] == 17);
    bytes = 512;
    CHECK(!rsx_mip_plan(&p, 0x86, 8, 8, 4, 0, 0xffffffc9u, &bytes));
    bytes = 1024;
    CHECK(rsx_mip_plan(&p, 0x85, 8, 4, 4, 0, 0, &bytes));
    CHECK(p.count == 4 && p.bytes == 172 && p.levels[2].offset == 160);
    CHECK(p.levels[3].w == 1 && p.levels[3].h == 1);
    CHECK(p.offsets[1] == 1024 && p.offsets[2] == 1536 && p.offsets[3] == 2048);
    CHECK(bytes == 2304);
    /* The D8 channel is padding at every level, even if it is zero. */
    bytes = 512;
    CHECK(rsx_mip_plan(&p, 0x9E, 2, 2, 2, 0, 0, &bytes));
    CHECK(p.count == 2 && p.bytes == 20 && p.levels[1].offset == 16);
    u8 pixels[20] = {0};
    pixels[17] = 12; pixels[18] = 34; pixels[19] = 56;
    rsx_texture_decode(row, 256, pixels + p.levels[1].offset, 1, 1, &p.levels[1].tl, 0);
    CHECK(row[0] == 12 && row[1] == 34 && row[2] == 56 && row[3] == 255);
    puts("Packed mip footprints, tail coverage, decode and guest limits passed");
    return 0;
}
