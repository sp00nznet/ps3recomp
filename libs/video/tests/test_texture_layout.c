/*
 * ps3recomp - self-contained tests for RSX texture layout
 *
 * Build and run directly, no framework:
 *   cc -I include -I libs/video -o /tmp/t libs/video/tests/test_texture_layout.c \
 *      libs/video/rsx_texture_layout.c && /tmp/t
 *
 * The expectations are the behaviour rsx_d3d12_backend.c's uploader had before
 * the layout maths moved out of it, so this is a regression net for the
 * extraction as much as a unit test.
 */
#include "rsx_texture_layout.h"

#include <stdio.h>
#include <string.h>

static int g_fail = 0;

#define CHECK(cond)                                                        \
    do { if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
                        g_fail++; } } while (0)

#define CHECK_EQ(got, want)                                                \
    do { unsigned long long _g = (unsigned long long)(got),                \
                            _w = (unsigned long long)(want);               \
         if (_g != _w) { printf("FAIL %s:%d  %s = %llu, want %llu\n",      \
                                __FILE__, __LINE__, #got, _g, _w);         \
                         g_fail++; } } while (0)

/* NV4097 texture format bytes. 0x20 is the LN (linear) flag. */
#define FMT_B8       0x81u
#define FMT_A1R5G5B5 0x82u
#define FMT_A4R4G4B4 0x83u
#define FMT_R5G6B5   0x84u
#define FMT_A8R8G8B8 0x85u
#define FMT_DXT1     0x86u
#define FMT_DXT23    0x87u
#define FMT_DXT45    0x88u
#define FMT_G8B8     0x8Bu
#define FMT_HILO8    0x8Cu
#define FMT_HILO_S8  0x8Du
#define FMT_DEPTH24  0x90u
#define FMT_DEPTH16  0x92u
#define FMT_X16      0x94u
#define FMT_Y16X16   0x95u
#define FMT_R5G5B5A1 0x97u
#define FMT_W16F     0x9Au
#define FMT_W32F     0x9Bu
#define FMT_X32F     0x9Cu
#define FMT_D1R5G5B5 0x9Du
#define FMT_D8R8G8B8 0x9Eu
#define FMT_Y16X16F  0x9Fu
#define FMT_LN       0x20u

static void test_argb(void)
{
    rsx_tex_layout L;
    /* Swizzled UI art: no LN bit, power-of-two dims. */
    rsx_texture_layout(FMT_A8R8G8B8, 256, 256, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8B8A8);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK(!L.compressed);
    CHECK(L.swizzled);
    CHECK_EQ(L.row_bytes, 256u * 4u);
    CHECK_EQ(L.rows, 256);
    CHECK_EQ(L.face_bytes, 256u * 256u * 4u);

    /* The LN bit turns swizzling off and changes nothing else. */
    rsx_texture_layout(FMT_A8R8G8B8 | FMT_LN, 256, 256, &L);
    CHECK(!L.swizzled);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8B8A8);
    CHECK_EQ(L.face_bytes, 256u * 256u * 4u);

    /* Non-power-of-two cannot be swizzled even with the LN bit clear -- the
     * hardware only swizzles POT, and treating NPOT as swizzled would read
     * the image apart. */
    rsx_texture_layout(FMT_A8R8G8B8, 100, 100, &L);
    CHECK(!L.swizzled);
    CHECK_EQ(L.row_bytes, 400);

    /* One POT axis is not enough. */
    rsx_texture_layout(FMT_A8R8G8B8, 256, 100, &L);
    CHECK(!L.swizzled);
}

static void test_g8b8(void)
{
    rsx_tex_layout L;
    /* The 1024x2048 font atlas: two bytes per texel, linear. */
    rsx_texture_layout(FMT_G8B8 | FMT_LN, 1024, 2048, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8);
    CHECK_EQ(L.bytes_per_texel, 2);
    CHECK(!L.compressed);
    CHECK(!L.swizzled);
    CHECK_EQ(L.row_bytes, 2048);
    CHECK_EQ(L.rows, 2048);
    CHECK_EQ(L.face_bytes, 1024u * 2048u * 2u);
}

static void test_compressed(void)
{
    rsx_tex_layout L;
    /* DXT1: 8-byte blocks, one block row per 4 texel rows. */
    rsx_texture_layout(FMT_DXT1, 512, 512, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_BC1);
    CHECK(L.compressed);
    CHECK_EQ(L.block_bytes, 8);
    CHECK_EQ(L.bytes_per_texel, 0);
    CHECK_EQ(L.row_bytes, (512u / 4u) * 8u);
    CHECK_EQ(L.rows, 512u / 4u);
    CHECK_EQ(L.face_bytes, (512u / 4u) * 8u * (512u / 4u));

    /* Compressed data is NEVER swizzled, LN bit clear or not. */
    CHECK(!L.swizzled);

    rsx_texture_layout(FMT_DXT23, 512, 512, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_BC2);
    CHECK_EQ(L.block_bytes, 16);
    CHECK_EQ(L.row_bytes, (512u / 4u) * 16u);

    rsx_texture_layout(FMT_DXT45, 64, 32, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_BC3);
    CHECK_EQ(L.block_bytes, 16);
    CHECK_EQ(L.rows, 8);

    /* Dimensions that are not a multiple of 4 round UP to whole blocks;
     * rounding down would truncate the last row and column. */
    rsx_texture_layout(FMT_DXT1, 10, 10, &L);
    CHECK_EQ(L.row_bytes, 3u * 8u);
    CHECK_EQ(L.rows, 3);
}

