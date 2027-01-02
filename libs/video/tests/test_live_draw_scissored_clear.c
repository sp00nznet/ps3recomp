/*
 * D3D12 live-draw test: CLEAR_SURFACE writes only what the scissor lets
 * through.
 *
 * Twisted Metal's split screen puts two 1024x352 views into the corners of a
 * 1280x704 target and blanks the two corners left over, each under its own
 * scissor. Cleared whole, both views were black.
 * Build and run: see live_draw_test_harness.h.
 */
#include "live_draw_test_harness.h"

#define T "test_live_draw_scissored_clear"

#define VTX     0x00000000u    /* main memory */
#define FP_COL  0x00001000u
#define SURF    0x00000000u    /* local memory */
#define ZETA    0x00100000u
#define RED     0xFFFF0000u
#define BLACK   0xFF000000u
#define FAR_Z   0xFFFFFF00u
#define NEAR_Z  0x00000100u
#define COLOR   0xF0u
#define ZS      0x03u

static void clear(u32 mask, u32 argb, u32 zs, u32 x, u32 y, u32 w, u32 h)
{
    ldh_m(NV4097_SET_SCISSOR_HORIZONTAL, (w << 16) | x);
    ldh_m(NV4097_SET_SCISSOR_VERTICAL,   (h << 16) | y);
    ldh_m(NV4097_SET_COLOR_CLEAR_VALUE, argb);
    ldh_m(NV4097_SET_ZSTENCIL_CLEAR_VALUE, zs);
    ldh_m(NV4097_CLEAR_SURFACE, mask);
}

/* `lit[row][column]`: which 8x8 quarters are not black. */
static void quarters(const char* name, int a, int b, int c, int d)
{
    static uint8_t rgb[16 * 16 * 3];
    const int want[4] = { a, b, c, d };
    u32 w = 0, h = 0, wrong = 0;
    if (ldh_read_rgb(SURF, "scissored_clear.ppm", rgb, 16, 16, &w, &h) != 0 || w != 16 || h != 16) {
        ldh_check(name, 0);
        return;
    }
    for (u32 i = 0; i < 16u * 16u; i++)
        wrong += (rgb[i * 3] > 200) != want[(i / 16u / 8u) * 2u + (i % 16u) / 8u];
    printf("[" T "] %s: %u of 256 pixels wrong\n", name, wrong);
    ldh_check(name, wrong == 0);
}

int main(void)
{
    if (ldh_init(T) != 0) return 2;
    rsx_test_fp_mov_r0_col0(ldh_main + FP_COL, RSX_TEST_FP_SWZ_IDENT);
    ldh_setup_quad(VTX, 1, 1, 0, 0);
    ldh_surface(0x8u | (2u << 5) | (1u << 8), SURF, 64, ZETA, 64, 16, 16);

    clear(COLOR, RED, 0, 0, 0, 16, 16);
    clear(COLOR, BLACK, 0, 8, 0, 8, 8);
    clear(COLOR, BLACK, 0, 0, 8, 8, 8);
    quarters("two corners blanked, the other two kept", 1, 0, 0, 1);

    clear(COLOR, RED, 0, 0, 0, 4096, 4096);
    quarters("a scissor beyond the target clears all of it", 1, 1, 1, 1);
    clear(COLOR | ZS, BLACK, NEAR_Z, 4, 4, 0, 8);
    quarters("an empty scissor clears nothing", 1, 1, 1, 1);

    /* The quad lies at depth 0.5: hidden where the depth was cleared to near. */
    clear(COLOR | ZS, BLACK, FAR_Z, 0, 0, 16, 16);
    clear(ZS, BLACK, NEAR_Z, 8, 0, 8, 16);
    ldh_m(NV4097_SET_SCISSOR_HORIZONTAL, 16u << 16);
    ldh_m(NV4097_SET_SCISSOR_VERTICAL,   16u << 16);
    ldh_draw(FP_COL, 0x40u, 1, 1, 0x201u);               /* LESS */
    quarters("depth cleared on the right half only", 1, 0, 1, 0);
    return ldh_done(T);
}
