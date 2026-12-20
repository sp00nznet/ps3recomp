#include <stdio.h>
#include <string.h>
#include <stdint.h>
typedef uint32_t u32;
#define VP_TEX_SLOTS 256
typedef struct {
    u32 key, w, h, fmt, requested_mips, pitch;
    int cube, used;
    const void* res;
} VPTexSlot;
#include "../rsx_d3d12_frame_textures.h"

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "failed: %s\n", #e); return 1; } } while (0)
static FrameTextures frame;
static VPTexSlot slots[VP_TEX_SLOTS];
static int find(VPTexSlot s)
{
    return frame_texture_find(&frame, slots, s.key, s.w, s.h, s.fmt, s.cube, s.requested_mips, s.pitch);
}

int main(void)
{
    /* A maximally colliding bucket, including repeated bindings and
     * different views of the same address. */
    for (unsigned i = 0; i < VP_TEX_SLOTS; ++i) {
        slots[i] = (VPTexSlot){0x10000, 16, 16, 0x85, 1, (i + 1) * 128, 0, 0, &slots[i]};
        CHECK(find(slots[i]) == -1);
        frame_texture_pin(&frame, slots, i);
        frame_texture_pin(&frame, slots, i);
        CHECK(frame.count == i + 1);
    }
    for (unsigned i = 0; i < VP_TEX_SLOTS; ++i)
        CHECK(find(slots[i]) == (int)i);
#define MISS(field) do { VPTexSlot v = slots[0]; ++v.field; CHECK(find(v) < 0); } while (0)
    MISS(key); MISS(w); MISS(h); MISS(fmt); MISS(cube); MISS(requested_mips); MISS(pitch);
    memset(&frame, 0, sizeof frame);
    for (unsigned i = 0; i < VP_TEX_SLOTS; ++i) {
        slots[i].used = 0;
        CHECK(find(slots[i]) == -1);
    }
    slots[255].key = 0xfffe0000;
    frame_texture_pin(&frame, slots, 255);
    CHECK(frame.count == 1 && find(slots[255]) == 255);
    puts("Frame texture collisions, full table, all key fields and reset passed");
    return 0;
}