static void test_unknown_format_degrades(void)
{
    rsx_tex_layout L;
    /* Anything unrecognised falls back to one byte per texel rather than
     * guessing wider and reading past the end of guest memory. B8 lands there
     * too, and means it. */
    rsx_texture_layout(0x8Fu /* R6G5B5, not classified */, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8);
    CHECK_EQ(L.bytes_per_texel, 1);
    CHECK(!L.compressed);
    CHECK_EQ(L.face_bytes, 64u * 64u);

    rsx_texture_layout(FMT_B8, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8);
    CHECK_EQ(L.bytes_per_texel, 1);
    CHECK_EQ(L.dst_bytes_per_texel, 1);
    CHECK_EQ(L.face_bytes, 64u * 64u);
}

/* --- the formats added for the Metal backend ---------------------------- */

/* Source and destination row sizes are tracked separately because a packed
 * 16-bit texel is two bytes in guest memory and four after the decode. */
static void test_packed16_rows(void)
{
    rsx_tex_layout L;
    const u32 packed[] = { FMT_A1R5G5B5, FMT_A4R4G4B4, FMT_R5G6B5,
                           FMT_R5G5B5A1, FMT_D1R5G5B5 };
    for (unsigned i = 0; i < sizeof packed / sizeof packed[0]; i++) {
        rsx_texture_layout(packed[i] | FMT_LN, 64, 32, &L);
        CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8B8A8);
        CHECK_EQ(L.bytes_per_texel, 2);
        CHECK_EQ(L.dst_bytes_per_texel, 4);
        CHECK_EQ(L.row_bytes, 64u * 2u);
        CHECK_EQ(L.dst_row_bytes, 64u * 4u);
        CHECK_EQ(L.rows, 32);
        CHECK_EQ(L.face_bytes, 64u * 32u * 2u);   /* the SOURCE span */
        CHECK(!L.compressed);
    }
}

/* Each packed format's field order, decoded from one texel. The half-word is
 * big-endian, so the high bits of the first byte are the format's leading
 * field. */
static void decode_one(u32 fmt, const u8* src, u8 out[4])
{
    rsx_tex_layout L;
    rsx_texture_layout(fmt | FMT_LN, 1, 1, &L);
    rsx_texture_decode(out, 4, src, 1, 1, &L, 0);
}

static void test_packed16_texels(void)
{
    u8 d[4];

    /* A1R5G5B5 0xFC1F = 1 11111 00000 11111: opaque magenta. */
    { const u8 s[2] = { 0xFC, 0x1F };
      decode_one(FMT_A1R5G5B5, s, d);
      CHECK_EQ(d[0], 255); CHECK_EQ(d[1], 0); CHECK_EQ(d[2], 255); CHECK_EQ(d[3], 255); }
    /* The top bit is the alpha, and clearing it must clear the alpha only. */
    { const u8 s[2] = { 0x7C, 0x1F };
      decode_one(FMT_A1R5G5B5, s, d);
      CHECK_EQ(d[0], 255); CHECK_EQ(d[2], 255); CHECK_EQ(d[3], 0); }
    /* D1R5G5B5 is the same bits with no alpha channel: the top bit is a
     * don't-care and the texel is opaque either way. */
    { const u8 s[2] = { 0x7C, 0x1F };
      decode_one(FMT_D1R5G5B5, s, d);
      CHECK_EQ(d[0], 255); CHECK_EQ(d[2], 255); CHECK_EQ(d[3], 255); }

    /* A4R4G4B4 0x8F00 = A 8, R F, G 0, B 0. */
    { const u8 s[2] = { 0x8F, 0x00 };
      decode_one(FMT_A4R4G4B4, s, d);
      CHECK_EQ(d[0], 0xFF); CHECK_EQ(d[1], 0); CHECK_EQ(d[2], 0);
      CHECK_EQ(d[3], 0x88); }

    /* R5G6B5 0x07E0 = R 0, G 63, B 0: pure green, opaque. */
    { const u8 s[2] = { 0x07, 0xE0 };
      decode_one(FMT_R5G6B5, s, d);
      CHECK_EQ(d[0], 0); CHECK_EQ(d[1], 255); CHECK_EQ(d[2], 0);
      CHECK_EQ(d[3], 255); }

    /* R5G5B5A1 0xF801 = R 31, G 0, B 0, A 1. Alpha is the LOW bit here, which
     * is the whole difference from A1R5G5B5: reading it as A1R5G5B5 would
     * give a transparent blue-ish texel instead of an opaque red one. */
    { const u8 s[2] = { 0xF8, 0x01 };
      decode_one(FMT_R5G5B5A1, s, d);
      CHECK_EQ(d[0], 255); CHECK_EQ(d[1], 0); CHECK_EQ(d[2], 0);
      CHECK_EQ(d[3], 255); }
}

/* D8R8G8B8 is A8R8G8B8 with no alpha channel: the byte is still there, and
 * whatever it holds must not modulate a draw. */
static void test_x8r8g8b8(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_D8R8G8B8 | FMT_LN, 8, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8B8A8);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK_EQ(L.dst_bytes_per_texel, 4);
    CHECK_EQ(L.row_bytes, 32);
    CHECK_EQ(L.dst_row_bytes, 32);

    const u8 s[4] = { 0x00, 0x12, 0x34, 0x56 };   /* X, R, G, B */
    u8 d[4];
    decode_one(FMT_D8R8G8B8, s, d);
    CHECK_EQ(d[0], 0x12); CHECK_EQ(d[1], 0x34); CHECK_EQ(d[2], 0x56);
    CHECK_EQ(d[3], 255);
}

