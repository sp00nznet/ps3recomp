/* A 3-D texture on Vulkan: each texel of a swizzled 4x4x4 volume has to come
 * from its own place, in the base level and in the 2x2x2 one below it, batched
 * and not. No device/translator is a failure: CI supplies lavapipe and glslang. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "../rsx_vulkan_backend.c"
#include "../rsx_draw_engine.c"
#include "../rsx_test_programs.h"
u8* vm_base; u32 ppu_vm_size;
u32 cellGcmResolveLocated(int local, u32 offset) { (void)local; return offset; }
u32 cellGcmResolveIO(u32 offset) { return offset < ppu_vm_size ? offset : 0; }
void cellGcm_replay_display_buffers_to_engine(void) {}
static rsx_backend* fixture_backend;
void rsx_set_backend(rsx_backend* b) { fixture_backend = b; }
rsx_backend* rsx_get_backend(void) { return fixture_backend; }
static unsigned checks, failures;
#define CHECK(x, ...) do { checks++; if (x) { printf("[PASS] " __VA_ARGS__); printf("\n"); } \
                           else { failures++; printf("[FAIL] " __VA_ARGS__); printf("\n"); } } while (0)
#define TARGET 64u
#define VERTS  0x10000u
#define VOLUME 0x20000u

static void method(u32 a, u32 v) { rsx_draw_engine_method(a, v); }
static void wf(u32 at, float f)
{
    u32 u; memcpy(&u, &f, 4);
    u8* p = vm_base + at;
    p[0] = (u8)(u >> 24); p[1] = (u8)(u >> 16); p[2] = (u8)(u >> 8); p[3] = (u8)u;
}

/* One quarter of the target per quarter of the depth, the whole slice in each. */
static void frame(u32 level, const char* batch, u32* px)
{
    memset(px, 0, TARGET * TARGET * 4u);
    setenv("VK_DRAW_BATCH", batch, 1);
    rsx_draw_engine_shutdown();
    rsx_draw_engine_set_backend(&s_vk_engine_backend);
    if (rsx_draw_engine_init(TARGET, TARGET) != 0) { CHECK(0, "engine init"); return; }
    method(0x0194, 0xFEED0000);                 /* CONTEXT_DMA_COLOR_A: local */
    method(0x0210, 0x40000); method(0x020C, TARGET * 4);
    method(0x0200, TARGET << 16); method(0x0204, TARGET << 16);
    method(0x0208, 8u | (1u << 8));             /* A8R8G8B8, no zeta, linear */
    for (u32 a = 0; a < 2; a++) {               /* float4 position, float4 tc0 */
        const u32 attr = a ? 8u : 0u;
        method(0x1740 + attr * 4u, 2u | (4u << 4) | (32u << 8));
        method(0x1680 + attr * 4u, 0x80000000u | (VERTS + a * 16u));
    }
    u8 vp[32];
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 0);
    rsx_test_vp_mov_out(vp + 16, 8, RSX_TEST_VP_SWZ_IDENT, 7, 1);
    method(0x1E9C, 0);
    for (u32 i = 0; i < 8; i++) { u32 w; memcpy(&w, vp + i * 4, 4); method(0x0B80 + i * 4, w); }
    method(0x1EA0, 0);
    rsx_test_fp_tex_r0_tc0(vm_base + 0x60000, 0);
    method(0x08E4, 0x60002); method(0x1D60, 64);
    method(0x1D8C, 0); method(0x1D94, 0xF0);
    method(0x1A00, VOLUME);
    method(0x1A04, 1u | (3u << 4) | (0x85u << 8) | (2u << 16));   /* local, 3-D, A8R8G8B8, 2 levels */
    method(0x1A08, 3u | (3u << 8) | (3u << 16));                  /* clamp to edge */
    method(0x1A0C, 0x80000000u | (level * 256u) << 19 | (level * 256u) << 7);
    method(0x1A10, 0xAAE4u);
    method(0x1A14, (3u << 16) | (1u << 24) | (1u << 13));         /* nearest, nearest level */
    method(0x1A18, (4u << 16) | 4u);
    method(0x1840, 4u << 20);                                     /* four slices */
    for (u32 z = 0; z < 4; z++) {
        method(0x1808, RSX_PRIMITIVE_TRIANGLE_STRIP);
        method(0x1814, 3u << 24 | z * 4u);
        method(0x1808, 0);
    }
    vk_eng_submit_and_wait(NULL, 0);
    vk_eng_readback(NULL, g.surfaces[0].handle, 0, 0, TARGET, TARGET, px, TARGET * 4u);
}

