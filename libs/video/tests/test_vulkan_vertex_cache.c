/* The converted-vertex cache on Vulkan: the same frame is drawn with and
 * without it, in one batch and one submission per draw, and has to come out the
 * same; a repeated draw comes from the cache, a changed vertex or index does
 * not, and a block is not reported reusable while a batch that reads it is open.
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
#define VERTS  0x10000u      /* position and colour, float32 x4 each, stride 32 */
#define INDEX  0x20000u

static void method(u32 a, u32 v) { rsx_draw_engine_method(a, v); }
static void be32(u32 at, u32 v) { u8* p = vm_base + at; p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
static void vertex(u32 i, float x, float y, float r, float gr, float b)
{
    const float v[8] = { x, y, .5f, 1, r, gr, b, 1 };
    for (u32 k = 0; k < 8; k++) { u32 u; memcpy(&u, &v[k], 4); be32(VERTS + i * 32u + k * 4u, u); }
}

static void quad(u32 first, float x0, float y0, float x1, float y1, float r, float gr, float b)
{
    vertex(first, x0, y0, r, gr, b);     vertex(first + 1, x1, y0, r, gr, b);
    vertex(first + 2, x0, y1, r, gr, b); vertex(first + 3, x1, y1, r, gr, b);
}

static void indexed(u32 byte_offset, u32 count)
{
    method(0x181C, INDEX + byte_offset);
    method(0x1820, 0x01);                       /* u32 indices, main memory */
    method(0x1808, RSX_PRIMITIVE_TRIANGLES);
    method(0x1824, (count - 1u) << 24);
    method(0x1808, 0);
}

static void arrays(u32 first, u32 count)
{
    method(0x1808, RSX_PRIMITIVE_TRIANGLE_STRIP);
    method(0x1814, (count - 1u) << 24 | first);
    method(0x1808, 0);
}

typedef struct { rsx_vc_stats st; u64 open_serial, open_done, done; int used; } Result;

static Result frame(const char* cache, const char* batch, u32* px)
{
    Result r;
    memset(&r, 0, sizeof r);
    setenv("PS3RECOMP_ENG_VCACHE", cache, 1);
    setenv("VK_DRAW_BATCH", batch, 1);
    memset(px, 0, TARGET * TARGET * 4u);
    if (rsx_draw_engine_init(TARGET, TARGET) != 0) { CHECK(0, "engine init"); return r; }
    method(0x0194, 0xFEED0000);                 /* CONTEXT_DMA_COLOR_A: local */
    method(0x0210, 0x40000); method(0x020C, TARGET * 4);
    method(0x0200, TARGET << 16); method(0x0204, TARGET << 16);
    method(0x0208, 8u | (1u << 8));             /* A8R8G8B8, no zeta, linear */
    method(0x1740, 2u | (4u << 4) | (32u << 8)); method(0x1680, 0x80000000u | VERTS);
    method(0x174C, 2u | (4u << 4) | (32u << 8)); method(0x168C, 0x80000000u | (VERTS + 16u));
    u8 vp[32];
    rsx_test_vp_mov_out(vp, 0, RSX_TEST_VP_SWZ_IDENT, 0, 0);       /* MOV o0, v0 */
    rsx_test_vp_mov_out(vp + 16, 3, RSX_TEST_VP_SWZ_IDENT, 1, 1);  /* MOV o1, v3 */
    method(0x1E9C, 0);
    for (u32 i = 0; i < 8; i++) { u32 w; memcpy(&w, vp + i * 4, 4); method(0x0B80 + i * 4, w); }
    method(0x1EA0, 0);
    rsx_test_fp_mov_r0_col0(vm_base + 0x60000, RSX_TEST_FP_SWZ_IDENT);
    method(0x08E4, 0x60002); method(0x1D60, 64);
    method(0x1D8C, 0); method(0x1D94, 0xF0);

    quad(0, -1, -1, 0, 0, 1, 0, 0);             /* red */
    quad(4,  0, -1, 1, 0, 0, 1, 0);             /* green */
    for (u32 i = 0; i < 6; i++) {
        static const u32 two[6] = { 0, 1, 2, 2, 1, 3 };
        be32(INDEX + i * 4u, two[i]); be32(INDEX + 64u + i * 4u, two[i] + 4u);
    }
    indexed(0, 6);                              /* new */
    indexed(64, 6);                             /* other indices: new */
    indexed(0, 6);                              /* the first again */
    arrays(4, 4);                               /* not indexed: new */
    arrays(4, 4);                               /* and again */
    r.open_serial = vk_eng_commit_serial(NULL, &r.open_done);
    quad(0, -1, 0, 0, 1, 0, 0, 1);              /* same buffer, other bytes: blue, elsewhere */
    indexed(0, 6);
    vk_eng_submit_and_wait(NULL, 0);
    vk_eng_commit_serial(NULL, &r.done);
    r.used = g.vc != NULL;
    if (g.vc) rsx_vc_get_stats(g.vc, &r.st);
    vk_eng_readback(NULL, g.surfaces[0].handle, 0, 0, TARGET, TARGET, px, TARGET * 4u);
    rsx_draw_engine_shutdown();
    for (u32 i = 0; i < VK_VC_MAX_CHUNKS; i++)
        if (s_vc.chunk[i].buf) { CHECK(0, "chunk %u survives the engine", i); break; }
    return r;
}

int main(void)
{
    setenv("PS3RECOMP_RSX_ENGINE", "dispatch", 1);
    setenv("PS3RECOMP_VK_GUEST_PROGRAMS", "1", 1);
    setenv("PS3RECOMP_VK_WINDOW", "0", 1);
    setenv("PS3RECOMP_ENG_VCACHE", "0", 1);     /* the backend starts the engine for the first frame */
    setenv("VK_DRAW_BATCH", "0", 1);
    vm_base = calloc(1, 1u << 20); ppu_vm_size = 1u << 20;
    static u32 want[TARGET * TARGET], got[TARGET * TARGET];
    if (!vm_base || rsx_vulkan_backend_init(TARGET, TARGET, "vertex cache") != 0) return 1;
    CHECK(s_vk.eng_active && s_g.on, "engine and translator available");
    if (failures) return 1;

    Result off = frame("0", "0", want);
    CHECK(!off.used, "PS3RECOMP_ENG_VCACHE=0 leaves it out");
    u32 lit = 0, colours = 0, seen[8];
    for (u32 i = 0; i < TARGET * TARGET; i++) {
        if (!(want[i] & 0x00FFFFFFu)) continue;
        lit++;
        u32 k = 0;
        while (k < colours && seen[k] != want[i]) k++;
        if (k == colours && colours < 8) seen[colours++] = want[i];
    }
    CHECK(lit == TARGET * TARGET / 4u * 3u && colours == 3u,
          "the picture has three quarters lit in three colours (%u, %u)", lit, colours);

    static const char* const batch[2] = { "0", "1" };
    for (int b = 0; b < 2; b++) {
        Result on = frame("1", batch[b], got);
        CHECK(on.used, "batch %s: the cache is on", batch[b]);
        CHECK(!memcmp(want, got, sizeof want), "batch %s: same picture as without it", batch[b]);
        CHECK(on.st.hits == 2u && on.st.inserts == 4u && !on.st.insert_failures,
              "batch %s: 2 of 6 draws repeat (%llu hits, %llu inserts)", batch[b],
              (unsigned long long)on.st.hits, (unsigned long long)on.st.inserts);
        if (b) {
            CHECK(on.open_done < on.open_serial, "an open batch is not reported finished");
            CHECK(on.done >= on.open_serial, "and is once it was submitted and waited for");
        }
    }
    Result plain = frame("0", "1", got);
    CHECK(!plain.used && !memcmp(want, got, sizeof want), "batched without the cache: same picture");

    /* Vulkan memory the cache may not use, or a chunk it does not know. */
    u8* cpu = NULL;
    CHECK(vk_eng_vcache_chunk_create(NULL, 1u << 16, &cpu) == 1u && cpu, "a chunk is mapped");
    vk_eng_draw_cached(NULL, RSX_TOPOLOGY_TRIANGLES, 2u, 0, 3, 32, 0, 0);
    vk_eng_draw_cached(NULL, RSX_TOPOLOGY_TRIANGLES, VK_VC_MAX_CHUNKS + 1u, 0, 3, 32, 0, 0);
    vk_eng_vcache_chunk_release(NULL, 1u);
    CHECK(!s_vc.chunk[0].buf, "and gone when released");

    rsx_vulkan_backend_shutdown(); free(vm_base);
    printf("%u checks, %u failed (Vulkan vertex cache)\n", checks, failures);
    return failures ? 1 : 0;
}