/* Depth sampled as colour: one red channel each. */
static void test_depth(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_DEPTH16 | FMT_LN, 16, 4, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16);
    CHECK_EQ(L.bytes_per_texel, 2);
    CHECK_EQ(L.row_bytes, 32);
    CHECK_EQ(L.dst_row_bytes, 32);

    /* Big-endian 0x1234 becomes a little-endian 16-bit unorm. */
    { const u8 s[2] = { 0x12, 0x34 };
      u8 d[2]; rsx_texture_layout(FMT_DEPTH16 | FMT_LN, 1, 1, &L);
      rsx_texture_decode(d, 2, s, 1, 1, &L, 0);
      CHECK_EQ(d[0], 0x34); CHECK_EQ(d[1], 0x12); }

    /* DEPTH24_D8 has no host 24-bit format, so its integer depth is
     * normalised into a float; the low byte is stencil and is dropped. */
    rsx_texture_layout(FMT_DEPTH24 | FMT_LN, 16, 4, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R32F);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK_EQ(L.dst_row_bytes, 64);
    { const u8 s[4] = { 0xFF, 0xFF, 0xFF, 0x7B };   /* depth all ones */
      float f = 0.0f;
      rsx_texture_layout(FMT_DEPTH24 | FMT_LN, 1, 1, &L);
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0);
      CHECK(f == 1.0f); }
    { const u8 s[4] = { 0x00, 0x00, 0x00, 0xFF };   /* depth zero, stencil set */
      float f = 1.0f;
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0);
      CHECK(f == 0.0f); }
}

/* X16 / Y16_X16 keep their bits; only the guest's big-endian component order
 * changes. */
static void test_x16_y16x16(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_X16 | FMT_LN, 32, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16);
    CHECK_EQ(L.row_bytes, 64);
    CHECK_EQ(L.dst_row_bytes, 64);

    rsx_texture_layout(FMT_Y16X16 | FMT_LN, 32, 8, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16G16);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK_EQ(L.row_bytes, 128);
    CHECK_EQ(L.dst_row_bytes, 128);

    /* X first in memory, then Y: each half-word byte-swapped in place, and
     * the two NOT exchanged with each other. */
    { const u8 s[4] = { 0x11, 0x22, 0x33, 0x44 };
      u8 d[4];
      rsx_texture_layout(FMT_Y16X16 | FMT_LN, 1, 1, &L);
      rsx_texture_decode(d, 4, s, 1, 1, &L, 0);
      CHECK_EQ(d[0], 0x22); CHECK_EQ(d[1], 0x11);
      CHECK_EQ(d[2], 0x44); CHECK_EQ(d[3], 0x33); }
}

/* The float render-target formats reach the host bit for bit, byte-swapped. */
static void test_float_formats(void)
{
    rsx_tex_layout L;

    rsx_texture_layout(FMT_Y16X16F | FMT_LN, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16G16F);
    CHECK_EQ(L.bytes_per_texel, 4);
    CHECK_EQ(L.row_bytes, 64u * 4u);
    CHECK_EQ(L.dst_row_bytes, 64u * 4u);

    rsx_texture_layout(FMT_W16F | FMT_LN, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R16G16B16A16F);
    CHECK_EQ(L.bytes_per_texel, 8);
    CHECK_EQ(L.row_bytes, 64u * 8u);

    rsx_texture_layout(FMT_X32F | FMT_LN, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R32F);
    CHECK_EQ(L.bytes_per_texel, 4);

    rsx_texture_layout(FMT_W32F | FMT_LN, 64, 64, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R32G32B32A32F);
    CHECK_EQ(L.bytes_per_texel, 16);
    CHECK_EQ(L.row_bytes, 64u * 16u);

    /* Half-float 1.0 is 0x3C00, stored high byte first. */
    { const u8 s[8] = { 0x3C,0x00, 0x00,0x00, 0xBC,0x00, 0x3C,0x00 };
      u8 d[8];
      rsx_texture_layout(FMT_W16F | FMT_LN, 1, 1, &L);
      rsx_texture_decode(d, 8, s, 1, 1, &L, 0);
      CHECK_EQ(d[0], 0x00); CHECK_EQ(d[1], 0x3C);   /* X = 1.0  */
      CHECK_EQ(d[4], 0x00); CHECK_EQ(d[5], 0xBC);   /* Z = -1.0 */ }

    /* float 1.0 is 0x3F800000. */
    { const u8 s[4] = { 0x3F, 0x80, 0x00, 0x00 };
      float f = 0.0f;
      rsx_texture_layout(FMT_X32F | FMT_LN, 1, 1, &L);
      rsx_texture_decode(&f, 4, s, 1, 1, &L, 0);
      CHECK(f == 1.0f); }
}

/* HILO is a two-channel 8-bit normal-map pair, laid out like G8B8. */
static void test_hilo(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_HILO8 | FMT_LN, 128, 128, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8);
    CHECK_EQ(L.bytes_per_texel, 2);
    CHECK_EQ(L.row_bytes, 256);
    CHECK_EQ(L.dst_row_bytes, 256);

    rsx_texture_layout(FMT_HILO_S8 | FMT_LN, 128, 128, &L);
    CHECK_EQ(L.fmt, RSX_TEXFMT_R8G8);
    CHECK_EQ(L.dst_row_bytes, 256);

    const u8 s[2] = { 0x40, 0xC0 };
    u8 d[2];
    rsx_texture_layout(FMT_HILO8 | FMT_LN, 1, 1, &L);
    rsx_texture_decode(d, 2, s, 1, 1, &L, 0);
    CHECK_EQ(d[0], 0x40); CHECK_EQ(d[1], 0xC0);
}

/* SET_TEXTURE_CONTROL3's pitch spaces out a LINEAR image's rows. It cannot
 * describe a swizzled one, and a pitch narrower than a texel row is not a
 * pitch at all. */
