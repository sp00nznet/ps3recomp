/*
 * D3D12 live-draw test: surfaces over the same guest rows share their pixels.
 *
 * Twisted Metal's two-player menu draws each player's view through an address
 * or a clip of its own inside one 1280x704 picture, then the menu over all of
 * it, and scales that to the screen. Each of them is a resource of its own
 * here: the menu came out over an old picture, and the screen showed one view
 * stretched.
 * Build and run: see live_draw_test_harness.h.
 */
#include "live_draw_test_harness.h"

#define T "test_live_draw_nested_surfaces"

#define VTX     0x00000000u    /* main memory */
#define FP_TEX  0x00001000u
#define PITCH   64u
#define WHOLE   0x00000000u    /* local memory, 16x16 */
#define PART    (WHOLE + 8u * PITCH + 8u * 4u)   /* its lower right 8x8 */
#define OTHER   0x00010000u
#define SCREEN  0x00020000u
#define ZETA    0x00100000u
#define RED     0xFFFF0000u
#define BLACK   0xFF000000u

static void target(u32 offset, u32 w, u32 h)
{
    ldh_surface(0x8u | (2u << 5) | (1u << 8), offset, PITCH, ZETA, PITCH, w, h);
}

static void clear(u32 argb, u32 x, u32 y, u32 w, u32 h)
{
    ldh_m(NV4097_SET_SCISSOR_HORIZONTAL, (w << 16) | x);
    ldh_m(NV4097_SET_SCISSOR_VERTICAL,   (h << 16) | y);
    ldh_m(NV4097_SET_COLOR_CLEAR_VALUE, argb);
    ldh_m(NV4097_CLEAR_SURFACE, 0xF0u);
}

/* Which quarters of the n x n surface at `offset` are red. */
static void quarters(u32 offset, u32 n, const char* name, int a, int b, int c, int d)
{
    static uint8_t rgb[16 * 16 * 3];
    const int want[4] = { a, b, c, d };
    u32 w = 0, h = 0, wrong = 0;
    if (ldh_read_rgb(offset, "nested.ppm", rgb, 16, 16, &w, &h) != 0 || w != n || h != n) {
        ldh_check(name, 0);
        return;
    }
    for (u32 i = 0; i < n * n; i++)
        wrong += (rgb[i * 3] > 200) != want[(i / n / (n / 2u)) * 2u + (i % n) / (n / 2u)];
    printf("[" T "] %s: %u of %u pixels wrong\n", name, wrong, n * n);
    ldh_check(name, wrong == 0);
}

int main(void)
{
    if (ldh_init(T) != 0) return 2;
    rsx_test_fp_tex_r0_tc0(ldh_main + FP_TEX, 0);
    ldh_setup_quad(VTX, 1, 1, 0, 0);

    target(WHOLE, 16, 16); clear(RED, 0, 0, 16, 16);
    target(PART, 8, 8);    clear(BLACK, 0, 0, 8, 8);
    target(WHOLE, 16, 16); clear(BLACK, 0, 0, 8, 8);
    quarters(WHOLE, 16, "a view at an address inside a surface is part of it", 0, 1, 1, 0);

    clear(RED, 0, 0, 16, 16);
    target(PART, 8, 8);    clear(BLACK, 0, 0, 4, 8);
    quarters(PART, 8, "and starts with what was there", 0, 1, 0, 1);

    target(WHOLE, 16, 16); clear(RED, 0, 0, 16, 16);
    target(WHOLE, 8, 8);   clear(BLACK, 0, 0, 8, 8);
    target(OTHER, 16, 16);
    ldh_texture0(WHOLE, 0xA5u, 16, 16, PITCH);
    ldh_draw(FP_TEX, 0x40u, 0, 0, 0x207u);
    quarters(OTHER, 16, "a texture over the surface has what a smaller clip drew", 0, 1, 1, 1);

    target(PART, 8, 8);    clear(BLACK, 0, 0, 8, 8);
    target(WHOLE, 8, 8);   clear(BLACK, 0, 0, 8, 4);
    rsx_live_draw_set_display_buffer(0, 0, SCREEN, PITCH, 16, 16);
    ldh_check("the copy to the screen is recorded",
              rsx_live_draw_resolve_blit(0, WHOLE, PITCH, 1u << 20, 1u << 20,
                                         0, SCREEN, PITCH, 0, 0, 16, 16) == 1);
    quarters(SCREEN, 16, "and shows the whole with both views", 0, 1, 1, 0);

    /* A transfer from main memory into the view. */
    target(WHOLE, 16, 16); clear(BLACK, 0, 0, 16, 16);
    for (u32 i = 0; i < 64u; i++)
        memcpy(ldh_local + PART + (i / 8u) * PITCH + (i % 8u) * 4u, "\xFF\xFF\0\0", 4);
    rsx_live_draw_guest_wrote(0, PART, PITCH, 8, 8, 1);
    clear(BLACK, 0, 0, 8, 8);
    quarters(WHOLE, 16, "a transfer into the view reaches the surface", 0, 0, 0, 1);
    target(PART, 8, 8);    clear(BLACK, 0, 0, 4, 8);
    quarters(PART, 8, "and older pixels do not come back over it", 0, 1, 0, 1);
    return ldh_done(T);
}
