/*
 * D3D12 live-draw test: texture forms beyond the plain 2-D 8-bit one.
 *
 *   A. a 1-D Y16_X16_FLOAT texture is sampled, and its values past 1.0 reach
 *      the program: first half 2.0 (A and G), second 3.0 (R and B), divided by
 *      four in the program. Refused, it reads white; cut to 1.0, the same.
 *   B. SET_TEXTURE_ADDRESS's gamma bits make sRGB texels linear;
 *   C. SET_SHADER_PACKER encodes the colour output as sRGB;
 *   D. a swizzled 3-D texture gives each texel from its own slice, and one
 *      outside guest memory reads zero. Refused, it was white.
 * Build and run: see live_draw_test_harness.h.
 */
#include "live_draw_test_harness.h"

#define T "test_live_draw_texture_forms"

#define SURF_E  0x00004000u   /* local: 16x16 A8R8G8B8, the result */
#define ZETA    0x00100000u
#define TEX_1D  0x00200000u   /* local: 16x1 Y16_X16_FLOAT */
#define TEX_2D  0x00201000u   /* local: 4x4 A8R8G8B8, all 0x80 */
#define TEX_3D  0x00202000u   /* local: 4x4x4 A8R8G8B8, swizzled */
#define VTX     0x00000000u   /* main memory */
#define FP_QRT  0x00001000u   /* TEX r0, TC0, unit 0 ; MOV r0, r0 / 4 */
#define FP_TX   0x00001100u   /* TEX r0, TC0, unit 0 */
#define FP_TXH  0x00001200u   /* TEX h0, TC0, unit 0: a 16-bit export */
#define HALF    (1u << 7)
#define LINEAR  0x20u
#define PACKER  0x1FECu       /* SET_SHADER_PACKER */

static uint8_t rgb[16 * 16 * 3];

static void draw_expect(const char* what, u32 fp, u32 ctrl, int r, int g, int b)
{
    u32 w = 0, h = 0;
    char name[128];
    int good = 0;
    ldh_draw(fp, ctrl, 0, 0, 0x207u);
    if (ldh_read_rgb(SURF_E, "texture_forms_e.ppm", rgb, 16, 16, &w, &h) == 0 && w == 16 && h == 16)
        for (u32 i = 0; i < 256; i++) {
            const uint8_t* p = rgb + i * 3;
            good += abs(p[0] - r) <= 2 && abs(p[1] - g) <= 2 && abs(p[2] - b) <= 2;
        }
    snprintf(name, sizeof name, "%s: want %d %d %d, got %d %d %d (%d of 256 pixels)",
             what, r, g, b, rgb[0], rgb[1], rgb[2], good);
    ldh_check(name, good == 256);
}

int main(void)
{
    if (ldh_init(T) != 0) return 2;
    const u32 tex = RSX_TEST_FP_OPC(RSX_TEST_FP_OP_TEX) | RSX_TEST_FP_MASK_XYZW | RSX_TEST_FP_INSRC_TC0;
    const u32 from_tc0 = RSX_TEST_FP_SRC_INPUT | RSX_TEST_FP_SWZ_IDENT;
    rsx_test_fp_instr(ldh_main + FP_QRT, tex, from_tc0);
    rsx_test_fp_instr(ldh_main + FP_QRT + 16,
                      RSX_TEST_FP_OPC(RSX_TEST_FP_OP_MOV) | RSX_TEST_FP_MASK_XYZW | RSX_TEST_FP_END,
                      RSX_TEST_FP_SWZ_IDENT);                       /* src0 = r0 */
    rsx_test_fp_put_word(ldh_main + FP_QRT + 16 + 8, 6u << 28);     /* result scale: / 4 */
    rsx_test_fp_tex_r0_tc0(ldh_main + FP_TX, 0);
    rsx_test_fp_instr(ldh_main + FP_TXH, tex | HALF | RSX_TEST_FP_END, from_tc0);
    for (u32 i = 0; i < 16; i++) {                                  /* big-endian halves 2.0, 3.0 */
        static const uint8_t texel[4] = { 0x40, 0x00, 0x42, 0x00 };
        memcpy(ldh_local + TEX_1D + i * 4, texel, 4);
    }
    memset(ldh_local + TEX_2D, 0x80, 64);
    ldh_setup_quad(VTX, 1, 1, 0, 0);
    ldh_surface(0x8u | (0x2u << 5) | (0x1u << 8), SURF_E, 64, ZETA, 64, 16, 16);
    ldh_m(NV4097_SET_COLOR_MASK, 0x01010101u);

    ldh_texture0(TEX_1D, 0x9Fu | LINEAR, 16, 1, 64);
    ldh_m(NV4097_SET_TEXTURE_FORMAT, 1u | (1u << 4) | ((0x9Fu | LINEAR) << 8) | (1u << 16));
    draw_expect("1-D half-float table", FP_QRT, 0x40u, 191, 128, 191);

    ldh_texture0(TEX_2D, 0x85u | LINEAR, 4, 4, 16);
    draw_expect("no gamma", FP_TX, 0x40u, 128, 128, 128);
    ldh_m(NV4097_SET_TEXTURE_ADDRESS, 3u | (3u << 8) | (3u << 16) | (7u << 20));
    draw_expect("texture gamma", FP_TX, 0x40u, 55, 55, 55);
    ldh_m(NV4097_SET_TEXTURE_ADDRESS, 3u | (3u << 8) | (3u << 16));
    ldh_m(PACKER, 1u);
    draw_expect("sRGB output", FP_TXH, 0u, 188, 188, 188);
    ldh_m(PACKER, 0u);

    for (u32 z = 0; z < 4; z++) for (u32 y = 0; y < 4; y++) for (u32 x = 0; x < 4; x++) {
        /* x, y and z bits interleaved, x first */
        const u32 at = (x & 1u) | (y & 1u) << 1 | (z & 1u) << 2 | (x >> 1) << 3 | (y >> 1) << 4 | (z >> 1) << 5;
        const uint8_t texel[4] = { 255, (uint8_t)(x * 60u), (uint8_t)(y * 60u), (uint8_t)(z * 60u) };
        memcpy(ldh_local + TEX_3D + at * 4u, texel, 4);
    }
    ldh_setup_quad(VTX, 1, 1, 1, 0);                                /* slice 3 on the left, 0 on the right */
    ldh_texture0(TEX_3D, 0x85u, 4, 4, 0);
    ldh_m(NV4097_SET_TEXTURE_FORMAT, 1u | (3u << 4) | (0x85u << 8) | (1u << 16));
    ldh_m(NV4097_SET_TEXTURE_CONTROL3, 4u << 20);
    ldh_draw(FP_TX, 0x40u, 0, 0, 0x207u);
    u32 w = 0, h = 0, good = 0;
    if (ldh_read_rgb(SURF_E, "texture_forms_e.ppm", rgb, 16, 16, &w, &h) == 0 && w == 16 && h == 16)
        for (u32 i = 0; i < 256; i++) {
            const u32 x = i % 16u / 4u, y = i / 64u;
            good += rgb[i * 3] == x * 60u && rgb[i * 3 + 1] == y * 60u && rgb[i * 3 + 2] == (3u - x) * 60u;
        }
    char name[96];
    snprintf(name, sizeof name, "3-D texture: %u of 256 pixels from their own texel", good);
    ldh_check(name, good == 256);
    ldh_m(NV4097_SET_TEXTURE_OFFSET, LDH_LOCAL_SIZE);
    draw_expect("3-D texture outside guest memory", FP_TX, 0x40u, 0, 0, 0);
    return ldh_done(T);
}