static void test_control3_pitch(void)
{
    rsx_tex_layout L;
    rsx_texture_layout_pitched(FMT_A8R8G8B8 | FMT_LN, 16, 4, 128, &L);
    CHECK_EQ(L.row_bytes, 128);
    CHECK_EQ(L.dst_row_bytes, 64);
    CHECK_EQ(L.face_bytes, 128u * 4u);

    /* Swizzled: no pitch. */
    rsx_texture_layout_pitched(FMT_A8R8G8B8, 16, 4, 128, &L);
    CHECK(L.swizzled);
    CHECK_EQ(L.row_bytes, 64);

    /* Too narrow to hold a row: ignored. */
    rsx_texture_layout_pitched(FMT_A8R8G8B8 | FMT_LN, 16, 4, 32, &L);
    CHECK_EQ(L.row_bytes, 64);

    /* And the decode steps the source by the pitch, not by the row. */
    u8 src[2 * 128];
    memset(src, 0, sizeof src);
    src[0] = 0xAA; src[1] = 0xBB; src[2] = 0xCC; src[3] = 0xDD;   /* row 0 */
    src[128] = 0x11; src[129] = 0x22; src[130] = 0x33; src[131] = 0x44;
    rsx_texture_layout_pitched(FMT_A8R8G8B8 | FMT_LN, 1, 2, 128, &L);
    u8 dst[2 * 4];
    rsx_texture_decode(dst, 4, src, 1, 2, &L, 0);
    CHECK_EQ(dst[0], 0xBB); CHECK_EQ(dst[3], 0xAA);
    CHECK_EQ(dst[4], 0x22); CHECK_EQ(dst[7], 0x11);
}

/* The levels of a mip chain: a linear texture's all have level 0's pitch, a
 * swizzled one's are packed. Offsets as the SDK's dds2gtf -l writes them. */
static void test_mip_chain(void)
{
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    static const u32 linear[] = { 0, 512, 768, 896, 960 }, swizzled[] = { 0, 512, 640, 672, 680 },
                     dxt[] = { 0, 192, 288, 336, 384 };
    CHECK_EQ(rsx_texture_mip_chain(FMT_A8R8G8B8 | FMT_LN, 16, 8, 9, 64, lv), 5);
    for (u32 m = 0; m < 5; m++) { CHECK_EQ(lv[m].offset, linear[m]); CHECK_EQ(lv[m].tl.row_bytes, 64); }
    CHECK_EQ(lv[2].tl.dst_row_bytes, 16);
    CHECK_EQ(rsx_texture_cube_face_stride(FMT_A8R8G8B8 | FMT_LN, 16, 8, 5, 64), 1024);

    CHECK_EQ(rsx_texture_mip_chain(FMT_A8R8G8B8, 16, 8, 5, 64, lv), 5);
    for (u32 m = 0; m < 5; m++) CHECK_EQ(lv[m].offset, swizzled[m]);

    /* 24x16 DXT1: block rows, 48 bytes each. */
    CHECK_EQ(rsx_texture_mip_chain(FMT_DXT1 | FMT_LN, 24, 16, 5, 48, lv), 5);
    for (u32 m = 0; m < 5; m++) CHECK_EQ(lv[m].offset, dxt[m]);
    CHECK_EQ(lv[1].tl.dst_row_bytes, 24);

    /* A padded level decodes its own texels and not the padding. */
    u8 src[4 * 48], dst[4 * 24 + 1];
    for (u32 i = 0; i < sizeof src; i++) src[i] = (u8)(i % 48 < 24 ? i : 0xEE);
    memset(dst, 0xCC, sizeof dst);
    rsx_texture_decode(dst, 24, src, 12, 8, &lv[1].tl, 0);
    CHECK_EQ(dst[24], 48); CHECK_EQ(dst[47], 71); CHECK_EQ(dst[48], 0xCC);
}

static void test_swizzle_offset(void)
{
    /* 4x4 Morton order: x and y bits interleave, x first. */
    CHECK_EQ(rsx_swizzle_offset(0, 0, 2, 2), 0);
    CHECK_EQ(rsx_swizzle_offset(1, 0, 2, 2), 1);
    CHECK_EQ(rsx_swizzle_offset(0, 1, 2, 2), 2);
    CHECK_EQ(rsx_swizzle_offset(1, 1, 2, 2), 3);
    CHECK_EQ(rsx_swizzle_offset(2, 0, 2, 2), 4);
    CHECK_EQ(rsx_swizzle_offset(3, 3, 2, 2), 15);
    /* 3D: x, y, z bits interleave in that order; a flat volume degenerates
     * to the 2D order. */
    CHECK_EQ(rsx_swizzle_offset_3d(1, 0, 0, 1, 1, 1), 1);
    CHECK_EQ(rsx_swizzle_offset_3d(0, 1, 0, 1, 1, 1), 2);
    CHECK_EQ(rsx_swizzle_offset_3d(0, 0, 1, 1, 1, 1), 4);
    CHECK_EQ(rsx_swizzle_offset_3d(1, 1, 1, 1, 1, 1), 7);
    CHECK_EQ(rsx_swizzle_offset_3d(3, 3, 3, 2, 2, 2), 63);
    CHECK_EQ(rsx_swizzle_offset_3d(2, 0, 1, 2, 2, 2), 4 + 8);
    CHECK_EQ(rsx_swizzle_offset_3d(3, 3, 0, 2, 2, 0), rsx_swizzle_offset(3, 3, 2, 2));

    /* Every texel of a 4x4 image maps to a distinct offset in [0,16). */
    int seen[16] = {0};
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++) {
            u32 o = rsx_swizzle_offset(x, y, 2, 2);
            CHECK(o < 16);
            if (o < 16) { CHECK_EQ(seen[o], 0); seen[o] = 1; }
        }

    /* Non-square: once the short axis runs out, the long axis's remaining
     * bits are appended above the interleaved part. */
    CHECK_EQ(rsx_swizzle_offset(5, 1, 3, 1), 11);

    /* 8x2 covers [0,16) exactly once, same as the square case. */
    int seen2[16] = {0};
    for (u32 y = 0; y < 2; y++)
        for (u32 x = 0; x < 8; x++) {
            u32 o = rsx_swizzle_offset(x, y, 3, 1);
            CHECK(o < 16);
            if (o < 16) { CHECK_EQ(seen2[o], 0); seen2[o] = 1; }
        }
}

