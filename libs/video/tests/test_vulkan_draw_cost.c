/* What a draw hands to Vulkan: only the vertex constants its program reads, and
 * a descriptor set shared with the draws that show the same textures. Four
 * quads differ in their constants alone; the picture has to be the one that
 * whole constant blocks give, batched and not, with fewer sets than draws.
 * No device/translator is a failure: CI supplies lavapipe and glslang. */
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
#define ROW    300u          /* the constant the program reads */

static void method(u32 a, u32 v) { rsx_draw_engine_method(a, v); }
static void constant(u32 row, float x, float y, float z, float w)
{
    const float v[4] = { x, y, z, w };
    method(0x1EFC, row);
    for (u32 i = 0; i < 4; i++) { u32 u; memcpy(&u, &v[i], 4); method(0x1F00 + i * 4u, u); }
}

/* Counts what reaches the backend; `whole`: as if it had no rows entry. */
static int s_whole;
static u32 s_rows_taken;
static u64 s_rows_used[8];
static int rows(void* user, const u32 (*c)[4], const u64 used[8], const float tail[12])
{
    if (s_whole) return 0;
    memcpy(s_rows_used, used, sizeof s_rows_used);
    const int ok = vk_eng_bind_vs_constant_rows(user, c, used, tail);
    s_rows_taken += ok != 0;
    return ok;
}

static void frame(int whole, const char* batch, u32* px)
{
    static rsx_draw_backend table;
    s_whole = whole;
    s_rows_taken = 0;
    memset(px, 0, TARGET * TARGET * 4u);
    setenv("VK_DRAW_BATCH", batch, 1);
    rsx_draw_engine_shutdown();
    table = s_vk_engine_backend;
    table.bind_vs_constant_rows = rows;
    rsx_draw_engine_set_backend(&table);
    if (rsx_draw_engine_init(TARGET, TARGET) != 0) { CHECK(0, "engine init"); return; }
    method(0x0194, 0xFEED0000);                 /* CONTEXT_DMA_COLOR_A: local */
    method(0x0210, 0x40000); method(0x020C, TARGET * 4);
    method(0x0200, TARGET << 16); method(0x0204, TARGET << 16);
    method(0x0208, 8u | (1u << 8));             /* A8R8G8B8, no zeta, linear */
    method(0x1740, 2u | (4u << 4) | (16u << 8)); method(0x1680, 0x80000000u | VERTS);
    u8 vp[32];
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 0);       /* MOV o0, v0 */
    rsx_test_vp_mov_out(vp + 16, 0, RSX_TEST_VP_SWZ_IDENT, 1, 1);  /* MOV o1, c[ROW] */
    u32 d1, d2;
    memcpy(&d1, vp + 20, 4); memcpy(&d2, vp + 24, 4);
    d1 |= ROW << 12; d2 |= 3u << 23;            /* source 0: register type 3, a constant */
    memcpy(vp + 20, &d1, 4); memcpy(vp + 24, &d2, 4);
    method(0x1E9C, 0);
    for (u32 i = 0; i < 8; i++) { u32 w; memcpy(&w, vp + i * 4, 4); method(0x0B80 + i * 4, w); }
    method(0x1EA0, 0);
    rsx_test_fp_mov_r0_col0(vm_base + 0x60000, RSX_TEST_FP_SWZ_IDENT);
    method(0x08E4, 0x60002); method(0x1D60, 64);
    method(0x1D8C, 0); method(0x1D94, 0xF0);
    for (u32 q = 0; q < 4; q++) {
        constant(ROW, q == 0 || q == 3, q == 1 || q == 3, q == 2, 1);
        constant(ROW + 1u, .25f, .25f, .25f, 1);            /* not read */
        method(0x1808, RSX_PRIMITIVE_TRIANGLE_STRIP);
        method(0x1814, 3u << 24 | q * 4u);
        method(0x1808, 0);
    }
    vk_eng_submit_and_wait(NULL, 0);
    vk_eng_readback(NULL, g.surfaces[0].handle, 0, 0, TARGET, TARGET, px, TARGET * 4u);
}

int main(void)
{
    setenv("PS3RECOMP_RSX_ENGINE", "dispatch", 1);
    setenv("PS3RECOMP_VK_GUEST_PROGRAMS", "1", 1);
    setenv("PS3RECOMP_VK_WINDOW", "0", 1);
    vm_base = calloc(1, 1u << 20); ppu_vm_size = 1u << 20;
    static u32 want[TARGET * TARGET], got[TARGET * TARGET];
    if (!vm_base || rsx_vulkan_backend_init(TARGET, TARGET, "draw cost") != 0) return 1;
    CHECK(s_vk.eng_active && s_g.on, "engine and translator available");
    if (failures) return 1;
    for (u32 i = 0; i < 16; i++) {              /* one quad in each quarter */
        const float v[4] = { (float)(i / 4u % 2u) - 1.0f + (float)(i % 2u),
                             (float)(i / 8u) - 1.0f + (float)(i % 4u / 2u), .5f, 1 };
        for (u32 k = 0; k < 4; k++) {
            u32 u; memcpy(&u, &v[k], 4);
            u8* p = vm_base + VERTS + i * 16u + k * 4u;
            p[0] = (u8)(u >> 24); p[1] = (u8)(u >> 16); p[2] = (u8)(u >> 8); p[3] = (u8)u;
        }
    }

    frame(1, "0", want);
    const u32 quarter[4] = { want[8 * TARGET + 8], want[8 * TARGET + 40], want[40 * TARGET + 8], want[40 * TARGET + 40] };
    int distinct = 1;
    for (u32 i = 0; i < 4; i++) for (u32 k = 0; k < i; k++) if (quarter[i] == quarter[k]) distinct = 0;
    CHECK(distinct && s_rows_taken == 0, "whole blocks: each quad has the colour of its constant");

    frame(0, "0", got);
    CHECK(s_rows_taken == 4, "a program without address registers hands over rows (%u draws)", s_rows_taken);
    u32 bits = 0;
    for (u32 i = 0; i < 512; i++) bits += (u32)(s_rows_used[i >> 6] >> (i & 63u) & 1u);
    CHECK(bits == 1 && (s_rows_used[ROW >> 6] >> (ROW & 63u) & 1u), "and only row %u of them", ROW);
    CHECK(!memcmp(want, got, sizeof want), "one submission a draw: same picture");

    frame(1, "1", got);
    CHECK(!memcmp(want, got, sizeof want), "batched, whole blocks: same picture");
    const unsigned long long asked = s_sets_asked, made = s_sets_made;
    frame(0, "1", got);
    CHECK(!memcmp(want, got, sizeof want), "batched, rows: same picture");
    CHECK(s_sets_asked - asked == 4 && s_sets_made - made == 1, "4 draws share 1 descriptor set (%llu, %llu)",
          s_sets_asked - asked, s_sets_made - made);

    rsx_vulkan_backend_shutdown(); free(vm_base);
    printf("%u checks, %u failed (Vulkan draw cost)\n", checks, failures);
    return failures ? 1 : 0;
}