static u8 level0(u32 v) { return (u8)(v * 60u); }
static u8 level1(u32 v) { return (u8)(v * 100u + 20u); }

static u32 wrong(u32 level, const u32* px)
{
    u32 bad = 0;
    for (u32 z = 0; z < 4; z++) for (u32 y = 0; y < 4; y++) for (u32 x = 0; x < 4; x++) {
        const u8* p = (const u8*)&px[(z / 2u * 32u + y * 8u + 4u) * TARGET + z % 2u * 32u + x * 8u + 4u];
        const u8 want[4] = { level ? level1(x / 2u) : level0(x), level ? level1(y / 2u) : level0(y),
                             level ? level1(z / 2u) : level0(z), 255 };
        if (memcmp(p, want, 4)) {
            if (!bad) printf("  texel %u %u %u: %u %u %u %u\n", x, y, z, p[0], p[1], p[2], p[3]);
            bad++;
        }
    }
    return bad;
}

int main(void)
{
    setenv("PS3RECOMP_RSX_ENGINE", "dispatch", 1);
    setenv("PS3RECOMP_VK_GUEST_PROGRAMS", "1", 1);
    setenv("PS3RECOMP_VK_WINDOW", "0", 1);
    vm_base = calloc(1, 1u << 20); ppu_vm_size = 1u << 20;
    static u32 px[TARGET * TARGET];
    if (!vm_base || rsx_vulkan_backend_init(TARGET, TARGET, "volume") != 0) return 1;
    CHECK(s_vk.eng_active && s_g.on, "engine and translator available");
    if (failures) return 1;
    for (u32 i = 0; i < 16; i++) {
        const u32 z = i / 4u, rx = i % 2u, by = i % 4u / 2u;       /* right, bottom */
        const float v[8] = { (float)(z % 2u) - 1.0f + (float)rx, 1.0f - (float)(z / 2u) - (float)by, .5f, 1,
                             (float)rx, (float)by, ((float)z + .5f) / 4.0f, 1 };
        for (u32 k = 0; k < 8; k++) wf(VERTS + i * 32u + k * 4u, v[k]);
    }
    for (u32 z = 0; z < 4; z++) for (u32 y = 0; y < 4; y++) for (u32 x = 0; x < 4; x++) {
        /* x, y and z bits interleaved, x first */
        const u32 at = (x & 1u) | (y & 1u) << 1 | (z & 1u) << 2 | (x >> 1) << 3 | (y >> 1) << 4 | (z >> 1) << 5;
        const u8 argb[4] = { 255, level0(x), level0(y), level0(z) };
        memcpy(vm_base + VOLUME + at * 4u, argb, 4);
    }
    for (u32 i = 0; i < 8; i++) {
        const u8 argb[4] = { 255, level1(i & 1u), level1(i >> 1 & 1u), level1(i >> 2) };
        memcpy(vm_base + VOLUME + 256u + i * 4u, argb, 4);
    }
    for (u32 run = 0; run < 4; run++) {
        const u32 level = run & 1u;
        frame(level, run < 2 ? "0" : "1", px);
        const u32 bad = wrong(level, px);
        CHECK(!bad, "%s, level %u: %u of 64 samples wrong", run < 2 ? "one submission a draw" : "batched", level, bad);
    }
    CHECK(vk_eng_dummy_view(VK_SHAPE_3D) != VK_NULL_HANDLE, "a volume that cannot be read has a stand-in");
    rsx_vulkan_backend_shutdown(); free(vm_base);
    printf("%u checks, %u failed (Vulkan volume)\n", checks, failures);
    return failures ? 1 : 0;
}