static void test_log2_ceil(void)
{
    CHECK_EQ(rsx_log2_ceil(1), 0);
    CHECK_EQ(rsx_log2_ceil(2), 1);
    CHECK_EQ(rsx_log2_ceil(3), 2);   /* ceil, not floor */
    CHECK_EQ(rsx_log2_ceil(4), 2);
    CHECK_EQ(rsx_log2_ceil(256), 8);
    CHECK_EQ(rsx_log2_ceil(1024), 10);
}

/* --- decode ------------------------------------------------------------- */

/* A8R8G8B8 source is A,R,G,B per texel; the host wants R,G,B,A. */
static void test_decode_argb_linear(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_A8R8G8B8 | FMT_LN, 2, 2, &L);
    CHECK(!L.swizzled);

    /* four texels, each A,R,G,B */
    const u8 src[16] = {
        0x11,0x22,0x33,0x44,   0x55,0x66,0x77,0x88,
        0x99,0xAA,0xBB,0xCC,   0xDD,0xEE,0xFF,0x01,
    };
    u8 dst[2 * 16];                    /* pitch deliberately > row_bytes */
    memset(dst, 0xA5, sizeof dst);
    rsx_texture_decode(dst, 16, src, 2, 2, &L, 0);

    /* row 0: R,G,B,A of each source texel */
    CHECK_EQ(dst[0], 0x22); CHECK_EQ(dst[1], 0x33);
    CHECK_EQ(dst[2], 0x44); CHECK_EQ(dst[3], 0x11);
    CHECK_EQ(dst[4], 0x66); CHECK_EQ(dst[5], 0x77);
    CHECK_EQ(dst[6], 0x88); CHECK_EQ(dst[7], 0x55);
    /* row 1 starts at the PITCH, not at row_bytes */
    CHECK_EQ(dst[16], 0xAA); CHECK_EQ(dst[19], 0x99);
    /* padding between row_bytes and pitch is left alone */
    CHECK_EQ(dst[8], 0xA5);

    /* TEX_RGBA: bytes are already R,G,B,A and pass straight through. */
    memset(dst, 0xA5, sizeof dst);
    rsx_texture_decode(dst, 16, src, 2, 2, &L, 1);
    CHECK_EQ(dst[0], 0x11); CHECK_EQ(dst[1], 0x22);
    CHECK_EQ(dst[2], 0x33); CHECK_EQ(dst[3], 0x44);
}

/* Linear 32-bit colour, and texels of whole 16- or 32-bit components, have
 * their own row paths; they must produce the same bytes as the per-texel
 * decode. A one-row swizzled image is stored in raster order and still takes
 * the per-texel path, so it is the reference, for every format there is. */
static void test_decode_linear_matches_texel_path(void)
{
    u8 src[64 * 16];
    for (u32 i = 0; i < sizeof src; i++) src[i] = (u8)(i * 37u + 11u);

    u32 wide = 0;
    for (u32 fmt = 0x81; fmt < 0xA0; fmt++)
        for (int as_rgba = 0; as_rgba < 2; as_rgba++) {
            rsx_tex_layout lin, swz;
            rsx_texture_layout(fmt | FMT_LN, 64, 1, &lin);
            rsx_texture_layout(fmt, 64, 1, &swz);
            if (lin.compressed || !swz.swizzled) continue;
            CHECK(!lin.swizzled);
            CHECK(lin.bytes_per_texel <= 16);
            wide |= 1u << lin.fmt;
            u8 a[64 * 16 + 8], b[64 * 16 + 8];
            memset(a, 0xA5, sizeof a);
            memset(b, 0xA5, sizeof b);
            rsx_texture_decode(a, sizeof a, src, 64, 1, &lin, as_rgba);
            rsx_texture_decode(b, sizeof b, src, 64, 1, &swz, as_rgba);
            CHECK(memcmp(a, b, sizeof a) == 0);
        }
    for (u32 f = RSX_TEXFMT_R16; f <= RSX_TEXFMT_R32G32B32A32F; f++) CHECK(wide >> f & 1u);
}

/* A swizzled image must come out in raster order. Build the source so that
 * texel (x,y) holds a known value AT ITS MORTON OFFSET, then check the decode
 * lays it back out row by row. */
static void test_decode_swizzled(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(0x81u, 4, 4, &L);          /* one byte per texel */
    CHECK_EQ(L.bytes_per_texel, 1);
    CHECK(L.swizzled);                            /* no LN bit, POT dims */

    u8 src[16];
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++)
            src[rsx_swizzle_offset(x, y, 2, 2)] = (u8)(y * 4 + x);

    u8 dst[4 * 8];
    memset(dst, 0xA5, sizeof dst);
    rsx_texture_decode(dst, 8, src, 4, 4, &L, 0);

    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++)
            CHECK_EQ(dst[y * 8 + x], y * 4 + x);

    /* Same bytes read as LINEAR must NOT come out in raster order -- otherwise
     * the swizzled path is not doing anything and the test proves nothing. */
    rsx_tex_layout Lin;
    rsx_texture_layout(0x81u | FMT_LN, 4, 4, &Lin);
    CHECK(!Lin.swizzled);
    u8 dst2[4 * 8];
    rsx_texture_decode(dst2, 8, src, 4, 4, &Lin, 0);
    int differs = 0;
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++)
            if (dst2[y * 8 + x] != dst[y * 8 + x]) differs = 1;
    CHECK(differs);
}

/* Two-byte texels deswizzle as a unit: both bytes move together. */
static void test_decode_g8b8_swizzled(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_G8B8, 4, 4, &L);
    CHECK_EQ(L.bytes_per_texel, 2);
    CHECK(L.swizzled);

    u8 src[32];
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++) {
            u32 o = rsx_swizzle_offset(x, y, 2, 2) * 2;
            src[o + 0] = (u8)(0x10 + y * 4 + x);
            src[o + 1] = (u8)(0x80 + y * 4 + x);
        }

    u8 dst[4 * 16];
    rsx_texture_decode(dst, 16, src, 4, 4, &L, 0);
    for (u32 y = 0; y < 4; y++)
        for (u32 x = 0; x < 4; x++) {
            CHECK_EQ(dst[y * 16 + x * 2 + 0], 0x10 + y * 4 + x);
            CHECK_EQ(dst[y * 16 + x * 2 + 1], 0x80 + y * 4 + x);
        }
}

/* Every size up to 128x128, square or not. The decoder steps the swizzled
 * offset along a row instead of interleaving each texel's bits; once the
 * shorter side's bits run out, the longer side's go on above them, and the
 * stepping has to carry across that. Each texel holds its raster index, two
 * bytes so that every index is distinct. */
static void test_decode_swizzled_sizes(void)
{
    static u8 src[128 * 128 * 2], dst[128 * 128 * 2];
    for (u32 l2w = 0; l2w <= 7; l2w++)
        for (u32 l2h = 0; l2h <= 7; l2h++) {
            const u32 w = 1u << l2w, h = 1u << l2h;
            rsx_tex_layout L;
            rsx_texture_layout(FMT_G8B8, w, h, &L);
            CHECK(L.swizzled);
            for (u32 y = 0; y < h; y++)
                for (u32 x = 0; x < w; x++) {
                    const u32 o = rsx_swizzle_offset(x, y, l2w, l2h) * 2, i = y * w + x;
                    src[o + 0] = (u8)(i >> 8);
                    src[o + 1] = (u8)i;
                }
            memset(dst, 0xA5, sizeof dst);
            rsx_texture_decode(dst, w * 2, src, w, h, &L, 0);
            u32 bad = 0;
            for (u32 i = 0; i < w * h; i++)
                if (dst[i * 2] != (u8)(i >> 8) || dst[i * 2 + 1] != (u8)i) bad++;
            if (bad) printf("  %ux%u: %u texels misplaced\n", w, h, bad);
            CHECK_EQ(bad, 0);
        }
}

/* Compressed payload is copied verbatim -- BC1/2/3 are bit-identical to
 * DXT1/23/45 -- with only the row stride changing. */
static void test_decode_compressed_is_verbatim(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_DXT1, 8, 8, &L);
    CHECK_EQ(L.row_bytes, 16);        /* 2 blocks of 8 bytes */
    CHECK_EQ(L.rows, 2);

    u8 src[32];
    for (u32 i = 0; i < sizeof src; i++) src[i] = (u8)(i * 7 + 1);

    u8 dst[2 * 24];
    memset(dst, 0xA5, sizeof dst);
    rsx_texture_decode(dst, 24, src, 8, 8, &L, 0);

    for (u32 y = 0; y < 2; y++)
        for (u32 b = 0; b < 16; b++)
            CHECK_EQ(dst[y * 24 + b], src[y * 16 + b]);
    CHECK_EQ(dst[16], 0xA5);          /* padding untouched */
}

/* Nothing should be written through a null or zero-sized request. */
static void test_decode_rejects_nonsense(void)
{
    rsx_tex_layout L;
    rsx_texture_layout(FMT_A8R8G8B8 | FMT_LN, 2, 2, &L);
    u8 dst[16];
    memset(dst, 0xA5, sizeof dst);
    const u8 src[16] = {0};
    rsx_texture_decode(NULL, 8, src, 2, 2, &L, 0);
    rsx_texture_decode(dst, 8, NULL, 2, 2, &L, 0);
    rsx_texture_decode(dst, 8, src, 0, 2, &L, 0);
    rsx_texture_decode(dst, 8, src, 2, 2, NULL, 0);
    for (u32 i = 0; i < sizeof dst; i++) CHECK_EQ(dst[i], 0xA5);
}

/* --- component remap (TEXTURE_CONTROL1 crossbar) ------------------------ */

/* out[] is in the crossbar's field order: A, R, G, B. */
#define A_ 0
#define R_ 1
#define G_ 2
#define B_ 3

/* The uploaded resource is always R,G,B,A at components 0..3, so the identity
 * mapping is R->0, G->1, B->2, A->3. */
static void test_remap_identity(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, m);
    CHECK_EQ(m[R_], 0); CHECK_EQ(m[G_], 1);
    CHECK_EQ(m[B_], 2); CHECK_EQ(m[A_], 3);

    /* An unset control word means identity, not "all channels read A". */
    u8 z[4];
    rsx_texture_component_remap(0u, FMT_A8R8G8B8, z);
    for (int i = 0; i < 4; i++) CHECK_EQ(z[i], m[i]);
}

/* Packed the way D3D12 wants it, the identity must equal
 * D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING (0x1688). That constant is not
 * available here, so it is spelled out -- it is what makes this assertion
 * meaningful rather than self-referential. */
static void test_remap_identity_packs_to_d3d_default(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, m);
    u32 packed = m[R_] | (m[G_] << 3) | (m[B_] << 6) | (m[A_] << 9) | (1u << 12);
    CHECK_EQ(packed, 0x1688u);
}

/* THE regression this file exists for. Reading the crossbar fields backwards
 * (B,G,R,A instead of A,R,G,B) makes 0xAA1B decode as the identity and 0xAAE4
 * as a rotation -- the exact inversion that permuted every A8R8G8B8 texture
 * and gave Rubber Ducky its magenta and green casts. */
static void test_remap_field_order_is_not_reversed(void)
{
    u8 e4[4], b1[4];
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, e4);
    rsx_texture_component_remap(0xAA1Bu, FMT_A8R8G8B8, b1);

    /* 0xAA1B is the REVERSE mapping, so it must not be the identity... */
    int is_identity = (b1[R_] == 0 && b1[G_] == 1 && b1[B_] == 2 && b1[A_] == 3);
    CHECK(!is_identity);
    /* ...and it must differ from the real identity somewhere. */
    int differs = 0;
    for (int i = 0; i < 4; i++) if (e4[i] != b1[i]) differs = 1;
    CHECK(differs);

    /* Spelled out: 0x1B selects sources 3,2,1,0 for A,R,G,B. */
    CHECK_EQ(b1[A_], 2);   /* source 3 (B) -> resource comp 2 */
    CHECK_EQ(b1[R_], 1);   /* source 2 (G) -> comp 1 */
    CHECK_EQ(b1[G_], 0);   /* source 1 (R) -> comp 0 */
    CHECK_EQ(b1[B_], 3);   /* source 0 (A) -> comp 3 */
}

/* The high byte forces constants per output, overriding the crossbar. */
static void test_remap_force_zero_and_one(void)
{
    u8 m[4];
    rsx_texture_component_remap(0x00E4u, FMT_A8R8G8B8, m);      /* all ops = 0 */
    for (int i = 0; i < 4; i++) CHECK_EQ(m[i], RSX_REMAP_ZERO);

    rsx_texture_component_remap(0x55E4u, FMT_A8R8G8B8, m);      /* all ops = 1 */
    for (int i = 0; i < 4; i++) CHECK_EQ(m[i], RSX_REMAP_ONE);

    /* Mixed: ops byte 0xA1 is, from the low bits up, 01 00 10 10 --
     * force ONE for A, force ZERO for R, crossbar for G and B. Forcing is
     * per-output, not all-or-nothing. */
    rsx_texture_component_remap(0xA1E4u, FMT_A8R8G8B8, m);
    CHECK_EQ(m[A_], RSX_REMAP_ONE);
    CHECK_EQ(m[R_], RSX_REMAP_ZERO);
    CHECK_EQ(m[G_], 1);
    CHECK_EQ(m[B_], 2);
}

/* G8B8 has two real channels, presented as {G,R,G,R}. */
static void test_remap_g8b8_lanes(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAE4u, FMT_G8B8, m);
    CHECK_EQ(m[A_], 1); CHECK_EQ(m[R_], 0);
    CHECK_EQ(m[G_], 1); CHECK_EQ(m[B_], 0);

    /* The LN flag must not change the crossbar decode. */
    u8 n[4];
    rsx_texture_component_remap(0xAAE4u, FMT_G8B8 | FMT_LN, n);
    for (int i = 0; i < 4; i++) CHECK_EQ(n[i], m[i]);
}

/* B8 has one channel, presented as {1,B,B,B}. A crossbar taking every output
 * from B (0xAAFF, a distance-field font atlas) must read that channel, not
 * component 2 of a one-channel resource. */
static void test_remap_b8_lanes(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAFFu, FMT_B8 | FMT_LN, m);
    CHECK_EQ(m[A_], 0); CHECK_EQ(m[R_], 0);
    CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 0);

    u8 n[4];
    rsx_texture_component_remap(0xAAE4u, FMT_B8, n);
    CHECK_EQ(n[A_], RSX_REMAP_ONE); CHECK_EQ(n[R_], 0);
    CHECK_EQ(n[G_], 0); CHECK_EQ(n[B_], 0);
}

/* X16 decodes to a one-channel R16 resource and is presented like B8: the
 * value in R, G and B, A opaque. GoW:A's font atlas is X16 sampled through
 * 0xAAEE (G and B sources only); with the ARGB lanes every output read the
 * resource's empty G/B components and all text was transparent. */
static void test_remap_x16_lanes(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAEEu, FMT_X16 | FMT_LN, m);
    CHECK_EQ(m[A_], 0); CHECK_EQ(m[R_], 0);
    CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 0);

    u8 n[4];
    rsx_texture_component_remap(0xAAE4u, FMT_X16, n);
    CHECK_EQ(n[A_], RSX_REMAP_ONE); CHECK_EQ(n[R_], 0);
    CHECK_EQ(n[G_], 0); CHECK_EQ(n[B_], 0);
}

/* The depth formats decode to one channel and present it on every source,
 * as RPCS3 maps them (R,R,R,R): a shadow map read through crossbar 0xA900
 * (R, G and B from A, A forced to one) gets the depth in R, not the
 * resource's opaque alpha, which made every shadow compare see 1.0. */
static void test_remap_depth_lanes(void)
{
    static const u32 fmts[4] = { 0x90u, 0x91u, 0x92u, 0x93u };
    for (int f = 0; f < 4; f++) {
        u8 m[4];
        rsx_texture_component_remap(0xA900u, fmts[f] | FMT_LN | 0x40u, m);
        CHECK_EQ(m[A_], RSX_REMAP_ONE); CHECK_EQ(m[R_], 0);
        CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 0);
        u8 n[4];
        rsx_texture_component_remap(0xAAE4u, fmts[f], n);
        for (int i = 0; i < 4; i++) CHECK_EQ(n[i], 0);
    }
    /* A8R8G8B8 keeps its own lanes: 0xA900 reads its alpha. */
    u8 c[4];
    rsx_texture_component_remap(0xA900u, FMT_A8R8G8B8, c);
    CHECK_EQ(c[R_], 3); CHECK_EQ(c[A_], RSX_REMAP_ONE);
}

/* Compressed formats decode to RGBA, so they use the same lanes as A8R8G8B8 --
 * NOT a bent table cancelling a reversed crossbar, which is how the old bug
 * hid on DXT while breaking everything else. */
static void test_remap_dxt_matches_argb(void)
{
    u8 a[4], d[4];
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, a);
    rsx_texture_component_remap(0xAAE4u, FMT_DXT1,     d);
    for (int i = 0; i < 4; i++) CHECK_EQ(d[i], a[i]);
}

/* --- _bx2 expansion (SET_TEXTURE_ADDRESS UNSIGNED_REMAP_BIASED, bit 12) --- */

static void test_expand_mask(void)
{
    /* Biased unsigned remap on an identity crossbar: every lane. */
    CHECK_EQ(rsx_texture_expand_mask(FMT_A8R8G8B8, 0xAAE4u, 0u, 0x1000u), 0xF);
    /* UNSIGNED_REMAP_NORMAL: nothing to expand. */
    CHECK_EQ(rsx_texture_expand_mask(FMT_A8R8G8B8, 0xAAE4u, 0u, 0u), 0);
    /* A lane the crossbar forces to ONE (0xA9E4: A's op = 1) is not a
     * source and stays out. */
    CHECK_EQ(rsx_texture_expand_mask(FMT_A8R8G8B8, 0xA9E4u, 0u, 0x1000u), 0x7);
    /* A source channel SET_TEXTURE_FILTER flags signed takes the
     * sign-extension read instead: b signed (bit 31) drops the B lane. */
    CHECK_EQ(rsx_texture_expand_mask(FMT_A8R8G8B8, 0xAAE4u, 0x80000000u, 0x1000u), 0xB);
    /* Float formats never expand (DEPTH24_D8 and X16 do, as on RPCS3); a
     * zero control1 is the identity crossbar. */
    CHECK_EQ(rsx_texture_expand_mask(0x9Au, 0xAAE4u, 0u, 0x1000u), 0);
    CHECK_EQ(rsx_texture_expand_mask(0x9Bu, 0xAAE4u, 0u, 0x1000u), 0);
    CHECK_EQ(rsx_texture_expand_mask(0x90u, 0xAAE4u, 0u, 0x1000u), 0xF);
    CHECK_EQ(rsx_texture_expand_mask(FMT_A8R8G8B8, 0u, 0u, 0x1000u), 0xF);
    /* 16-bit channels (X16, Y16_X16) carry bit 4; DEPTH24_D8 above did not. */
    CHECK_EQ(rsx_texture_expand_mask(0x94u, 0xAAE4u, 0u, 0x1000u) & 0x10u, 0x10u);
    CHECK_EQ(rsx_texture_expand_mask(0x95u, 0xAAE4u, 0u, 0x1000u) & 0x10u, 0x10u);
    CHECK_EQ(rsx_texture_expand_mask(0x94u, 0xAAE4u, 0u, 0u), 0);
}

/* Y16_X16: 0xE4 presents R-G-R-G (RGBA = X,Y,X,Y); with CONTROL1's high word
 * (the remap override) set, R-R-R-G (X,X,X,Y). 0x4E swaps the pair
 * (RPCS3 fragment_texture::decoded_remap). */
static void test_remap_y16x16_lanes(void)
{
    u8 m[4];
    rsx_texture_component_remap(0xAAE4u, 0x95u, m);
    CHECK_EQ(m[R_], 0); CHECK_EQ(m[G_], 1); CHECK_EQ(m[B_], 0); CHECK_EQ(m[A_], 1);
    rsx_texture_component_remap(0x0001AAE4u, 0x95u, m);
    CHECK_EQ(m[R_], 0); CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 0); CHECK_EQ(m[A_], 1);
    rsx_texture_component_remap(0xAA4Eu, 0x95u, m);
    CHECK_EQ(m[R_], 1); CHECK_EQ(m[G_], 0); CHECK_EQ(m[B_], 1); CHECK_EQ(m[A_], 0);
    rsx_texture_component_remap(0x0001AA4Eu, 0x95u, m);
    CHECK_EQ(m[R_], 1); CHECK_EQ(m[G_], 1); CHECK_EQ(m[B_], 1); CHECK_EQ(m[A_], 0);
}

static void test_remap_rejects_null(void)
{
    rsx_texture_component_remap(0xAAE4u, FMT_A8R8G8B8, NULL);   /* must not crash */
}

int main(void)
{
    test_argb();
    test_g8b8();
    test_compressed();
    test_unknown_format_degrades();
    test_packed16_rows();
    test_packed16_texels();
    test_x8r8g8b8();
    test_depth();
    test_x16_y16x16();
    test_float_formats();
    test_hilo();
    test_control3_pitch();
    test_mip_chain();
    test_swizzle_offset();
    test_log2_ceil();
    test_decode_argb_linear();
    test_decode_linear_matches_texel_path();
    test_decode_swizzled();
    test_decode_g8b8_swizzled();
    test_decode_swizzled_sizes();
    test_decode_compressed_is_verbatim();
    test_decode_rejects_nonsense();
    test_remap_identity();
    test_remap_identity_packs_to_d3d_default();
    test_remap_b8_lanes();
    test_remap_x16_lanes();
    test_remap_y16x16_lanes();
    test_remap_field_order_is_not_reversed();
    test_remap_force_zero_and_one();
    test_remap_g8b8_lanes();
    test_remap_dxt_matches_argb();
    test_remap_depth_lanes();
    test_expand_mask();
    test_remap_rejects_null();

    if (g_fail) { printf("\nRSX texture layout: %d FAILED\n", g_fail); return 1; }
    printf("RSX texture layout tests: all passed\n");
    return 0;
}
